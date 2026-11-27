#include "route_cadence.h"
#include "vk_named_record.h"
// Draws, binds and dispatches of the Vulkan op-stream replay: the strong
// vk_exec_op_draw behind vk_exec.c's weak hook. The bind ops fill the VkExec slots; a draw opens the pass, resolves the
// bound program to translated shaders (the translator's answers come from the bound state), asks vk_pipeline.c for the
// pipeline, pushes (or allocates) set 0 as VkPipeInfo.bindings says and records the dynamic state, vertex and index
// buffers and the draw. A dispatch ends the pass and does the same for the compute shader. UPDATE_UB is a buffer copy
// from transient memory between full barriers.
//
// Per command buffer the replay keeps transient memory (support buffers, copied uniform ranges, generated indices),
// descriptor pools, image views and the storage-buffer ranges the GPU may write; all of it is freed, and the ranges are
// reported with vk_gpu_written, from one completion callback once the submission's fence is done (the write watch
// does not see GPU writes). Nothing here locks: it runs on the submitting thread under vk_sync_submit's lock.
//
// Unbound vertex streams read a zeroed buffer. The support buffer layout is the translator's SupportBuffer.
// Contains code Copyright (c) 2026 jhaizhou, Copyright (c) 2026 Peiikai (MIT; see THIRD_PARTY_NOTICES.md).
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_hmap.h"
#include "vk.h"
#include "vk_mixed_uniform_snapshot.h"
#include "vk_ordered_draw_preflight.h"
#include "resource_core_vma.h"
#include "vk_concrete_budget.h"
#include "vk_regular_buffer.h"
#include "vk_regular_device_buffer.h"
#include "vk_regular_buffer_layout.h"
#include "texture_resource.h"
#include "vk_cpu_sample.h"
#include "direct_sample_native.h"
#include "vk_sampler_pool_observer.h"
#include "vk_converted_staging.h"

#ifndef NX2NAVI_TONEMAP_STANDIN
#define NX2NAVI_TONEMAP_STANDIN 1   // vk_tonemap.c, see untranslated_dispatch_fallback
#endif
#include "vk_exec.h"
#include "vk_native_custody.h"
#include "tex.h"
#include "depth_alias_observer.h"
#include "vk_texture_table.h"
#include "vk_gpu_output_observer.h"
#include "vk_native_effects.h"
#include "vk_fallback_report.h"
#include "vk_bind_recipe.h"
#include "vk_pool_retry.h"
#include "resource_prep.h"
#include "resource_core_registry.h"
#include "resource_core_effects.h"
#include "resource_image_write.h"
#include "resource_command_effects.h"
#include "vk_texture_lifetime.h"
#include "vk_gpa.h"
#include "mesh_fb.h"
#include "vk_mesh_fb.h"
#include "platform/platform.h"
#include "vk_dlaa.h"
#include "vk_prep_cost.h"
#include "replay_work_trace.h"
#include "replay_route_trace.h"

#include "vk_fallback_report.inc"

#define MAX_BINDINGS 128
#define MAX_DESC 1024
#define CHUNK_BYTES (4u << 20)
#define ZERO_BYTES 65536u
#define SUPPORT_BYTES 1456u   // the translator's SupportBuffer (std140): alpha_test, is_bgra[8], viewport_inverse, viewport_size, ...;
                              // 1408 pcss and 1424 shadow_spread (translator patches 0010, 0011), 1440..1455 HDR (support_fill)
#define NVN_STAGE_VS 0
#define NVN_STAGE_CS 5
#define NVN_STAGE_TASK 6   // NVN2
#define NVN_STAGE_MESH 7
// prepare_draw: how long a one-shot draw waits for its shaders and pipeline before it is skipped. Such a draw renders
// into a target that is neither recent nor steady (vk_target_frames.h: a volume, a lookup table, an icon, a target
// made new at an area change); skipped, a target the game draws once stays as it was.
// NX2NAVI_ONESHOT_BUDGET (default 1): the one-shot draws of a presented frame wait from that frame's wait pool
// (frame_wait, shared with the full-screen draws), a mesh draw MESH_WAIT_MS at most. Until 0.7.1 each waited up to
// NX2NAVI_ONESHOT_WAIT_MS (30 s) on the replay thread, which is what =0 still does: after a scene load every pass was
// new or not recent, so the first frame waited for one pipeline after another, and for the whole compile of each mesh
// pipeline (0.2 to 1.3 s cold): 5-14 s on an RTX 4080 SUPER with no pipeline recorded, and frames of 0.7 to 1 s at
// area changes of a played install (vk_target_frames.h "Steady targets"), while the pipeline workers sat idle. A
// draw skipped at the end of its wait comes back the next frame its target is drawn, when the target is recent and
// the pipeline is built on a worker like any other; a target drawn only once whose pipeline took longer than the pool
// stays as it was until the game draws it again. With the stage libraries in the driver's cache a fast link takes
// 2 to 6 ms, so the pool covers the lookup tables of a load several times over.
static uint32_t oneshot_wait_ms(void) {
    static int64_t ms = -1;
    if (ms < 0) {
        ms = strtoll(cfg_value("NX2NAVI_ONESHOT_WAIT_MS"), NULL, 10);
        if (ms < 0) ms = 0;
        if (ms != 30000) rt_log("vk_exec: a one-shot draw waits at most %lld ms for its pipeline, then is skipped "
                                "(NX2NAVI_ONESHOT_WAIT_MS)", (long long)ms);
    }
    return (uint32_t)ms;
}
#define ONESHOT_WAIT_MS oneshot_wait_ms()
// A mesh pipeline has no stage libraries and so no fast link: the wait is for its whole build, a few milliseconds
// when the pipeline cache holds it and 200 ms or more when it does not. A longer wait only finds out which, and one
// that has been building for longer than this is a compile: the draws that meet it in the frames after wait for
// nothing (oneshot_ms). Before that rule a first visit waited 8 to 13 ms for each of 17 mesh draws over nine frames,
// up to four in one frame, and every one of them was skipped at the end.
#define MESH_WAIT_MS 8u
static int oneshot_budget_on(void) {
    static int on = -1;
    if (on < 0) {
        on = rt_knob("ONESHOT_BUDGET", "1") == 1;
        if (!on) rt_log("vk_exec: a one-shot draw waits up to %u ms for its shaders and pipeline, outside the frame's wait "
                        "pool (NX2NAVI_ONESHOT_BUDGET=0)", ONESHOT_WAIT_MS);
    }
    return on;
}

enum { W_PROGRAM, W_SHADER, W_PIPELINE, W_NO_VS, W_INDEX, W_UB, W_BIND, W_SSBO_ALIGN, W_SSBO_SLOT, W_RESTART, W_INDIRECT, W_MESH, W_COUNT };

static void warn_once(int key, const char *fmt, ...) {
    static volatile int32_t seen[W_COUNT];
    if (__atomic_exchange_n(&seen[key], 1, __ATOMIC_RELAXED)) return;
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    rt_log("vk: %s (logged once)", msg);
}

static void *grow(void *p, int *cap, size_t elem) {
    *cap = *cap ? *cap * 2 : 8;
    p = realloc(p, elem * (size_t)*cap);
    if (!p) rt_fatal("vk: out of memory");
    return p;
}

typedef struct EffectDeclaration EffectDeclaration;
static _Thread_local EffectDeclaration *effect_current;
static const GfxShader *effect_selected_shader(VkExec *,int);
static int effect_uniform_descriptor(VkExec *,int,int,VkDescriptorBufferInfo *);
static int effect_storage_descriptor(VkExec *,int,const GfxShaderRes *,int,VkDescriptorBufferInfo *);
static void effect_native_storage_issued(VkExec *);
static int effect_gpa_prepare(VkExec *);
static void effect_gpa_commit(void);
static void physical_writer_dispatch_issued(VkExec *, const VkPipeInfo *, const GfxShader *, int other_writes,
                                            const VkGpaNativeRange *scratch_write);
static int effect_capture_enabled(void);
static void effect_uniform_record(VkExec *,int,int,VkDescriptorBufferInfo,const uint8_t *);
static void effect_capture_dump(void);
static void effect_stats_collect(void);
static struct {
    uint64_t commands,shader_known,shader_unknown,effect_complete,effect_unknown,input_refused,gpa_known,gpa_unknown;
    uint64_t evaluation_calls,evaluation_ns,capture_skipped,readonly_stages,memo_hits,memo_misses,opaque_stages;
    uint64_t shader_pending,shader_answers_deferred,shader_failed,unknown_gpa_commands,revoked_inputs,tensor_fallbacks;
    uint64_t tensor_precise,tensor_broad;
} effect_stats;
static uint64_t effect_metadata_unavailable;

// ---- resources of one command buffer, freed by its completion callback

typedef struct ScratchUse {
    struct ScratchUse *next;
    VkBuffer buffer;
    VmaAllocation alloc;
    uint8_t *map;
    uint64_t size, fence;
    uint32_t refs;
} ScratchUse;
#include "mesh_arg_types.inc"
typedef struct { VkBuffer buf; VmaAllocation alloc; uint8_t *map; uint64_t size, used; ScratchUse *use; } Chunk;
typedef struct {
    VkImage image;
    VkFormat format;
    VkImageViewType type;
    uint32_t aspect, level0, levels, layer0, layers, swz;
} ViewKey;
_Static_assert(sizeof(ViewKey) == 40, "ViewKey is hashed as bytes: no padding");
typedef struct {
    uint64_t addr, size;
    int back, cpu_visible;
    RcRegistryWrite authority;
} Range;   // back: written into a VRAM mirror (vk_mem_mirrored)

// Published packets are immutable. Their host arena lasts until the submission completes, after both recorder
// consumption and GPU use. Changing draws allocate new bytes instead of mutating an earlier recorder argument.
typedef struct { uint32_t bytes, reserved; VkDescSlot data[]; } DescriptorPacket;
#define PACKET_BLOCK_BYTES (64u << 10)
#define PACKET_ARENA_LIMIT (8u << 20)
typedef struct PacketBlock {
    struct PacketBlock *next;
    uint32_t used, reserved;
    uint8_t data[PACKET_BLOCK_BYTES];
} PacketBlock;
_Static_assert(offsetof(PacketBlock, data) % _Alignof(DescriptorPacket) == 0, "packet arena alignment");
typedef struct {
    Chunk *chunks;
    int nchunks, cchunks;
    Chunk *mesh_pages;
    int nmesh_pages, cmesh_pages;
    VkDescriptorPool *pools;
    int npools, cpools;
    Range *written;
    int nwritten, cwritten, committed_written;
    uint64_t fence;
    VkGpaWriteScope *gpa_writes;
    int committed_gpa;
    TextureImagePublication *images; // exact sampled images retained by this descriptor-packet completion owner
    PacketBlock *packets;
    uint32_t packet_bytes;
    void *regular_arena;
    uint64_t regular_capture, regular_owner;
    VkPipelineUse **pipelines;
    int npipelines, cpipelines;
} CbRes;

// Descriptor pools and full-size transient chunks go back to these lists when their command buffer completes, instead
// of being destroyed and created again for the next one: each creation is a driver memory allocation (on Windows an
// allocation, a map and a paging-fence wait on the CPU), about ten of them per frame inside the replay.
#define SPARE_POOLS 64
#define SPARE_CHUNKS 16
static PlatMutex spare_lock = PLAT_MUTEX_INIT;
static VkDescriptorPool spare_pool[SPARE_POOLS];
static Chunk spare_chunk[SPARE_CHUNKS];
static int nspare_pool, nspare_chunk;
static ScratchUse *scratch_active;
#define SPARE_PACKET_BLOCKS 16
static PacketBlock *spare_packets;
static uint32_t nspare_packets;

typedef struct {
    VkPipelineLayout layout;
    VkDescriptorSet bound[2], last[2];
    VkDescriptorSetLayout last_layout[2];
    int pushed[2];
    const DescriptorPacket *push_packet[2], *last_packet[2];
} DescriptorState;

// State of the command buffer being recorded that the Vulkan command buffer itself holds (DrawCtx.B).
typedef struct {
    VkPipeline pipe[2];                  // bound per bind point: 0 graphics, 1 compute
    VkPipeState st;                      // the state vk_pipeline_set_dynamic last recorded
    int st_valid;
    VkDynShadow dyn;                     // the dynamic state values the command buffer holds (prepare_draw_ex)
    VkBuffer vb[17];                     // vertex buffers last bound
    VkDeviceSize vo[17], vsz[17], vstr[17];
    int vcls[17];                        // their pool class and pool record, for the census
    void *vpool[17];
    NVNbufferRange vin[16];              // the ranges they were resolved from, under vk_mem_gen vgen
    uint64_t vgen;
    int vb_valid;
    uint8_t support[SUPPORT_BYTES];      // last support buffer and where it lives
    float sup_in[3];                     // the support_fill arguments it was filled from
    VkBuffer sup_buf;
    VkDeviceSize sup_off;
    int sup_valid;
    uint8_t c0[3][VK_C0_BYTES];          // last c0 bank per stage (vertex, fragment, compute) and where it lives
    VkBuffer c0_buf[3];
    VkDeviceSize c0_off[3];
    int c0_valid[3];
    struct { p_bind_buf ssbo[16], ubo[16]; uint32_t dim[3], binst; uint8_t push[1024]; } c0_in[3];   // what vk_c0_fill read for c0[k]
    DescriptorState descriptors[2];     // graphics and compute have independent Vulkan binding state
    int res_valid;                       // the graphics sets bound hold what the inputs in RS give (bind_resources)
} CbState;

// Contents of B.descriptors[].last (DrawCtx.DS): the set's packed descriptors (VkDescSlot), which with its layout determine every
// write. A draw whose allocated set would hold the same reuses the set instead of allocating and writing one (a per-draw
// cost). psig: the same for the last push per set number; a push equal to it under the same layout is not recorded
// again (the descriptors stay bound across pipeline binds of that layout).
#define DS_SIG_BYTES (MAX_DESC * sizeof(VkDescSlot))
typedef struct { uint32_t n[2], pn[2]; uint8_t sig[2][DS_SIG_BYTES], psig[2][DS_SIG_BYTES]; } DsSig;

// NX2NAVI_BIND_STATS counters (bind_stats).
static struct {
    int on;
    uint64_t draws, bind[2], desc[2], push, push_skip, set_new, set_reuse, ac_miss, same_prog, same_all, bind_skip;
} BS = {-1};

// The inputs of the last graphics bind_resources (bind_sig, DrawCtx.RS) and what its build counted for the traffic
// census, which a skipped build counts again. RS_BYTES bounds the bound-slot bytes a pipeline reads (RsList): per
// binding at most one c0 storage table, otherwise one bound range or handle per descriptor.
#define RS_BYTES (MAX_BINDINGS * sizeof(((VkExec *)0)->ssbo[0]) + MAX_DESC * sizeof(p_bind_buf))
typedef struct { int cls, use; uint64_t bytes; } RsCount;
typedef struct {
    uint32_t hn;                         // words of h the last signature filled; 0: none
    uint64_t h[64];                      // generations, feedback images, support inputs, base instance, up to 32 pointers
    const VkPipeInfo *info;              // the pipeline whose RsList ranges body holds, as of bind op generation gen
    uint64_t gen;
    uint8_t body[RS_BYTES];
    int rec;                             // a graphics build is running: count_use records, scratch copies mark volatile
    int volatile_;                       // the build copied guest bytes into transient memory: a rebuild differs
    RsCount cnt[2 * VK_MCLS_N], pcnt[2 * VK_MCLS_N];
    int ncnt, pncnt, cnt_over;
    int cmds;                            // check mode: pushes, binds and set writes the build recorded
    uint32_t ckn;                        // check mode: the last build's packed descriptors (bytes in ck)
    uint8_t ck[DS_SIG_BYTES];
} RsState;
static int rs_on = -1;                   // NX2NAVI_BIND_SKIP: 1 skip (default), 2 check, 0 off

// The bound-slot bytes of VkExec a pipeline's descriptors read, as ranges merged where they touch, built once per
// pipeline info: c0's storage table, the uniform and storage ranges of the bound slots and the texture and image
// handles. sup and c0: the support inputs and the base instance count too. p: storage buffers whose address the shader
// loads from a user uniform block; the address read from the block counts too. ok 0: never skipped (too many
// descriptors or such buffers).
#define RS_PTRS 32
typedef struct { uint32_t off, len; } RsRange;
typedef struct { int st; const GfxShaderRes *res; } RsPtr;
enum { BUFFER_SELECTOR_NONE, BUFFER_SELECTOR_INLINE, BUFFER_SELECTOR_HOST, BUFFER_SELECTOR_CAPTURED,
       BUFFER_SELECTOR_VERIFIED_HOST };
typedef struct { uint64_t value, address, offset, mapping, authority; uint8_t kind; } BufferPointerRead;
typedef struct { RsPtr key; BufferPointerRead read; } BufferPointerMemo;
typedef struct {
    VkRegularDeviceRead read;
    BufferPointerRead source;
    VkMemSpan span;
    uint64_t requested, alignment, maximum, part;
    VkRegularDeviceRole role;
    uint32_t set, binding;
} ResolvedBufferInput;
typedef struct { uint32_t n, bytes; uint8_t sup, c0, ok, np; RsPtr p[RS_PTRS]; RsRange r[]; } RsList;
static nvn_hmap rs_lists;                // VkPipeInfo pointer -> RsList, until shutdown

// Types of the context's caches and memos; each is described where it is used.
#define STAGEM_N 512                     // find_stage
#define SLOTM_N 4096                     // slot_mask_of
#define PB_N 8                           // per-binding descriptor reuse (pb_take)
#define PB_DESC 192
#define PB_G 19
typedef struct {
    uint64_t tex[32], img[32], ttok[32], itok[32];
    uint32_t tgen[32], igen[32];
    uint8_t tt[32], it[32], ifmt[32];
} AcSlots;
typedef struct { uint64_t serial; int8_t idx[6]; uint32_t len[6]; } StageMemo;
typedef struct { uint64_t serial; int st; uint32_t m; } SlotMask;
typedef struct { int cls, use, has; uint64_t n; } PbCount;
typedef struct {
    const VkPipeInfo *info;
    uint64_t g[PB_G];
    uint8_t ok[PB_DESC];        // descriptor j holds a result that may be reused
    uint64_t in[PB_DESC][4];    // the values it was resolved from (pb_key)
    VkDescSlot d[PB_DESC];
    VkImage images[PB_DESC];
    PbCount cnt[PB_DESC];       // what its resolution counted for the census
} PbEntry;
typedef struct {
    const prog_t *prog;
    uint64_t serial;
    uint32_t gen, tex_serial;
    uint64_t tex[2][32], img[2][32];
    VkPipeState pipe;
} MemoKey;

#define SHADER_PACKET_SETS 64u
#define SHADER_PACKET_WAYS 2u
typedef struct {
    const prog_t *prog;
    const GfxShader *shader;
    uint64_t serial;
    uint32_t gen, mask;
    uint8_t vformat[16];
    int32_t color_fmt[8];
    uint64_t tex[32], img[32];
    uint8_t stage, mvprev;
} ShaderPacket;
typedef struct {
    ShaderPacket entry[SHADER_PACKET_SETS][SHADER_PACKET_WAYS];
    ShaderPacket *last[8];
    uint8_t next[SHADER_PACKET_SETS];
    uint64_t hits[8], misses[8], checked, incomplete;
} ShaderPackets;
static struct { uint64_t hits[8], misses[8], checked, incomplete; } shader_packet_totals;

// ---- the recording context
// bind_resources: the sampled-texture descriptors this context resolved, each with the generations and slot token it
// was resolved under: while its slot, the submission and the samplers are as they were (slot_still, as the texture
// descriptor memo TD checks, without the lock) it holds what TD would give, and a hit takes no texture lock. The
// replay workers' chunks waited for that lock at nearly every draw: 6.1 s of waits a minute in bind_resources alone
// (Hyrule Field, 3 workers, NX2NAVI_LOCK_TIME, 2026-11-12).
#define TM_N 512
typedef struct {
    uint64_t h, tok, authority;
    uint32_t gen, ep, sg;
    uint16_t type;
    uint8_t separate, valid;
    VkImage image;
    VkDescriptorImageInfo out;
} TexMemo;

// Mutable resolution scratch and immutable packets in update-template order. Resource results can cross command
// buffers only within one submission and capture, never recording contexts; leases still validate every reused range.
#define PREP_N 16
#define PREP_BUCKETS 64
#ifndef PREP_BYTES_LIMIT
#define PREP_BYTES_LIMIT (2u << 20)
#endif
#ifndef NX2NAVI_PREP_DORMANT
#define NX2NAVI_PREP_DORMANT 1
#endif
#define PREP_DORMANT_N 64
#define PREP_NOT_HOT UINT32_MAX
_Static_assert(PREP_N <= 16 && PREP_N * 2 <= 32, "prepared masks must fit their resident table");
_Static_assert((PREP_BUCKETS & (PREP_BUCKETS - 1)) == 0, "prepared lookup buckets must be a power of two");
_Static_assert(VK_BR_MAX_BINDINGS <= 128, "prepared skipped-operation bitmap must cover every recipe");
typedef struct {
    uint64_t input[2], mem_gen, snap_gen, prog_serial;
    const prog_t *prog;
    VkUsnapLease lease;
    PbCount count;
    PbCount previous_count;             // census before this resolve's first refresh; used only for proof renewal
    TexMemo texture;
    uint8_t valid, previous_snapshot;
} PreparedSlot;
typedef struct {
    uint64_t mem, snapshot, program_serial, authority;
    const prog_t *program;
    const dpool_t *texture_pool, *sampler_pool;
    uint32_t textures, texture_epoch, samplers;
    int nfbl;
    VkImage feedback[9];
} PreparedStamp;
typedef struct {
    VkUsnapProof proof;
    PreparedStamp stamp;
    RcRegistryPosition texture_position, texture_next_write;
    uint64_t texture_mapping, texture_protection;
    RsCount counts[VK_MCLS_N * VK_MUSE_N];
    uint32_t ncounts, flags;
    uint32_t snapshot_desc;
    uint8_t sealed;
} PreparedGroup;
typedef struct {
    const DescriptorPacket *packet;
    VkDescriptorSet allocated;
    PreparedGroup group[VK_BR_GROUPS];   // a changed object buffer need not invalidate unchanged sampled textures
} PreparedSet;
typedef struct {
    const VkBindRecipe *recipe;
    CbRes *owner;                       // packet/descriptor lifetime owner, checked before retained data is read
    VkCommandBuffer cb;
    uint64_t fence, incarnation, capture;
    uint32_t capacity, changed_sets, index;
    uint32_t dormant_index;
    uint32_t regular_snapshot_desc, regular_snapshot_member;
    uint32_t cpu_sample_generation;
    uint8_t cpu_sample_ineligible;
    uint8_t heap_owned, promotion_pending;
    uint64_t touched;
    uint32_t snapshot_count[VK_BR_MAX_BINDINGS];
    uint64_t refreshed[(VK_BR_MAX_DESC + 63) / 64];
    uint32_t renewable;                 // old aggregate passed its guard before any resolver ran
    uint32_t refreshed_groups;          // a resolver replaced a contribution to this set/group's old proof
    PreparedSlot *slot;
    VkDescSlot *desc;
    PreparedSet set[2];
} PreparedBindings;

#define PREP_RESIDENCY_COUNTERS(X) \
    X(lookups) X(hits) X(same_epoch) X(stale_epoch) X(promotions) X(demotions) X(drops) X(admission_failed) \
    X(promoted_valid_groups) X(promoted_skipped) X(promoted_resolved) \
    X(graphics_attempts) X(graphics_prepared) X(graphics_exact) \
    X(stable_attempts) X(stable_hits) X(stable_set_hits) X(sampled_members) X(sampled_reused) X(cpu_gate_hits) \
    X(local_groups) X(local_dirty) X(local_slots) X(local_hits) X(local_samples) X(local_ns) \
    X(ordered_feedback_reused) X(ordered_targets_reused) \
    X(mixed_attempts) X(mixed_complete) X(mixed_refused) X(mixed_loop_ns) X(mixed_ubo_ns) \
    X(mixed_group_hits) X(mixed_fresh_lookups) X(mixed_no_snapshot) \
    X(mixed_group_ns) X(mixed_fresh_ns) X(mixed_no_snapshot_ns) \
    X(layout_attempts) X(layout_indexed) X(layout_complete) X(layout_ops) X(layout_members) \
    X(layout_templates) X(layout_samples) X(layout_mixed_samples) X(layout_ns)
typedef struct {
#define PREP_COUNTER_FIELD(name) uint64_t name;
    PREP_RESIDENCY_COUNTERS(PREP_COUNTER_FIELD)
#undef PREP_COUNTER_FIELD
} PreparedResidencyStats;
static PreparedResidencyStats prepared_residency_totals;
typedef struct {
    const VkPipeInfo *info;
    int stage;
    uint32_t pad;
} RecipeKey;
static nvn_hmap binding_recipes;
typedef struct BindingFamily {
    struct BindingFamily *next;
    VkBindRecipe *recipe;
} BindingFamily;
#define BIND_FAMILY_BUCKETS 2048
static BindingFamily *binding_families[BIND_FAMILY_BUCKETS];
typedef struct {
    RecipeKey key;
    const VkBindRecipe *recipe;
} LocalRecipe;
typedef struct {
    uint64_t builds, descriptors, reused, snapshot_reused, resolved, ordered, checked, aggregate_skipped, proof_descriptors;
    uint64_t renewals, renewed_descriptors;
    uint64_t cache_hits, cache_misses, cache_evictions, cache_probes;
} PreparedStats;
static PreparedStats prepared_totals;   // atomic coarse transfers; descriptor loops touch only their owned context
typedef struct { uint64_t group, local, prepared, adopted, retry_attempts, retry_success;
    uint64_t early_probes, early_known, early_prepared, early_learned, early_misses, early_prefix, early_prior,
             early_leaders, early_reject[VK_POOL_REFUSE_COUNT], mesh_probed, mesh_matched, group_current; } PoolStats;
static PoolStats pool_stats_totals;
static uint64_t pool_retry_peak;

// What the draws, binds and dispatches keep from one call to the next while they record a command buffer: the state
// the command buffer holds (B), the signatures that let a draw skip its descriptor build or push (DS, RS, PB), the
// previous draw's shaders and pipeline (SM, PM), the shader lookup's caches (AC, stagem, slotm) and the submission's
// transient resources (res). A thread reaches the one it records with through dc; every thread starts with dc_main,
// the replay's, which is the only one while the replay records on a single thread. Shared tables (image views,
// shaders, descriptor lists, the texture pool sets, the stand-ins) stay file statics.
typedef struct {
    VkCpuSampleRead read;
    VkDescSlot packed;
    uint64_t handle;
    uint32_t descriptor, set, binding;
    uint16_t type;
    uint8_t stage, slot, separate, bound;
} CpuDrawSample;

typedef struct {
    VkNativeImageHold *owner;
    VkImage image;
    VkImageView view;
    const VkTexImage *content_recipe;
    uint64_t registration, serial, batch;
    uint32_t slot, binding, set;
    VkFormat format;
    uint64_t selected_content;
} NativeDispatchImage;

#include "vk_sampler_publication.h"

typedef struct {
    uint32_t generation, refs;
    VkSampler cells[VK_POOL_SAMP];
} SamplerCompatibility;
typedef struct {
    NvnSamplerAuthored *authored;
    SamplerCompatibility *compatibility;
    VkSamplerPublicationPolicy policy;
} SamplerSelection;
typedef struct {
    const VkExec *exec;
    RcRegistryPosition position;
    NvnSamplerAuthored *authored;
    VkSamplerPublicationPolicy policy;
} SamplerPending;
typedef struct {
    const VkExec *exec;
    RcRegistryPosition position;
    const dpool_t *original;
    VkDescriptorSet set;
    uint64_t pool_id, version, policy, generation, part;
    uint32_t index, count, populated;
} SamplerIssued;

typedef struct TextureTableRefresh TextureTableRefresh;
typedef struct NamedTableBase NamedTableBase;
enum { TABLE_PREFIX_IDLE, TABLE_PREFIX_REQUESTED, TABLE_PREFIX_READY };
typedef struct {
    const VkExec *exec;
    RcRegistryPosition position;
    uint64_t pool, authored, generation, set_generation, part, queue_prefix;
    VkDescriptorSet set;
    uint32_t index, live, kinds, cold, native_views, pending;
    uint8_t compute, replay;
} TextureTableIssued;

typedef struct {
    uint64_t address, size;
} DrawTargetRange;
typedef struct {
    uint64_t topology;
    uint32_t target_count, extent_count;
    DrawTargetRange targets[9];
    VkNativeEffectExtent extents[VK_NATIVE_EFFECT_EXTENTS];
} DrawTargetProjection;

#define ORDERED_FEEDBACK_SLOTS 8u
typedef struct {
    VkCpuSampleSelection selection;
    uint64_t handle;
    int slot;
} OrderedFeedbackMember;
typedef struct {
    OrderedFeedbackMember members[ORDERED_FEEDBACK_SLOTS];
    const EffectDeclaration *effect;
    VkCommandBuffer command;
    RcRegistryPosition at;
    uint64_t pass;
    uint32_t members_seen;
    int reused;
} OrderedFeedback;

typedef struct DrawCtx {
    OrderedFeedback ordered_feedback;
    const VkPipeInfo *ordered_bound_info;
    const VkDescSlot *ordered_bound_desc;
    struct {
        const EffectDeclaration *effect;
        RcRegistryPosition at;
        VkCommandBuffer command;
        VkPipeline pipeline;
        uint32_t pass, mask;
        VkOrderedDrawEvidence evidence;
    } ordered_targets;
    uint32_t mixed_uniform_region[8][18];
    VkMixedUniformGroup mixed_uniform_group;
    const VkExec *regular_scope;
    RcRegistryPosition regular_position;
    VkRegularBufferRead regular_reads[32];
    unsigned regular_count;
    struct {
        VkDescriptorBufferInfo descriptor;
        RcRegistryPosition read, write;
        uint64_t part, allocation, incarnation, changed_offset, changed_bytes;
        uint32_t member;
    } inline_uniform[8];
    unsigned inline_uniform_count, inline_uniform_binding;
    VkCommandBuffer regular_batch_cb;
    uint64_t regular_batch_scene;
    struct { void *storage; uint64_t part; } regular_batch[8];
    unsigned regular_batch_count;
    int regular_graphics;
    SamplerPending sampler_pending;
    SamplerIssued sampler_issue;
    RcRegistryPosition indirect_issue_at;
    RcRegistryPosition indirect_spare_at;
    VkPipeline indirect_pipeline;
    const VkPipeInfo *indirect_pipe_info;
    VkPipelineUse *indirect_pipe_use;
    TextureTableIssued table_issue;
    TextureTableRefresh *table_retry;
    VkTextureTableCut *table_prefix_cut;
    NamedTableBase *table_prefix_base;
    SamplerSelection table_retry_sampler;
    RcRegistryPosition table_prefix_at;
    uint64_t table_prefix_point;
    uint8_t table_prefix;
    CpuDrawSample *cpu_samples;
    uint32_t cpu_sample_count, cpu_sample_capacity;
    int cpu_sample_canceled, cpu_sample_retry;
    struct VolumeSampleObserved {
        VkImage image, source;
        VkImageView view;
        uint64_t address;
        uint32_t width, height, depth, layers, levels;
        VkFormat format;
        VkTextureVolumeOrigin origin;
        int derived;
    } volume_candidates[8], volume_selected[2];
    RcRegistryPosition volume_position;
    unsigned volume_cursor;
    int volume_pooled;
    int flat3d_pool_ready;              // this operation preflighted all reachable 3D pool sources
    CbRes *res;                          // transient resources of the submission being recorded (cb_res)
    uint64_t res_fence;                  // the submission they belong to
    CbState B;
    DsSig DS[2];
    RsState RS;
    const VkPipeInfo *rs_last;           // rs_list's last lookup
    const RsList *rs_last_l;
    uint32_t c0_dim[3], c0_binst;        // the dispatch size and base instance of the draw or dispatch being bound
    uint64_t bind_gen;                   // bumped by every bind op that writes ex->prog, ubo, ssbo, tex or img
    AcSlots AC[8];                       // answers_for: texture and image types per stage
    StageMemo stagem[STAGEM_N];          // find_stage: the shader serving each NVN stage, per program serial
    SlotMask slotm[SLOTM_N];             // slot_mask_of: the slots a (program, stage) translation reads
    int sf_mvprev;                       // shader_for asks for the vertex shader's previous-frame variant (motion)
    int mfb_stage;                       // the mesh fallback binds this NVN stage's resources (nvn_stage_of)
    const GfxShader *mfb_cur_vs;         // the mesh fallback's vertex stage (prepare_draw_ex)
    PbCount *pb_cap;                     // per-binding reuse: where the resolving descriptor's census count goes
    int pb_spoiled;                      // ... and it may not be kept
    PbEntry PB[PB_N];
    PbEntry *pb_e;                       // the build running, NULL when it keeps nothing
    uint64_t pb_key_cur[4];              // pb_take to pb_keep: the descriptor's values
    int pb_key_ok;                       // ... and whether it may be kept at all
    PbCount pb_cnt_cur;
    int mo_ovr_on;                       // per-object motion: mo_ovr replaces uniform bindings (ubo_info)
    VkDescriptorBufferInfo mo_ovr[2][32];   // [vertex, fragment][slot]; buffer 0: not replaced
    struct { int valid, has_fs; MemoKey k; const GfxShader *vs, *fs; } SM;   // the shader memo (shader_memo_on)
    struct { int valid; VkPipeState s; const VkPipeInfo *info; } PM;          // the pipeline memo (pipe_memo_on)
    ShaderPackets shader_packets;       // ready stage selections with exact shader dependencies, per recording context
    void *fm;                            // feedback_scan's memo per texture handle (FmEnt[FM_N]), made at first use
    void *mo_vm;                         // mvobj_pick's memo of the motion variant per vertex shader, made at first use
    struct { const void *d; uint64_t ind; VkDeviceSize at; } ma[64];   // mesh_ring_entry: entries filled ahead
    int ma_n, ma_i;                      // ... how many, and the next one a draw takes
    MeshAheadPlan mesh_ahead_plan;
    uint32_t ma_brk;                     // ... vk_exec_brk_now when they were filled
    TexMemo TM[TM_N];                    // bind_resources: sampled-texture descriptors (tm_take)
    VkWriteDescriptorSet bind_w[MAX_BINDINGS];   // bind_resources: write structs, packed descriptors, texel views
    VkWriteDescriptorSet mixed_w[MAX_BINDINGS];
    const VkBindRecipe *mixed_layout_writes;
    VkDescSlot bind_d[MAX_DESC];
    VkImage bind_images[MAX_DESC];
    VkDirectNativeSample direct_native_issue, direct_native_candidate[8];
    unsigned direct_native_count;
    DepthAuditDraw depth_audit;
    int depth_audit_active;
    struct PlaneSample {
        RcRegistryPosition read;
        VkImagePlane plane;
        VkImageView view;
        unsigned stage, set, binding;
        VkImageLayout layout;
    } plane_sample;
    VkImagePlaneWrite plane_attachments[9];
    VkImagePlaneWrite plane_storage[8];
    VkComputeStorageWrite compute_writes[8];
    struct {
        VkImage image;
        uint32_t set, binding, format, width, height, depth;
    } compute_declines[8];
    uint32_t compute_decline_count;
    VkComputeStorageRead compute_reads[8];
    VkImageView compute_read_view[8], compute_write_view[8];
    uint32_t compute_read_set[8], compute_read_binding[8], compute_write_set[8], compute_write_binding[8];
    VkDescriptorType compute_read_kind[8];
    uint32_t compute_read_count, compute_write_count;
    int original_direct_compute;
    uint32_t plane_storage_count;
    uint32_t plane_attachment_mask, plane_feedback_sampled;
    RcRegistryPosition plane_feedback_at;
    struct NativeOutputDispatch {
        VkNativeOutputTarget target;
        VkDescriptorBufferInfo packet;
        RcRegistryPosition at;
        uint64_t fence, program;
        VkImageView view;
        CbRes *packet_owner;
        VkNativeOutputCoverage coverage;
        VkImagePlaneWrite plane;
        int32_t words[4];
    } native_output;
    struct NativeOutputRead {
        RcRegistryPosition position;
        VkNativeOutputVersion version;
        VkImageView view;
        int fate;
    } native_output_read;
    VkBufferView bind_bv[MAX_DESC];
    VkDescriptorBufferInfo storage_buffers[MAX_BINDINGS]; // writable bindings resolved before any sampled bindings
    struct { VkImage image; uint64_t addr; } storage_writes[MAX_DESC];
    NativeDispatchImage custody[8];
    uint32_t n_custody;
    uint64_t native_indirect, native_selected[MAX_DESC];
    uint32_t n_storage_writes;           // prepared write intents; consumed only after a command is emitted
    uint64_t prep_incarnation;
    PreparedBindings prep[PREP_N];
    PreparedBindings *prep_hot[PREP_N]; // logical watch slots; objects swap with the dormant directory
    PreparedBindings *prep_dormant[PREP_DORMANT_N];
    uint64_t prep_dormant_lookup[PREP_BUCKETS];
    uint32_t prep_metadata_bytes;
    uint32_t prep_local_sample;
    uint64_t prep_dormant_failed_fence;
    uint8_t prep_dormant_failed;
    PreparedResidencyStats prep_residency;
    struct DrawCtx *prep_next_context;
    uint16_t prep_lookup[PREP_BUCKETS]; // bucket membership only; every resident can use any cache slot
    uint32_t prep_ubo[8][18], prep_ssbo[8][16], prep_tex[8][128], prep_img[8][32];
    uint32_t prep_dirty[VK_BR_GROUPS], prep_bytes;
    uint64_t prep_clock, prep_alloc_failed_fence;
    int prep_alloc_failed;
    PreparedStats prep_stats;
    PC_FIELD
    PoolStats pool_stats;               // owned context counters; transferred only with the command-buffer flush
    PreparedBindings *prepared_last;    // most recent prepared packet; cleared when its entry is evicted or state copied
    RecipeKey recipe_last;
    const VkBindRecipe *recipe_last_p;
    LocalRecipe recipe_cache[64];
    BufferPointerRead resolved_pointer_source;
    uint32_t resolved_descriptor_set, resolved_descriptor_binding;
    ResolvedBufferInput resolved_trace_packet[24];
    uint64_t resolved_trace_part;
    uint32_t resolved_trace_count;
    VkUsnapLease *prep_capture;          // ubo_info publishes the proof only when it used a submit snapshot
    RcEffectMemo *effect_memo[16];
    DrawTargetProjection target_projection;
    size_t effect_memo_bytes;
    void *effect_workspace;
    size_t effect_workspace_bytes;
    void *effect_read_workspace;
    size_t effect_read_workspace_bytes;
    RWT_HISTORY_FIELD
} DrawCtx;
static DrawCtx dc_main = {.bind_gen = 1};
static _Thread_local DrawCtx *dc = &dc_main;
static DrawCtx *prepared_contexts;
static PlatMutex prepared_context_lock = PLAT_MUTEX_INIT;
static uint32_t prepared_context_count = 1;
static void prepared_dispose(DrawCtx *cx);
static void prepared_residency_stats_collect(void);

static void shader_packet_stats_collect(void);
static void pool_stats_collect(void);
static void pool_requirement_diagnostics_collect(uint64_t frame);

static void prepared_stats_flush(DrawCtx *cx) {
    PC_FLUSH(cx);
#define RESIDENCY_FLUSH(name) \
    if (cx->prep_residency.name) __atomic_fetch_add(&prepared_residency_totals.name, cx->prep_residency.name, __ATOMIC_RELAXED);
    PREP_RESIDENCY_COUNTERS(RESIDENCY_FLUSH)
#undef RESIDENCY_FLUSH
    memset(&cx->prep_residency, 0, sizeof cx->prep_residency);
#define FLUSH(member) \
    if (cx->prep_stats.member) __atomic_fetch_add(&prepared_totals.member, cx->prep_stats.member, __ATOMIC_RELAXED)
    FLUSH(builds); FLUSH(descriptors); FLUSH(reused); FLUSH(snapshot_reused);
    FLUSH(resolved); FLUSH(ordered); FLUSH(checked); FLUSH(aggregate_skipped); FLUSH(proof_descriptors);
    FLUSH(renewals); FLUSH(renewed_descriptors);
    FLUSH(cache_hits); FLUSH(cache_misses); FLUSH(cache_evictions); FLUSH(cache_probes);
#undef FLUSH
    memset(&cx->prep_stats, 0, sizeof cx->prep_stats);
#define POOL_FLUSH(member) \
    if (cx->pool_stats.member) __atomic_fetch_add(&pool_stats_totals.member, cx->pool_stats.member, __ATOMIC_RELAXED)
    POOL_FLUSH(group); POOL_FLUSH(local); POOL_FLUSH(prepared); POOL_FLUSH(adopted);
    POOL_FLUSH(retry_attempts); POOL_FLUSH(retry_success);
    POOL_FLUSH(early_probes); POOL_FLUSH(early_known); POOL_FLUSH(early_prepared);
    POOL_FLUSH(early_learned); POOL_FLUSH(early_misses); POOL_FLUSH(early_prefix); POOL_FLUSH(early_prior);
    POOL_FLUSH(early_leaders);
    POOL_FLUSH(mesh_probed); POOL_FLUSH(mesh_matched); POOL_FLUSH(group_current);
    for (unsigned i = 0; i < VK_POOL_REFUSE_COUNT; i++) { POOL_FLUSH(early_reject[i]); }
#undef POOL_FLUSH
    memset(&cx->pool_stats, 0, sizeof cx->pool_stats);
    // Context-local increments avoid contending for shared cache lines on every shader selection. Publish with
    // the existing command-buffer flush; only the replay thread exchanges and reports these totals.
    for (unsigned stage = 0; stage < 8; stage++) {
        if (cx->shader_packets.hits[stage])
            __atomic_fetch_add(&shader_packet_totals.hits[stage], cx->shader_packets.hits[stage], __ATOMIC_RELAXED);
        if (cx->shader_packets.misses[stage])
            __atomic_fetch_add(&shader_packet_totals.misses[stage], cx->shader_packets.misses[stage], __ATOMIC_RELAXED);
        cx->shader_packets.hits[stage] = cx->shader_packets.misses[stage] = 0;
    }
    if (cx->shader_packets.checked)
        __atomic_fetch_add(&shader_packet_totals.checked, cx->shader_packets.checked, __ATOMIC_RELAXED);
    if (cx->shader_packets.incomplete)
        __atomic_fetch_add(&shader_packet_totals.incomplete, cx->shader_packets.incomplete, __ATOMIC_RELAXED);
    cx->shader_packets.checked = cx->shader_packets.incomplete = 0;
}

static void sampler_pending_clear(DrawCtx *cx) {
    nvn_sampler_authored_release(cx->sampler_pending.authored);
    cx->sampler_pending = (SamplerPending){0};
}

void vk_exec_draw_prepared_stats_flush(VkExec *ex) {
    DrawCtx *cx = ex->dc ? ex->dc : dc;
    sampler_pending_clear(cx);
    cx->sampler_issue = (SamplerIssued){0};
    cx->table_issue = (TextureTableIssued){0};
    prepared_stats_flush(cx);
}

// Only the replay thread collects/logs frame totals. Workers never write fields that it reads or resets; a worker
// flush spanning a collection can distribute related counts across adjacent windows without losing any total.
void vk_exec_draw_prepared_stats_collect(void) {
    prepared_stats_flush(dc);
#define COLLECT(member) vk_exec_frame.prep_##member += __atomic_exchange_n(&prepared_totals.member, 0, __ATOMIC_RELAXED)
    COLLECT(builds); COLLECT(descriptors); COLLECT(reused); COLLECT(snapshot_reused);
    COLLECT(resolved); COLLECT(ordered); COLLECT(checked); COLLECT(aggregate_skipped); COLLECT(proof_descriptors);
    COLLECT(renewals); COLLECT(renewed_descriptors);
    COLLECT(cache_hits); COLLECT(cache_misses); COLLECT(cache_evictions); COLLECT(cache_probes);
#undef COLLECT
    shader_packet_stats_collect();
    pool_stats_collect();
    effect_stats_collect();
    PC_COLLECT();
    prepared_residency_stats_collect();
}

static void prepared_residency_stats_collect(void) {
    static PreparedResidencyStats sum;
    static uint64_t logged;
#define RESIDENCY_COLLECT(name) sum.name += __atomic_exchange_n(&prepared_residency_totals.name, 0, __ATOMIC_RELAXED);
    PREP_RESIDENCY_COUNTERS(RESIDENCY_COLLECT)
#undef RESIDENCY_COLLECT
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (frame / 60 == logged) return;
    logged = frame / 60;
    if (rt_trace & RT_TRACE_PERF)
        rt_log("prepared residency: frame %llu: dormant lookups %llu hits %llu same epoch %llu stale %llu; "
               "promotions %llu demotions %llu drops %llu admission failed %llu; promoted valid groups %llu "
               "skipped descriptors %llu resolved descriptors %llu; contexts %u budget per context %u",
               (unsigned long long)frame, (unsigned long long)sum.lookups, (unsigned long long)sum.hits,
               (unsigned long long)sum.same_epoch, (unsigned long long)sum.stale_epoch,
               (unsigned long long)sum.promotions, (unsigned long long)sum.demotions,
               (unsigned long long)sum.drops, (unsigned long long)sum.admission_failed,
               (unsigned long long)sum.promoted_valid_groups, (unsigned long long)sum.promoted_skipped,
               (unsigned long long)sum.promoted_resolved,
               __atomic_load_n(&prepared_context_count, __ATOMIC_RELAXED), PREP_BYTES_LIMIT);
    if ((rt_trace & RT_TRACE_PERF) && sum.graphics_attempts)
        rt_log("prepared local buffers: frame %llu graphics %llu prepared %llu exact %llu; "
               "groups %llu dirty %llu slots %llu hits %llu sampled ns %llu/%llu",
               (unsigned long long)frame, (unsigned long long)sum.graphics_attempts,
               (unsigned long long)sum.graphics_prepared, (unsigned long long)sum.graphics_exact,
               (unsigned long long)sum.local_groups, (unsigned long long)sum.local_dirty,
               (unsigned long long)sum.local_slots, (unsigned long long)sum.local_hits,
               (unsigned long long)sum.local_ns, (unsigned long long)sum.local_samples);
    if (route_cadence_work_capture && (sum.ordered_feedback_reused || sum.ordered_targets_reused))
        rt_log("ordered draw packets: frame %llu feedback %llu targets %llu",
               (unsigned long long)frame, (unsigned long long)sum.ordered_feedback_reused,
               (unsigned long long)sum.ordered_targets_reused);
    if (sum.mixed_attempts)
        rt_log("mixed binding work frame=%llu attempts=%llu complete=%llu refused=%llu loop_ns=%llu ubo_ns=%llu "
               "group=%llu fresh=%llu no_snapshot=%llu group_ns=%llu fresh_ns=%llu no_snapshot_ns=%llu",
               (unsigned long long)frame, (unsigned long long)sum.mixed_attempts, (unsigned long long)sum.mixed_complete,
               (unsigned long long)sum.mixed_refused, (unsigned long long)sum.mixed_loop_ns,
               (unsigned long long)sum.mixed_ubo_ns, (unsigned long long)sum.mixed_group_hits,
               (unsigned long long)sum.mixed_fresh_lookups, (unsigned long long)sum.mixed_no_snapshot,
               (unsigned long long)sum.mixed_group_ns, (unsigned long long)sum.mixed_fresh_ns,
               (unsigned long long)sum.mixed_no_snapshot_ns);
    if (sum.layout_attempts)
        rt_log("mixed layout frame=%llu attempts=%llu indexed=%llu complete=%llu ops=%llu members=%llu "
               "templates=%llu sampled=%llu mixed_samples=%llu ns=%llu",
               (unsigned long long)frame, (unsigned long long)sum.layout_attempts,
               (unsigned long long)sum.layout_indexed, (unsigned long long)sum.layout_complete,
               (unsigned long long)sum.layout_ops, (unsigned long long)sum.layout_members,
               (unsigned long long)sum.layout_templates, (unsigned long long)sum.layout_samples,
               (unsigned long long)sum.layout_mixed_samples, (unsigned long long)sum.layout_ns);
    if ((route_cadence_on || (rt_trace & RT_TRACE_PERF)) && (sum.stable_attempts || sum.sampled_members))
        rt_log("prepared draw packets: frame %llu stable eligible %llu hit %llu miss %llu bound sets %llu; "
               "sampled slots %llu hit %llu miss %llu; CPU registration skips %llu",
               (unsigned long long)frame, (unsigned long long)sum.stable_attempts,
               (unsigned long long)sum.stable_hits, (unsigned long long)(sum.stable_attempts - sum.stable_hits),
               (unsigned long long)sum.stable_set_hits, (unsigned long long)sum.sampled_members,
               (unsigned long long)sum.sampled_reused, (unsigned long long)(sum.sampled_members - sum.sampled_reused),
               (unsigned long long)sum.cpu_gate_hits);
    memset(&sum, 0, sizeof sum);
}

static void pool_stats_collect(void) {
    static PoolStats sum;
    static uint64_t logged;
#define POOL_COLLECT(member) sum.member += __atomic_exchange_n(&pool_stats_totals.member, 0, __ATOMIC_RELAXED)
    POOL_COLLECT(group); POOL_COLLECT(local); POOL_COLLECT(prepared); POOL_COLLECT(adopted);
    POOL_COLLECT(retry_attempts); POOL_COLLECT(retry_success);
    POOL_COLLECT(early_probes); POOL_COLLECT(early_known); POOL_COLLECT(early_prepared);
    POOL_COLLECT(early_learned); POOL_COLLECT(early_misses); POOL_COLLECT(early_prefix); POOL_COLLECT(early_prior);
    POOL_COLLECT(early_leaders);
    POOL_COLLECT(mesh_probed); POOL_COLLECT(mesh_matched); POOL_COLLECT(group_current);
    for (unsigned i = 0; i < VK_POOL_REFUSE_COUNT; i++) { POOL_COLLECT(early_reject[i]); }
#undef POOL_COLLECT
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (frame / 60 == logged) return;
    logged = frame / 60;
    if (rt_trace & RT_TRACE_PERF)
        rt_log("pool preparation: frame %llu: group hits %llu, chunk hits %llu, preparations %llu, adopted %llu; "
               "pending attempts %llu, completed %llu, peak %llu; early probes %llu, known %llu, prepared %llu, "
               "learned %llu, selector misses %llu, prefix refusals %llu, prior-group refusals %llu, leaders %llu",
               (unsigned long long)frame, (unsigned long long)sum.group, (unsigned long long)sum.local,
               (unsigned long long)sum.prepared, (unsigned long long)sum.adopted,
               (unsigned long long)sum.retry_attempts, (unsigned long long)sum.retry_success,
               (unsigned long long)__atomic_load_n(&pool_retry_peak, __ATOMIC_RELAXED),
               (unsigned long long)sum.early_probes, (unsigned long long)sum.early_known,
               (unsigned long long)sum.early_prepared, (unsigned long long)sum.early_learned,
               (unsigned long long)sum.early_misses, (unsigned long long)sum.early_prefix,
               (unsigned long long)sum.early_prior, (unsigned long long)sum.early_leaders);
    if (rt_trace & RT_TRACE_PERF)
        rt_log("pool eligibility: frame %llu: prior %llu, ordered prefix %llu, prefix limit %llu, invalid %llu, "
               "unknown family %llu, format %llu, disabled %llu, special %llu",
               (unsigned long long)frame,
               (unsigned long long)sum.early_reject[VK_POOL_REFUSE_PRIOR],
               (unsigned long long)sum.early_reject[VK_POOL_REFUSE_ORDERED],
               (unsigned long long)sum.early_reject[VK_POOL_REFUSE_LIMIT],
               (unsigned long long)sum.early_reject[VK_POOL_REFUSE_INVALID],
               (unsigned long long)sum.early_reject[VK_POOL_REFUSE_FAMILY],
               (unsigned long long)sum.early_reject[VK_POOL_REFUSE_FORMAT],
               (unsigned long long)sum.early_reject[VK_POOL_REFUSE_DISABLED],
               (unsigned long long)sum.early_reject[VK_POOL_REFUSE_SPECIAL]);
    if (rt_trace & RT_TRACE_PERF)
        rt_log("pool scheduling: frame %llu: unchanged group updates skipped %llu, direct mesh probes %llu, matches %llu",
               (unsigned long long)frame, (unsigned long long)sum.group_current,
               (unsigned long long)sum.mesh_probed, (unsigned long long)sum.mesh_matched);
    pool_requirement_diagnostics_collect(frame);
    memset(&sum, 0, sizeof sum);
}

static void shader_packet_stats_collect(void) {
    static uint64_t hits[8], misses[8], checked, incomplete, logged;
    for (unsigned i = 0; i < 8; i++) {
        hits[i] += __atomic_exchange_n(&shader_packet_totals.hits[i], 0, __ATOMIC_RELAXED);
        misses[i] += __atomic_exchange_n(&shader_packet_totals.misses[i], 0, __ATOMIC_RELAXED);
    }
    checked += __atomic_exchange_n(&shader_packet_totals.checked, 0, __ATOMIC_RELAXED);
    incomplete += __atomic_exchange_n(&shader_packet_totals.incomplete, 0, __ATOMIC_RELAXED);
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (frame / 60 == logged) return;
    logged = frame / 60;
    if ((rt_trace & RT_TRACE_PERF) && resource_prep_mode()) {
        uint64_t all_hits = 0, all_misses = 0;
        for (unsigned i = 0; i < 8; i++) all_hits += hits[i], all_misses += misses[i];
        rt_log("shader packets: frame %llu: hits %llu misses %llu checked %llu not admitted %llu; "
               "stage hits VS %llu FS %llu CS %llu task %llu mesh %llu",
               (unsigned long long)frame, (unsigned long long)all_hits, (unsigned long long)all_misses,
               (unsigned long long)checked, (unsigned long long)incomplete,
               (unsigned long long)hits[NVN_STAGE_VS], (unsigned long long)hits[NVN_STAGE_FS],
               (unsigned long long)hits[NVN_STAGE_CS], (unsigned long long)hits[NVN_STAGE_TASK],
               (unsigned long long)hits[NVN_STAGE_MESH]);
    }
    memset(hits, 0, sizeof hits), memset(misses, 0, sizeof misses), checked = incomplete = 0;
}

// A copied replay state did not execute this context's binding notifications. Keep immutable recipes resident,
// but force every set to inspect the newly adopted inputs before using any resolved descriptor again.
void vk_exec_draw_state_adopted(VkExec *ex) {
    DrawCtx *cx = ex->dc ? ex->dc : dc;
    for (unsigned g = 0; g < VK_BR_GROUPS; g++) cx->prep_dirty[g] = UINT32_MAX;
    cx->prepared_last = NULL;
    cx->B.res_valid = 0;
    prepared_stats_flush(cx);
}

void *vk_exec_draw_ctx_new(void) {
    DrawCtx *c = calloc(1, sizeof *c);
    if (!c) rt_fatal("vk: out of memory (draw context)");
    c->bind_gen = 1;
    plat_mutex_lock(&prepared_context_lock);
    c->prep_next_context = prepared_contexts;
    prepared_contexts = c;
    __atomic_add_fetch(&prepared_context_count, 1, __ATOMIC_RELAXED);
    plat_mutex_unlock(&prepared_context_lock);
    return c;
}

void vk_exec_draw_ctx_use(void *c) { dc = c ? c : &dc_main; }

#define EFFECT_MEMO_SLOTS 16u
#define EFFECT_MEMO_CONTEXT_BYTES (512u * 1024u)
static uint64_t effect_memo_live_bytes,effect_memo_live_slots;
static RcEffectMemo *effect_memo_for(DrawCtx *cx,const GfxShader *shader,int stage) {
    uintptr_t key=(uintptr_t)shader>>4;
    key^=key>>17;key^=(uintptr_t)(unsigned)stage*0x9e3779b1u;
    unsigned slot=(unsigned)key&(EFFECT_MEMO_SLOTS-1);
    if(cx->effect_memo[slot])return cx->effect_memo[slot];
    size_t bytes=rc_effect_memo_size();
    if(!bytes || bytes>EFFECT_MEMO_CONTEXT_BYTES/EFFECT_MEMO_SLOTS ||
       cx->effect_memo_bytes>EFFECT_MEMO_CONTEXT_BYTES-bytes)return NULL;
    void *storage=malloc(bytes);if(!storage)return NULL;
    RcEffectMemo *memo=rc_effect_memo_init(storage,bytes);
    if(!memo){free(storage);return NULL;}
    cx->effect_memo[slot]=memo;cx->effect_memo_bytes+=bytes;
    __atomic_add_fetch(&effect_memo_live_bytes,bytes,__ATOMIC_RELAXED);
    __atomic_add_fetch(&effect_memo_live_slots,1,__ATOMIC_RELAXED);
    return memo;
}
static void effect_memo_release(DrawCtx *cx) {
    for(unsigned i=0;i<EFFECT_MEMO_SLOTS;i++)if(cx->effect_memo[i]) {
        free(cx->effect_memo[i]);cx->effect_memo[i]=NULL;
        __atomic_sub_fetch(&effect_memo_live_slots,1,__ATOMIC_RELAXED);
    }
    __atomic_sub_fetch(&effect_memo_live_bytes,cx->effect_memo_bytes,__ATOMIC_RELAXED);
    cx->effect_memo_bytes=0;
}


// Tables the chunks of a parallel group (vk_exec.c "replay workers") share, locked only while a chunk records: outside
// groups the submitting thread alone replays, and these lookups run per draw.
static PlatMutex shader_lock = PLAT_MUTEX_INIT;   // shader_tab
static PlatMutex rs_lock = PLAT_MUTEX_INIT;       // rs_lists
static PlatMutex pool_mt = PLAT_MUTEX_INIT;       // pool_sync from a chunk

static void scratch_release(ScratchUse *);
static void effect_adopt_prefix_inputs(VkExec *, CbRes *);

static void cb_release_gpu_resources(CbRes *r) {
    VkCtx *c = vk_ctx();
    for (int i = 0; i < r->npools; i++) {
        vkResetDescriptorPool(c->device, r->pools[i], 0);
        plat_mutex_lock(&spare_lock);
        int kept = nspare_pool < SPARE_POOLS;
        if (kept) spare_pool[nspare_pool++] = r->pools[i];
        plat_mutex_unlock(&spare_lock);
        if (!kept) vkDestroyDescriptorPool(c->device, r->pools[i], NULL);
    }
    for (int i = 0; i < r->npipelines; i++) vk_pipeline_use_release(&r->pipelines[i]);
    free(r->pipelines);
    r->pipelines = NULL;
    r->npipelines = r->cpipelines = 0;
    vk_regular_snapshot_release(r->regular_arena);
    for (int i = 0; i < r->nchunks; i++) scratch_release(r->chunks[i].use);
    for (int i = 0; i < r->nmesh_pages; i++) scratch_release(r->mesh_pages[i].use);
    free(r->mesh_pages);
    r->mesh_pages = NULL; r->nmesh_pages = 0;
    PacketBlock *packet = r->packets;
    while (packet) {
        PacketBlock *next = packet->next;
        plat_mutex_lock(&spare_lock);
        int kept = nspare_packets < SPARE_PACKET_BLOCKS;
        if (kept) packet->next = spare_packets, spare_packets = packet, nspare_packets++;
        plat_mutex_unlock(&spare_lock);
        if (!kept) free(packet);
        packet = next;
    }
    vk_texture_publication_release(r->images);
    free(r->pools);
    free(r->chunks);
    r->pools = NULL;
    r->chunks = NULL;
    r->packets = NULL;
    r->images = NULL;
    r->regular_arena = NULL;
    r->npools = 0;
    r->nchunks = 0;
}

static void cb_finish(CbRes *r, int completed, int may_have_executed) {
    if (r->gpa_writes) {
        if (!completed) vk_gpa_write_abandon(r->gpa_writes, may_have_executed && r->committed_gpa);
        else if (r->committed_gpa) vk_gpa_write_complete(r->gpa_writes, r->fence);
        else vk_gpa_write_cancel(r->gpa_writes);
    }
    for (int i = 0; i < r->nwritten; i++) {
        Range *w = &r->written[i];
        if (!completed) {
            if (w->authority.id) rc_registry_write_abandon(rc_registry_runtime(), w->authority,
                may_have_executed && i < r->committed_written);
            continue;
        }
        if (i >= r->committed_written) {
            if (w->authority.id) rc_registry_write_cancel(rc_registry_runtime(), w->authority);
            continue;
        }
        if (w->authority.id) {
            // Recording alone is cancelable. This callback proves the owning batch reached completion.
            rc_registry_write_submit(rc_registry_runtime(), w->authority, r->fence);
            // Mirror writeback may still be lazy, or followed by a shadow writeback callback. Only the memory
            // adapter may reconcile these ranges after proving guest visibility; a fence alone is not that proof.
            rc_registry_write_complete(rc_registry_runtime(), w->authority, w->cpu_visible);
        }
        if (w->back) vk_gpu_written_back(w->addr, w->size);
        else vk_gpu_written(w->addr, w->size);
    }
    cb_release_gpu_resources(r);
    free(r->written);
    free(r);
}

static void cb_done(void *arg) { cb_finish(arg, 1, 1); }
static void cb_cancel(void *arg, int may_have_executed) { cb_finish(arg, 0, may_have_executed); }

void vk_exec_draw_new_cb(void) {
    prepared_stats_flush(dc);
    memset(&dc->B, 0, sizeof dc->B);
    dc->prep_incarnation++;
}

void vk_exec_draw_prefix_complete(VkExec *ex) {
    DrawCtx *d = ex->dc;
    if (!d) return;
    CbRes *r = d->res;
    if (!r || d->res_fence != ex->fence) return;
    // A later original operation needs its own recording owner. Older prepared packets fail their owner check.
    // The scene callback keeps the old owner and its CPU reconciliation data until the original fence.
    d->res = NULL;
    d->res_fence = 0;
    effect_adopt_prefix_inputs(ex, r);
    cb_release_gpu_resources(r);
}

// Backend helper dispatches record their own layouts and descriptors outside bind_resources. The next game dispatch
// must restore both its pipeline and its bindings; its submission-owned prepared packets themselves remain usable.
static void compute_bindings_disturbed(DrawCtx *cx) {
    cx->B.pipe[1] = VK_NULL_HANDLE;
    memset(&cx->B.descriptors[1], 0, sizeof cx->B.descriptors[1]);
}

void vk_exec_draw_shaders(const GfxShader **vs, const GfxShader **fs) {
    DrawCtx *const cx = dc;
    *vs = cx->B.st_valid ? cx->B.st.vs : NULL;
    *fs = cx->B.st_valid ? cx->B.st.fs : NULL;
}

// Marks a dispatch about to be recorded (vk.h vk_pass_mark_begin); the caller ends it after the dispatch.
static VkPassMark *dispatch_mark(VkExec *ex, const GfxShader *cs, uint32_t x, uint32_t y, uint32_t z) {
    VkPassMark *m = vk_pass_mark_begin(ex->cb, VK_MARK_DISPATCH, ex->fence);
    if (!m) return NULL;
    m->step = ex->mark_dispatches++;
    m->w = x, m->h = y, m->d = z, m->draws = 0, m->ncolor = 0;
    m->first[0] = cs, m->first[1] = m->last[0] = m->last[1] = NULL;
    return m;
}

static CbRes *cb_res(VkExec *ex) {
    DrawCtx *d = ex->dc;
    if (d->res && d->res_fence == ex->fence) return d->res;
    CbRes *r = calloc(1, sizeof *r);
    if (!r) rt_fatal("vk: out of memory");
    r->fence = ex->fence;
    d->res = r, d->res_fence = ex->fence;
    memset(&d->B, 0, sizeof d->B);
    d->prep_incarnation++;
    vk_completion_add_owned(ex->fence, cb_done, cb_cancel, r);
    return r;
}

static void pipeline_recording_use(VkExec *ex, VkPipelineUse *use) {
    if (!use) return;
    CbRes *r = cb_res(ex);
    // Keep one reference per native handle in this owner, even when many dispatches bind it.
    for (int i = r->npipelines; i > 0; i--)
        if (r->pipelines[i - 1] == use) return;
    if (r->npipelines == r->cpipelines) r->pipelines = grow(r->pipelines, &r->cpipelines, sizeof *r->pipelines);
    vk_pipeline_use_retain(use);
    r->pipelines[r->npipelines++] = use;
}

static const DescriptorPacket *descriptor_packet(VkExec *ex, const VkDescSlot *data, uint32_t bytes) {
    RWD_STAGE(work_packet_copy, RWT_STAGE_PACKET_COPY);
    CbRes *r = cb_res(ex);
    uint32_t size = (uint32_t)((sizeof(DescriptorPacket) + bytes + 7u) & ~7u);
    if (size > PACKET_BLOCK_BYTES) return NULL;
    PacketBlock *b = r->packets;
    if (!b || size > PACKET_BLOCK_BYTES - b->used) {
        // The original copied path remains available when an unusually long submission exhausts the host arena.
        if (r->packet_bytes >= PACKET_ARENA_LIMIT) return NULL;
        plat_mutex_lock(&spare_lock);
        b = spare_packets;
        if (b) spare_packets = b->next, nspare_packets--;
        plat_mutex_unlock(&spare_lock);
        if (!b) b = malloc(sizeof *b);
        if (!b) return NULL;
        b->used = 0, b->next = r->packets, r->packets = b;
        r->packet_bytes += PACKET_BLOCK_BYTES;
    }
    DescriptorPacket *p = (DescriptorPacket *)&b->data[b->used];
    b->used += size;
    p->bytes = bytes, p->reserved = 0;
    if (bytes) memcpy(p->data, data, bytes);
    return p;
}

static unsigned scratch_reclaim(void *context, const RcAdmissionVector *deficit) {
    (void)context;
    Chunk retired[SPARE_CHUNKS];
    unsigned n = 0;
    RcAdmissionVector remaining = {{0}};
    if (deficit) {
        remaining = *deficit;
        if (!plat_mutex_trylock(&spare_lock)) return RC_BUDGET_RECLAIM_BUSY;
    } else plat_mutex_lock(&spare_lock);
    for (int i = nspare_chunk; i > 0;) {
        --i;
        RcAdmissionVector cost;
        if (deficit && (resource_core_vma_allocation_cost(spare_chunk[i].alloc, &cost) != RC_ADMISSION_OK ||
                        !resource_core_budget_reclaim_use(&remaining, &cost))) continue;
        retired[n++] = spare_chunk[i];
        spare_chunk[i] = spare_chunk[--nspare_chunk];
    }
    plat_mutex_unlock(&spare_lock);
    for (unsigned i = 0; i < n; i++)
        resource_core_vma_destroy_buffer(vk_ctx()->vma, retired[i].buf, retired[i].alloc);
    return n ? RC_BUDGET_RECLAIM_DESTROYED : RC_BUDGET_RECLAIM_NONE;
}

static void scratch_register(void *unused) {
    (void)unused;
    uint32_t domains = ((UINT32_C(1) << RC_ADMISSION_MAX_DOMAINS) - 1) & ~(UINT32_C(1) << RC_BUDGET_STAGING);
    if (resource_core_budget_register_idle_reclaimer(RC_BUDGET_BUFFER, domains, scratch_reclaim, NULL) != RC_ADMISSION_OK)
        rt_fatal("vk: cannot register replay scratch reclaimer");
}

static void scratch_attach(Chunk *chunk, uint64_t fence) {
    ScratchUse *use = malloc(sizeof *use);
    if (!use) rt_fatal("vk: replay scratch custody allocation failed");
    plat_mutex_lock(&spare_lock);
    *use = (ScratchUse){.next = scratch_active, .buffer = chunk->buf, .alloc = chunk->alloc, .map = chunk->map,
        .size = chunk->size, .fence = fence, .refs = 1};
    chunk->use = scratch_active = use;
    plat_mutex_unlock(&spare_lock);
}

static void scratch_release(ScratchUse *use) {
    if (!use || __atomic_sub_fetch(&use->refs, 1, __ATOMIC_ACQ_REL)) return;
    plat_mutex_lock(&spare_lock);
    ScratchUse **link = &scratch_active;
    while (*link && *link != use) link = &(*link)->next;
    if (!*link) rt_fatal("vk: replay scratch lost its original owner");
    *link = use->next;
    int keep = use->size == (use->map ? CHUNK_BYTES : MESH_ARGUMENT_PAGE_BYTES) && nspare_chunk < SPARE_CHUNKS;
    if (keep) spare_chunk[nspare_chunk++] = (Chunk){.buf = use->buffer, .alloc = use->alloc,
        .map = use->map, .size = use->size};
    plat_mutex_unlock(&spare_lock);
    if (!keep) resource_core_vma_destroy_buffer(vk_ctx()->vma, use->buffer, use->alloc);
    free(use);
}

void vk_regular_buffer_storage_retain(void *owner, VkRegularBufferStorage kind) {
    if (kind == REGULAR_STORAGE_ARENA) vk_regular_snapshot_retain(owner);
    else if (kind == REGULAR_STORAGE_SCRATCH) __atomic_add_fetch(&((ScratchUse *)owner)->refs, 1, __ATOMIC_RELAXED);
    else if (kind == REGULAR_STORAGE_GPA_TABLE) vk_gpa_binding_retain(owner);
    else vk_regular_device_owner_retain(owner, kind);
}

void vk_regular_buffer_storage_release(void *owner, VkRegularBufferStorage kind) {
    if (kind == REGULAR_STORAGE_ARENA) vk_regular_snapshot_release(owner);
    else if (kind == REGULAR_STORAGE_SCRATCH) scratch_release(owner);
    else if (kind == REGULAR_STORAGE_GPA_TABLE) vk_gpa_binding_release(owner);
    else vk_regular_device_owner_release(owner, kind);
}
static int scratch_spare_take(Chunk *out, int mapped) {
    int found = 0;
    plat_mutex_lock(&spare_lock);
    for (int i = nspare_chunk - 1; i >= 0; --i) {
        if (!!spare_chunk[i].map != mapped) continue;
        *out = spare_chunk[i];
        spare_chunk[i] = spare_chunk[--nspare_chunk];
        found = 1;
        break;
    }
    plat_mutex_unlock(&spare_lock);
    return found;
}
static int scratch_spare_ready(void *context) {
    const uint64_t request = *(const uint64_t *)context;
    plat_mutex_lock(&spare_lock);
    int ready = 0;
    if (request <= CHUNK_BYTES)
        for (int i = 0; i < nspare_chunk && !ready; ++i) ready = spare_chunk[i].map != NULL;
    plat_mutex_unlock(&spare_lock);
    return ready;
}

static uint64_t scratch_prior(uint64_t fence, uint64_t requested, int mapped, const RcVmaDependency *dependency) {
    uint64_t prior = 0, handed = vk_sync_handed_final_fence();
    plat_mutex_lock(&spare_lock);
    for (ScratchUse *use = scratch_active; use; use = use->next)
        if (use->fence < fence && use->fence <= handed &&
            ((!!use->map == mapped && use->size == (mapped ? CHUNK_BYTES : MESH_ARGUMENT_PAGE_BYTES) &&
              requested <= use->size) ||
             resource_core_vma_dependency_candidate(dependency, use->alloc)) &&
            (!prior || use->fence < prior)) prior = use->fence;
    plat_mutex_unlock(&spare_lock);
    return prior;
}

static VkResult scratch_try(VkExec *ex, uint64_t size, VkBuffer *buf, VkDeviceSize *off, uint8_t **out,
                            RcVmaDependency *dependency) {
    static PlatOnce once = PLAT_ONCE_INIT;
    plat_once(&once, scratch_register, NULL);
    if (!size || size > UINT64_MAX - 255) return VK_ERROR_OUT_OF_HOST_MEMORY;
    size = (size + 255) & ~255ull;
    CbRes *r = cb_res(ex);
    Chunk *c = r->nchunks ? &r->chunks[r->nchunks - 1] : NULL;
    if (!c || size > c->size - c->used) {
        uint64_t n = size > CHUNK_BYTES ? size : CHUNK_BYTES;
        if (r->nchunks == r->cchunks) r->chunks = grow(r->chunks, &r->cchunks, sizeof *r->chunks);
        c = &r->chunks[r->nchunks];
        if (n != CHUNK_BYTES || !scratch_spare_take(c, 1)) {
            VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n,
                .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                .requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
            VmaAllocationInfo info;
            *c = (Chunk){0};
            RcVmaRequest request = {.producer = RC_BUDGET_BUFFER, .required = 1, .dependency = dependency};
            VkResult result = resource_core_vma_create_buffer(&request, vk_ctx()->vma, &bi, &ai, &c->buf,
                                                             &c->alloc, &info, NULL);
            if (result != VK_SUCCESS) return result;
            c->map = info.pMappedData;
            if (!c->map) rt_fatal("vk: admitted replay scratch has no mapping");
            c->size = n;
        }
        c->used = 0;
        scratch_attach(c, ex->fence);
        r->nchunks++;
    }
    *buf = c->buf;
    *off = c->used;
    *out = c->map + c->used;
    c->used += size;
    return VK_SUCCESS;
}

#include "vk_copy_buffer_image.h"

uint8_t *vk_regular_transfer_scratch(VkExec *ex, uint64_t bytes, VkBuffer *buffer,
                                      VkDeviceSize *offset, void **storage) {
    if (!ex->dc) ex->dc = dc;
    uint8_t *data;
    if (scratch_try(ex, bytes, buffer, offset, &data, NULL) != VK_SUCCESS) return NULL;
    CbRes *owner = cb_res(ex);
    *storage = owner->chunks[owner->nchunks - 1].use;
    return data;
}

static uint8_t *scratch(VkExec *ex, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    uint8_t *result = NULL;
    VkResult status = scratch_try(ex, size, buf, off, &result, NULL);
    // Some older callers hold a guest read window. Preserve that call contract and its single pressure retry.
    if (status == VK_NOT_READY || status == VK_ERROR_OUT_OF_HOST_MEMORY || status == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        vk_mem_give_back();
        status = scratch_try(ex, size, buf, off, &result, NULL);
    }
    if (status != VK_SUCCESS) rt_fatal("vk: transient buffer of %llu bytes failed (%d)", (unsigned long long)size, status);
    return result;
}

static uint8_t *regular_scratch(VkExec *ex, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    RcVmaDependency dependency = {0};
    uint8_t *result = NULL;
    VkResult status = scratch_try(ex, size, buf, off, &result, &dependency);
    if (status == VK_NOT_READY || status == VK_ERROR_OUT_OF_HOST_MEMORY || status == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        // Source acquisition is finished. The caller holds private bytes and owns no guest/source locks while waiting.
        uint64_t prior = scratch_prior(ex->fence, size, 1, &dependency);
        if (vk_regular_buffer_progress(&dependency, ex->fence, prior, scratch_spare_ready, &size))
            status = scratch_try(ex, size, buf, off, &result, NULL);
        RcRegistryPosition at = vk_exec_resource_position();
        rt_log("resource-core regular-buffer scratch-recovery scene=%llu ordinal=%llu earlier=%llu bytes=%llu result=%d",
               (unsigned long long)at.scene, (unsigned long long)at.ordinal,
               (unsigned long long)prior, (unsigned long long)size, (int)status);
    }
    if (status == VK_ERROR_DEVICE_LOST) vk_device_lost_check(status, "recording a captured regular buffer input");
    if (status != VK_SUCCESS)
        rt_fatal("vk: original buffer scratch admission of %llu bytes failed (%d)", (unsigned long long)size, status);
    return result;
}


static void note_written(VkExec *ex, uint64_t addr, uint64_t size, const VkMemSpan *span) {
    CbRes *r = cb_res(ex);
    int visible = vk_mem_cpu_visible_span(span, addr, size);
    int declared=resource_effects_buffer_prepare(addr,size,visible);
    for (int i = 0; i < r->nwritten; i++)
        if (r->written[i].addr == addr && r->written[i].size == size) {
            r->written[i].cpu_visible &= visible; // One owner can contain writes through different backings.
            if(!declared && !r->written[i].authority.id)
                rc_registry_write_begin(rc_registry_runtime(),(RcSourceRange){1,addr,size},
                                        RC_REGISTRY_BUFFER,&r->written[i].authority);
            return;
        }
    if (r->nwritten == r->cwritten) r->written = grow(r->written, &r->cwritten, sizeof *r->written);
    Range *w = &r->written[r->nwritten++];
    *w = (Range){.addr = addr, .size = size, .back = vk_mem_mirrored(addr, size), .cpu_visible = visible};
    // Publish exclusion before sampled-resource resolution or Vulkan command emission can use this range.
    // Failure poisons registry certification; it must never be mistaken for an unchanged CPU source.
    if (!declared)
        rc_registry_write_begin(rc_registry_runtime(), (RcSourceRange){1, addr, size}, RC_REGISTRY_BUFFER, &w->authority);
    vk_mem_gpu_pending(addr, size);
}

static void cancel_unrecorded_writes(VkExec *ex) {
    CbRes *r = ex->dc->res;
    if (!r || ex->dc->res_fence != ex->fence) return;
    while (r->nwritten > r->committed_written) {
        Range *w = &r->written[--r->nwritten];
        if (w->authority.id) rc_registry_write_cancel(rc_registry_runtime(), w->authority);
    }
    if (r->gpa_writes && !r->committed_gpa) {
        vk_gpa_write_cancel(r->gpa_writes);
        r->gpa_writes = NULL;
    }
}

static void commit_recorded_writes(VkExec *ex) {
    resource_effects_buffers_commit();
    effect_native_storage_issued(ex);
    resource_effects_opaque_commit();
    effect_gpa_commit();
    effect_capture_dump();
    CbRes *r = ex->dc->res;
    if (r && ex->dc->res_fence == ex->fence) {
        r->committed_written = r->nwritten;
        r->committed_gpa |= r->gpa_writes != NULL;
    }
}

// ---- stand-ins for what a binding names but the game did not bind (zeros, a 1x1 image, the default sampler)

enum { DV_1D, DV_1D_ARRAY, DV_2D, DV_2D_ARRAY, DV_3D, DV_CUBE, DV_CUBE_ARRAY, DV_2D_MS, DV_2D_MS_ARRAY, DV_COUNT };

static struct {
    int ready;
    VkBuffer zbuf;
    VmaAllocation zalloc;
    VkBufferView zview;
    VkBuffer sink;                       // ssbo_info: an unresolved storage buffer a shader writes (zbuf stays zero)
    VmaAllocation sink_alloc;
    VkSampler samp, samp_shadow;
    struct { VkImage image; VmaAllocation alloc; VkImageView view, sview; } img[DV_COUNT];
} Z;

static const struct { VkImageType t; VkImageViewType vt; uint32_t layers; VkSampleCountFlagBits s; VkImageCreateFlags f; } dinfo[DV_COUNT] = {
    {VK_IMAGE_TYPE_1D, VK_IMAGE_VIEW_TYPE_1D, 1, VK_SAMPLE_COUNT_1_BIT, 0},
    {VK_IMAGE_TYPE_1D, VK_IMAGE_VIEW_TYPE_1D_ARRAY, 1, VK_SAMPLE_COUNT_1_BIT, 0},
    {VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, 1, VK_SAMPLE_COUNT_1_BIT, 0},
    {VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 1, VK_SAMPLE_COUNT_1_BIT, 0},
    {VK_IMAGE_TYPE_3D, VK_IMAGE_VIEW_TYPE_3D, 1, VK_SAMPLE_COUNT_1_BIT, 0},
    {VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE, 6, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT},
    {VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, 6, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT},
    {VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, 1, VK_SAMPLE_COUNT_4_BIT, 0},
    {VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 1, VK_SAMPLE_COUNT_4_BIT, 0}};

// A 1x1 stand-in image of view type dinfo[i] in `fmt`, moved to GENERAL and cleared to `clear` by the upload batch (which
// reaches the queue before the submission that uses it). *sview is the view a storage descriptor takes (a cube becomes a
// 2D array). Left uncleared its content was undefined, and a material that read its roughness map through one (a slot
// with no texture yet) could see roughness near 0: on Kakariko's distant cliffs at night the specular term reached
// 3392 in single pixels, which bloom and the temporal upscaler spread into bright white spots.
static void make_dummy(int i, VkFormat fmt, const VkClearColorValue *clear, VkImage *image, VmaAllocation *alloc,
                       VkImageView *view, VkImageView *sview) {
    VkCtx *c = vk_ctx();
    int ms = dinfo[i].s != VK_SAMPLE_COUNT_1_BIT;
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = dinfo[i].f, .imageType = dinfo[i].t,
                            .format = fmt, .extent = {1, 1, 1}, .mipLevels = 1, .arrayLayers = dinfo[i].layers,
                            .samples = dinfo[i].s, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                     (ms ? 0 : VK_IMAGE_USAGE_STORAGE_BIT),
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ia = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (resource_core_vma_create_image(&(RcVmaRequest){.producer = RC_BUDGET_TEXTURE, .required = 1}, c->vma, &ii, &ia, image, alloc, NULL, NULL) != VK_SUCCESS) rt_fatal("vk: stand-in image %d failed", i);
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = *image,
                                .viewType = dinfo[i].vt, .format = fmt,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, dinfo[i].layers}};
    if (vkCreateImageView(c->device, &vi, NULL, view) != VK_SUCCESS) rt_fatal("vk: stand-in view failed");
    *sview = *view;
    if (!ms && (dinfo[i].vt == VK_IMAGE_VIEW_TYPE_CUBE || dinfo[i].vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)) {
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        if (vkCreateImageView(c->device, &vi, NULL, sview) != VK_SUCCESS) rt_fatal("vk: stand-in view failed");
    }
    VkImageMemoryBarrier2 bar = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                 .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                 .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                 .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                 .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                 .image = *image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, dinfo[i].layers}};
    VkCommandBuffer cb = vk_upload_begin();
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &bar};
    bar.dstStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT, bar.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier2(cb, &di);
    vkCmdClearColorImage(cb, *image, VK_IMAGE_LAYOUT_GENERAL, clear, 1, &bar.subresourceRange);
    bar.srcStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT, bar.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    bar.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    bar.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    bar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    vkCmdPipelineBarrier2(cb, &di);
    vk_upload_end();
}

// Sampled stand-ins read as mid grey, opaque: a missing roughness or metalness map gives a middling value, a missing
// two-channel normal map a flat normal, a missing colour map grey. Storage stand-ins (any format, written by shaders that
// have no image) start at zero.
static const VkClearColorValue DUMMY_SAMPLED = {.float32 = {0.5f, 0.5f, 0.5f, 1.0f}};
static const VkClearColorValue DUMMY_STORAGE = {.uint32 = {0, 0, 0, 0}};

// Storage image stand-ins in the format a shader declares (GfxShaderRes.format: the translator's TextureFormat order); Vulkan wants
// the view format to match the declaration. Created on first use.
static const VkFormat tex_format[40] = {
    VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SNORM, VK_FORMAT_R8_UINT, VK_FORMAT_R8_SINT,
    VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SNORM, VK_FORMAT_R16_UINT, VK_FORMAT_R16_SINT,
    VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_UINT, VK_FORMAT_R32_SINT, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SNORM,
    VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8_SINT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SNORM,
    VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16_SINT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32_SINT,
    VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_SINT,
    VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16B16A16_UINT,
    VK_FORMAT_R16G16B16A16_SINT, VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SINT,
    VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2B10G10R10_UINT_PACK32, VK_FORMAT_B10G11R11_UFLOAT_PACK32};
static struct { int used, di; VkFormat fmt; VkImage image; VmaAllocation alloc; VkImageView view, sview; } SD[48];

static VkImageView storage_dummy(int di, int code) {
    VkFormat fmt = code > 0 && code < 40 ? tex_format[code] : VK_FORMAT_R8G8B8A8_UNORM;
    if (fmt == VK_FORMAT_R8G8B8A8_UNORM || dinfo[di].s != VK_SAMPLE_COUNT_1_BIT) return Z.img[di].sview;
    for (int i = 0; i < 48; i++) {
        if (!SD[i].used) {
            SD[i].used = 1, SD[i].di = di, SD[i].fmt = fmt;
            make_dummy(di, fmt, &DUMMY_STORAGE, &SD[i].image, &SD[i].alloc, &SD[i].view, &SD[i].sview);
            vk_concrete_budget_native(BUDGET_STORAGE_STANDIN, SD[i].alloc);
            return SD[i].sview;
        }
        if (SD[i].di == di && SD[i].fmt == fmt) return SD[i].sview;
    }
    return Z.img[di].sview;
}

static void dummies_init(void) {
    if (Z.ready) return;
    VkCtx *c = vk_ctx();
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = ZERO_BYTES,
                             .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                  .requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};   // the memset below is not flushed
    VmaAllocationInfo info;
    if (resource_core_vma_create_buffer(&(RcVmaRequest){.producer = RC_BUDGET_BUFFER, .required = 1}, c->vma, &bi, &ai, &Z.zbuf, &Z.zalloc, &info, NULL) != VK_SUCCESS) rt_fatal("vk: zero buffer failed");
    memset(info.pMappedData, 0, ZERO_BYTES);
    vk_concrete_budget_native(BUDGET_ZERO_BUFFER, Z.zalloc);
    VkBufferViewCreateInfo bv = {.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = Z.zbuf,
                                 .format = VK_FORMAT_R32G32B32A32_SFLOAT, .range = ZERO_BYTES};
    if (vkCreateBufferView(c->device, &bv, NULL, &Z.zview) != VK_SUCCESS) rt_fatal("vk: zero buffer view failed");
    VkBufferCreateInfo sbi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = ZERO_BYTES,
                              .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo sai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (resource_core_vma_create_buffer(&(RcVmaRequest){.producer = RC_BUDGET_BUFFER, .required = 1}, c->vma, &sbi, &sai, &Z.sink, &Z.sink_alloc, NULL, NULL) != VK_SUCCESS) rt_fatal("vk: sink buffer failed");
    vk_concrete_budget_native(BUDGET_SINK_BUFFER, Z.sink_alloc);
    samp_par sp;
    memset(&sp, 0, sizeof sp);
    sp.lod_max = 1000.0f;
    Z.samp = vk_sampler_for(&sp);
    sp.cmp_mode = 1, sp.cmp_func = NVN_DEPTH_FUNC_ALWAYS;
    Z.samp_shadow = vk_sampler_for(&sp);

    for (int i = 0; i < DV_COUNT; i++) {
        make_dummy(i, VK_FORMAT_R8G8B8A8_UNORM, &DUMMY_SAMPLED, &Z.img[i].image, &Z.img[i].alloc, &Z.img[i].view, &Z.img[i].sview);
        vk_concrete_budget_native(BUDGET_SAMPLED_STANDIN, Z.img[i].alloc);
    }
    Z.ready = 1;
}

static void twins_release(VkCtx *c);

// Releases the stand-ins and the depth twins. The device must be idle; the game path leaves them to process exit like
// the pipelines.
static void mesh_ring_release(VkCtx *c);
static void pool_marks_release(VkCtx *c);
static void pool_requirement_reset(void);
void vk_exec_texture_publications_clear(void);

static void player_mesh_shutdown(void);

static void sampler_publication_shutdown(void);

static struct { uint32_t w, h; VkFormat f; VkImage img; VmaAllocation a; } fallback_images[8];
static unsigned fallback_count;

void vk_tonemap_owned_allocations_shutdown(void);

void vk_exec_owned_allocations_shutdown(void) {
    VkCtx *c = vk_ctx();
    if (!c) return;
#if NX2NAVI_TONEMAP_STANDIN
    vk_tonemap_owned_allocations_shutdown();
#endif
    for (unsigned i = 0; i < fallback_count; ++i)
        vk_concrete_budget_image_destroy(BUDGET_FALLBACK_SCRATCH, c->vma, fallback_images[i].img, fallback_images[i].a);
    fallback_count = 0;
    // A recorded transfer can use replay scratch without creating any draw stand-ins.
    scratch_reclaim(NULL, NULL);
    if (!Z.ready) return;
    for (int i = 0; i < DV_COUNT; i++) {
        if (Z.img[i].sview != Z.img[i].view) vkDestroyImageView(c->device, Z.img[i].sview, NULL);
        vkDestroyImageView(c->device, Z.img[i].view, NULL);
        vk_concrete_budget_image_destroy(BUDGET_SAMPLED_STANDIN, c->vma, Z.img[i].image, Z.img[i].alloc);
    }
    for (int i = 0; i < 48 && SD[i].used; i++) {
        if (SD[i].sview != SD[i].view) vkDestroyImageView(c->device, SD[i].sview, NULL);
        vkDestroyImageView(c->device, SD[i].view, NULL);
        vk_concrete_budget_image_destroy(BUDGET_STORAGE_STANDIN, c->vma, SD[i].image, SD[i].alloc);
    }
    memset(SD, 0, sizeof SD);
    vkDestroyBufferView(c->device, Z.zview, NULL);
    vk_concrete_budget_buffer_destroy(BUDGET_ZERO_BUFFER, c->vma, Z.zbuf, Z.zalloc);
    if (Z.sink) vk_concrete_budget_buffer_destroy(BUDGET_SINK_BUFFER, c->vma, Z.sink, Z.sink_alloc);
    memset(&Z, 0, sizeof Z);
}

static void named_table_retry_release(DrawCtx *draw);
static void table_prefix_dispose(DrawCtx *draw);

void vk_exec_draw_shutdown(void) {
    vk_exec_texture_publications_clear();
    player_mesh_shutdown();
    // Shutdown already requires that no context is recording. The worker shells persist, but no prepared entry
    // may retain a recipe or a CbRes association after their backing tables are destroyed below.
    plat_mutex_lock(&prepared_context_lock);
    prepared_dispose(&dc_main);
    dc_main.mixed_layout_writes = NULL;
    effect_memo_release(&dc_main);
    named_table_retry_release(&dc_main);
    table_prefix_dispose(&dc_main);
    free(dc_main.cpu_samples); dc_main.cpu_samples = NULL; dc_main.cpu_sample_capacity = 0;
    free(dc_main.effect_read_workspace);dc_main.effect_read_workspace=NULL;dc_main.effect_read_workspace_bytes=0;
    free(dc_main.effect_workspace); dc_main.effect_workspace = NULL; dc_main.effect_workspace_bytes = 0;
    for (DrawCtx *ctx = prepared_contexts; ctx; ctx = ctx->prep_next_context) {
        prepared_dispose(ctx);
        ctx->mixed_layout_writes = NULL;
        effect_memo_release(ctx);
        named_table_retry_release(ctx);
        table_prefix_dispose(ctx);
        free(ctx->cpu_samples); ctx->cpu_samples = NULL; ctx->cpu_sample_capacity = 0;
        free(ctx->effect_read_workspace);ctx->effect_read_workspace=NULL;ctx->effect_read_workspace_bytes=0;
        free(ctx->effect_workspace); ctx->effect_workspace = NULL; ctx->effect_workspace_bytes = 0;
    }
    plat_mutex_unlock(&prepared_context_lock);
    vk_meshfb_shutdown();
    if (vk_ctx()) mesh_ring_release(vk_ctx()), pool_marks_release(vk_ctx());   // made without the stand-ins below too
    if (!Z.ready) return;
    VkCtx *c = vk_ctx();
    twins_release(c);
    nvn_hm_clear(&rs_lists, free);
    nvn_hm_clear(&binding_recipes, NULL);
    for (size_t i = 0; i < BIND_FAMILY_BUCKETS; i++) {
        BindingFamily *f = binding_families[i];
        while (f) {
            BindingFamily *next = f->next;
            free(f->recipe);
            free(f);
            f = next;
        }
        binding_families[i] = NULL;
    }
    pool_requirement_reset();
    dc_main.rs_last = NULL, dc_main.rs_last_l = NULL;   // the replay's context: no other records now
    for (int i = 0; i < nspare_pool; i++) vkDestroyDescriptorPool(c->device, spare_pool[i], NULL);
    nspare_pool = 0;
    while (spare_packets) {
        PacketBlock *next = spare_packets->next;
        free(spare_packets), spare_packets = next;
    }
    nspare_packets = 0;
    vk_usnap_shutdown();
    vk_exec_owned_allocations_shutdown();
}

// ---- resource types

static VkImageViewType res_view_type(uint16_t t) {
    int arr = t & 0x100;
    switch (t & 0xff) {
    case 1: return arr ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
    case 4: return VK_IMAGE_VIEW_TYPE_3D;
    case 5: return arr ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
    default: return arr ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    }
}

static int dummy_index(VkImageViewType vt, int ms) {
    switch (vt) {
    case VK_IMAGE_VIEW_TYPE_1D: return DV_1D;
    case VK_IMAGE_VIEW_TYPE_1D_ARRAY: return DV_1D_ARRAY;
    case VK_IMAGE_VIEW_TYPE_3D: return DV_3D;
    case VK_IMAGE_VIEW_TYPE_CUBE: return DV_CUBE;
    case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY: return DV_CUBE_ARRAY;
    case VK_IMAGE_VIEW_TYPE_2D_ARRAY: return ms ? DV_2D_MS_ARRAY : DV_2D_ARRAY;
    default: return ms ? DV_2D_MS : DV_2D;
    }
}

// GFX_TEX_* of a bound texture slot (the translator's tex_type / img_type answers).
static int gfx_type_of(const VkTexImage *img, const view_t *v, int hv) {
    if (hv && v->set_target) return vk_pipeline_tex_type(v->target);
    int ms = img->samples > 1;
    switch (img->view_type) {
    case VK_IMAGE_VIEW_TYPE_1D: return GFX_TEX_1D;
    case VK_IMAGE_VIEW_TYPE_1D_ARRAY: return GFX_TEX_1D_ARRAY;
    case VK_IMAGE_VIEW_TYPE_2D_ARRAY: return ms ? GFX_TEX_2D_MS_ARRAY : GFX_TEX_2D_ARRAY;
    case VK_IMAGE_VIEW_TYPE_3D: return GFX_TEX_3D;
    case VK_IMAGE_VIEW_TYPE_CUBE: return GFX_TEX_CUBE;
    case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY: return GFX_TEX_CUBE_ARRAY;
    default: return ms ? GFX_TEX_2D_MS : GFX_TEX_2D;
    }
}

static VkComponentSwizzle swz_of(uint8_t s) {
    switch (s) {
    case NVN_TEXTURE_SWIZZLE_ZERO: return VK_COMPONENT_SWIZZLE_ZERO;
    case NVN_TEXTURE_SWIZZLE_ONE: return VK_COMPONENT_SWIZZLE_ONE;
    case NVN_TEXTURE_SWIZZLE_R: return VK_COMPONENT_SWIZZLE_R;
    case NVN_TEXTURE_SWIZZLE_G: return VK_COMPONENT_SWIZZLE_G;
    case NVN_TEXTURE_SWIZZLE_B: return VK_COMPONENT_SWIZZLE_B;
    default: return VK_COMPONENT_SWIZZLE_A;
    }
}

// A view in STENCIL mode samples the stencil plane (TextureViewSetDepthStencilMode); otherwise depth wins. The
// translator declares every sampled image float and the shader takes the raw bits, as for integer formats.
VkImageAspectFlags vk_exec_view_aspect(const VkTexImage *img, const view_t *v, int hv) {
    if (hv && v->set_dsmode && v->dsmode == NVN_TEXTURE_DEPTH_STENCIL_MODE_STENCIL && (img->aspect & VK_IMAGE_ASPECT_STENCIL_BIT))
        return VK_IMAGE_ASPECT_STENCIL_BIT;
    return img->aspect & VK_IMAGE_ASPECT_DEPTH_BIT     ? VK_IMAGE_ASPECT_DEPTH_BIT
           : img->aspect & VK_IMAGE_ASPECT_STENCIL_BIT ? VK_IMAGE_ASPECT_STENCIL_BIT
                                                       : VK_IMAGE_ASPECT_COLOR_BIT;
}

// Image views of registered textures, kept for their image's lifetime: made per command buffer they were created again
// every frame (vkCreateImageView took about 8% of the fight replay on the 7900X). Used under the texture lock, as
// vk_exec_image_gone is (destroy_tex), which hands the views of a destroyed image to the deferred release with it.
typedef struct ViewNode { struct ViewNode *next, *prev; ViewKey k; VkImageView view; } ViewNode;
static nvn_hmap view_of;                 // ViewKey -> ViewNode
static nvn_hmap views_by_image;          // VkImage -> its first ViewNode

static ViewNode *view_cache_lookup(const ViewKey *key, const ViewNode *near) {
    if (near && near->k.image == key->image) {
        // A named cell frequently asks for two adjacent cached views of this image under one lock.
        if (near->prev && !memcmp(&near->prev->k, key, sizeof *key)) return near->prev;
        if (near->next && !memcmp(&near->next->k, key, sizeof *key)) return near->next;
    }
    return nvn_hm_get(&view_of, key);
}

static ViewNode *view_cache_insert(ViewKey key, VkImageView view) {
    ViewNode *node = malloc(sizeof *node);
    if (!node) rt_fatal("vk: out of memory");
    ViewNode *head = nvn_hm_get(&views_by_image, &key.image);
    *node = (ViewNode){.next = head, .k = key, .view = view};
    if (head) head->prev = node;
    nvn_hm_put(&views_by_image, &key.image, node);
    nvn_hm_put(&view_of, &key, node);
    return node;
}

// Integer formats a texture view may give an image (nvnTextureViewSetFormat): the Vulkan format and the translator's
// TextureFormat code (gfx_shader.c fmt_names) the translator declares a storage image with. A shader that packs texels
// itself writes raw words through such a view (Ocarina's last post-process pass stores R11G11B10 bits through an R32UI
// view of an R11G11B10F target); through a view of the texture's own format the store converted them (a black picture
// with red blobs). 0: not an integer format.
static int int_view_format(uint32_t nvn, VkFormat *vk) {
    static const struct { uint16_t nvn; uint8_t code; VkFormat vk; } T[] = {
        {NVN_FORMAT_R8UI, 3, VK_FORMAT_R8_UINT}, {NVN_FORMAT_R8I, 4, VK_FORMAT_R8_SINT},
        {NVN_FORMAT_R16UI, 8, VK_FORMAT_R16_UINT}, {NVN_FORMAT_R16I, 9, VK_FORMAT_R16_SINT},
        {NVN_FORMAT_R32UI, 11, VK_FORMAT_R32_UINT}, {NVN_FORMAT_R32I, 12, VK_FORMAT_R32_SINT},
        {NVN_FORMAT_RG8UI, 15, VK_FORMAT_R8G8_UINT}, {NVN_FORMAT_RG8I, 16, VK_FORMAT_R8G8_SINT},
        {NVN_FORMAT_RG16UI, 20, VK_FORMAT_R16G16_UINT}, {NVN_FORMAT_RG16I, 21, VK_FORMAT_R16G16_SINT},
        {NVN_FORMAT_RG32UI, 23, VK_FORMAT_R32G32_UINT}, {NVN_FORMAT_RG32I, 24, VK_FORMAT_R32G32_SINT},
        {NVN_FORMAT_RGBA8UI, 27, VK_FORMAT_R8G8B8A8_UINT}, {NVN_FORMAT_RGBA8I, 28, VK_FORMAT_R8G8B8A8_SINT},
        {NVN_FORMAT_RGBA16UI, 32, VK_FORMAT_R16G16B16A16_UINT}, {NVN_FORMAT_RGBA16I, 33, VK_FORMAT_R16G16B16A16_SINT},
        {NVN_FORMAT_RGBA32UI, 35, VK_FORMAT_R32G32B32A32_UINT}, {NVN_FORMAT_RGBA32I, 36, VK_FORMAT_R32G32B32A32_SINT},
        {NVN_FORMAT_RGB10A2UI, 38, VK_FORMAT_A2B10G10R10_UINT_PACK32}};
    for (size_t i = 0; i < sizeof T / sizeof *T; i++)
        if (T[i].nvn == nvn) {
            if (vk) *vk = T[i].vk;
            return T[i].code;
        }
    return 0;
}

// Bytes per texel of the formats a storage view may reinterpret (int_view_format's and the 32/64/128-bit float and
// unorm ones they alias); 0 unknown.
static int texel_bytes(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8_UNORM: return 1;
    case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8_UNORM: return 2;
    case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
        return 4;
    case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM: return 8;
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    default: return 0;
    }
}

// Images written this frame through an integer storage view (storage_view_format), in the order of their writes (seq):
// Ocarina's last post-process pass stores shared-exponent RGB9E5 texels that way into its R11G11B10F scene target, raw
// words the upscaler that reads them (tensor-core, untranslatable) decodes itself, and the fallback blit must too
// (raw_9e5). Now and then (1 of 529 frames sampled in a field) the same pass writes them into the RGB9E5 image at that
// address instead, as native texels (raw_native_9e5); the R11G11B10F image there then holds an older picture.
static struct { VkImage img; uint64_t frame, seq; } RAW[8];
static uint64_t raw_seq;

static void raw_note(VkImage img) {
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    int k = 0;
    raw_seq++;
    for (int i = 0; i < 8; i++) {
        if (RAW[i].img == img) { RAW[i].frame = f, RAW[i].seq = raw_seq; return; }
        if (RAW[i].frame < RAW[k].frame) k = i;
    }
    RAW[k].img = img, RAW[k].frame = f, RAW[k].seq = raw_seq;
}

// The order of img's last write through an integer view, 0 when it had none this frame or the one before.
static uint64_t raw_written(VkImage img) {
    uint64_t now = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    for (int i = 0; i < 8; i++)
        if (RAW[i].img == img && now - RAW[i].frame <= 1) return RAW[i].seq;
    return 0;
}

static int raw_9e5(VkImage img, VkFormat f) { return f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 && raw_written(img); }
static int raw_native_9e5(VkImage img, VkFormat f) { return f == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 && raw_written(img); }

// The image that holds this frame's post-process picture at t's place in memory, NULL when none was written: the
// R11G11B10F image written as raw RGB9E5 words, or t itself when t is the RGB9E5 image and was written as native texels,
// whichever was written last. The picture resolves as an RGB9E5 texture there, and that image is otherwise one nothing
// renders into, stale or never initialised. Looked up live (texture lock held), as an image noted in RAW may be gone.
static const VkTexImage *raw_9e5_twin(const VkTexImage *t) {
    const VkTexImage *o = vk_texture_at_locked(t, VK_FORMAT_B10G11R11_UFLOAT_PACK32);
    uint64_t ro = o && raw_9e5(o->image, o->format) ? raw_written(o->image) : 0;
    uint64_t rt = raw_native_9e5(t->image, t->format) ? raw_written(t->image) : 0;
    return rt > ro ? t : ro ? o : NULL;
}

// vk_dump.c: 1 when img was written as raw RGB9E5 words this frame (dump it decoded as such).
int vk_exec_raw_9e5(VkImage img, VkFormat f) { return raw_9e5(img, f); }

// The format a storage view of img takes: the view's integer format when it sets one of the image's texel size (the
// image is MUTABLE_FORMAT, vk_texture.c), else the image's own.
static VkFormat storage_view_format(const VkTexImage *img, const view_t *v, int hv) {
    VkFormat f;
    if (hv && v->set_format && int_view_format(v->format, &f) && texel_bytes(f) && texel_bytes(f) == texel_bytes(img->format)) {
        if (img->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || img->format == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32)
            raw_note(img->image);
        return f;
    }
    return img->format;
}

// An image view of a registered texture for a shader resource of type `rtype` (GfxShaderRes.type); VK_NULL_HANDLE when
// the image cannot serve it (the caller binds a stand-in). Texture lock held.
typedef struct VolumeSampleObserved VolumeSampleObserved;
#include "volume_observer.inc"

static _Thread_local int flat3d_pool_consuming;
static VkImageView get_view_actual_with_hint(VkExec *ex, const VkTexImage *img, const view_t *v, int hv, uint16_t rtype,
                                             int storage, VkImage *actual, int required, ViewNode **hint) {
    if (actual) *actual = VK_NULL_HANDLE;
    const VkTexImage *volume_source = img;
    VkImageViewType vt = res_view_type(rtype);
    int ms = (rtype & 0x200) != 0;
    if ((img->samples > 1) != ms || (storage && ms)) return VK_NULL_HANDLE;
    if (storage && !(img->usage & VK_IMAGE_USAGE_STORAGE_BIT)) return VK_NULL_HANDLE;
    int cube = vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    int ok = 0;
    switch (vt) {
    case VK_IMAGE_VIEW_TYPE_1D:
    case VK_IMAGE_VIEW_TYPE_1D_ARRAY: ok = img->type == VK_IMAGE_TYPE_1D; break;
    case VK_IMAGE_VIEW_TYPE_3D:
        ok = img->type == VK_IMAGE_TYPE_3D;
        if (!ok && !storage && !ms && img->type == VK_IMAGE_TYPE_2D) {   // a flat texture under a 3D sample: its 3D copy
            const VkTexImage *f = vk_texture_flat3d_locked(img, hv && v->set_layers ? v->min_layer : 0, VK_NULL_HANDLE, required);
            if (f) img = f, ok = 1;
        }
        break;
    case VK_IMAGE_VIEW_TYPE_CUBE:
    case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
        ok = img->type == VK_IMAGE_TYPE_2D && (img->view_type == VK_IMAGE_VIEW_TYPE_CUBE || img->view_type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY);
        break;
    default: ok = img->type == VK_IMAGE_TYPE_2D; break;
    }
    if (!ok) return VK_NULL_HANDLE;
    uint32_t l0 = hv && v->set_levels ? v->base_level : 0;
    uint32_t nl;
    if (img->skip) {
        // Texture detail (vk_texture.c): the image was made without the game's top img->skip levels, so the view's
        // levels [l0, end) of the game are the image's [l0 - skip, end - skip). A view that names only levels the image
        // lacks shows the first one it has: the nearest content, where a stand-in would show none.
        uint32_t sk = img->skip, all = img->levels + sk;
        if (l0 >= all) return VK_NULL_HANDLE;
        uint32_t end = hv && v->set_levels && v->nlevels ? l0 + v->nlevels : all;
        if (end > all) end = all;
        l0 = l0 > sk ? l0 - sk : 0;
        end = end > sk ? end - sk : 1;
        nl = end > l0 ? end - l0 : 1;
    } else {
        if (l0 >= img->levels) return VK_NULL_HANDLE;
        nl = hv && v->set_levels && v->nlevels ? v->nlevels : img->levels - l0;
        if (l0 + nl > img->levels) nl = img->levels - l0;
    }
    if (storage) nl = 1;
    uint32_t y0 = 0, ny = 1;
    if (vt != VK_IMAGE_VIEW_TYPE_3D) {
        y0 = hv && v->set_layers ? v->min_layer : 0;
        if (y0 >= img->layers) return VK_NULL_HANDLE;
        uint32_t rest = hv && v->set_layers && v->nlayers ? v->nlayers : img->layers - y0;
        if (y0 + rest > img->layers) rest = img->layers - y0;
        if (vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_2D) ny = 1;
        else if (vt == VK_IMAGE_VIEW_TYPE_CUBE) ny = 6;
        else if (vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) ny = rest / 6 * 6;
        else ny = rest;
        if (!ny || y0 + ny > img->layers) return VK_NULL_HANDLE;
    }
    if (storage && cube) vt = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    uint32_t aspect = vk_exec_view_aspect(img, v, hv);
    uint8_t sw[4] = {NVN_TEXTURE_SWIZZLE_R, NVN_TEXTURE_SWIZZLE_G, NVN_TEXTURE_SWIZZLE_B, NVN_TEXTURE_SWIZZLE_A};
    if (!storage) {   // view selectors replace the texture's, then the format remap
        memcpy(sw, hv && v->set_swizzle ? v->swz : img->swz, 4);
        if (img->alpha_one || img->chan[0])
            for (int i = 0; i < 4; i++) {
                if (img->alpha_one && sw[i] == NVN_TEXTURE_SWIZZLE_A) sw[i] = NVN_TEXTURE_SWIZZLE_ONE;
                else if (img->chan[0] && sw[i] >= NVN_TEXTURE_SWIZZLE_R && sw[i] <= NVN_TEXTURE_SWIZZLE_A)
                    sw[i] = img->chan[sw[i] - NVN_TEXTURE_SWIZZLE_R];
            }
    }
    uint32_t swz = (uint32_t)sw[0] | (uint32_t)sw[1] << 8 | (uint32_t)sw[2] << 16 | (uint32_t)sw[3] << 24;
    VkFormat vf = storage ? storage_view_format(img, v, hv) : img->format;
    if (actual) *actual = img->image;
    ViewKey k = {img->image, vf, vt, aspect, l0, nl, y0, ny, swz};
    if (!view_of.klen) nvn_hm_init(&view_of, sizeof(ViewKey)), nvn_hm_init(&views_by_image, sizeof(VkImage));
    ViewNode *node = img->gone ? NULL : view_cache_lookup(&k, hint ? *hint : NULL);
    if (node) {
        const VkImageView found = node->view;
        if (hint) *hint = node;
        if (!storage && vt == VK_IMAGE_VIEW_TYPE_3D && (required || volume_observer_on())) {
            VkTextureVolumeOrigin origin = vk_texture_volume_bind_locked(volume_source, img,
                hv && v->set_layers ? v->min_layer : 0, required && !flat3d_pool_consuming);
            volume_observer_note(ex, volume_source, img, found, vf, &origin);
        }
        return found;
    }
    VkImageViewCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img->image, .viewType = vt,
                                .format = vf,
                                .components = {swz_of(sw[0]), swz_of(sw[1]), swz_of(sw[2]), swz_of(sw[3])},
                                .subresourceRange = {aspect, l0, nl, y0, ny}};
    VkImageViewUsageCreateInfo use = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
                                      .usage = VK_IMAGE_USAGE_SAMPLED_BIT};
    if (img->block_views) ci.pNext = &use;   // the image's COLOR_ATTACHMENT usage is its block views' (vk_texture.c)
    VkImageView view;
    if (vkCreateImageView(vk_ctx()->device, &ci, NULL, &view) != VK_SUCCESS) return VK_NULL_HANDLE;
    if (!storage && vt == VK_IMAGE_VIEW_TYPE_3D && (required || volume_observer_on())) {
        VkTextureVolumeOrigin origin = vk_texture_volume_bind_locked(volume_source, img,
            hv && v->set_layers ? v->min_layer : 0, required && !flat3d_pool_consuming);
        volume_observer_note(ex, volume_source, img, view, vf, &origin);
    }
    // Captured instances may outlive their logical owner and its cache purge. Their scene holds keep the image
    // alive, but newly created views must follow that scene instead of reintroducing a retired cache key.
    if (img->gone) { vk_defer_view(view); return view; }
    node = view_cache_insert(k, view);
    if (hint) *hint = node;
    return view;
}

static VkImageView get_view_actual(VkExec *ex, const VkTexImage *img, const view_t *v, int hv, uint16_t rtype,
                                   int storage, VkImage *actual, int required) {
    return get_view_actual_with_hint(ex, img, v, hv, rtype, storage, actual, required, NULL);
}

// Callers without substitution-sensitive ownership use the ordinary image-view result.
static VkImageView get_view(VkExec *ex, const VkTexImage *img, const view_t *v, int hv, uint16_t rtype, int storage) {
    return get_view_actual(ex, img, v, hv, rtype, storage, NULL, 0);
}

// An attachment view of a registered texture, kept with its sampled views for the image's lifetime: made per command
// buffer, every render target's views were created again each frame (vkCreateImageView under vk_exec_pass_begin, 2%
// of the fight replay on the 7900X). Attachment keys carry a swizzle word no sampled key has (those hold four NVN
// selectors, each below 8). The texture lock guards the tables, as for get_view; vk_exec_pass_begin may already hold it.
VkImageView vk_exec_target_view(const VkTexImage *img, VkFormat format, VkImageViewType type, uint32_t aspect,
                                uint32_t level, uint32_t base, uint32_t layers, int blocks) {
    vk_texture_lock();   // destroy_tex sets gone and purges the image's views with it held
    ViewKey k = {img->image, format, type, aspect, level, 1, base, layers, blocks ? 0xfffffffeu : 0xffffffffu};
    if (!view_of.klen) nvn_hm_init(&view_of, sizeof(ViewKey)), nvn_hm_init(&views_by_image, sizeof(VkImage));
    // A texture destroyed while a command buffer or DLSS still held it (img->gone): its image lives on until the GPU is
    // past the submission being recorded (vk_defer_image), so a view for this use is made, and goes the same way. Cached,
    // it outlived the image: Vulkan hands the handle to a later image, which then got the view of the dead image's memory
    // and the GPU faulted reading it at the start of a pass ("read invalid", a 128x128 scene capture, #177).
    ViewNode *found = img->gone ? NULL : view_cache_lookup(&k, NULL);
    VkImageView view = found ? found->view : VK_NULL_HANDLE;
    if (!view) {
        VkImageViewCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img->image,
                                    .viewType = type, .format = format, .subresourceRange = {aspect, level, 1, base, layers}};
        VkImageViewUsageCreateInfo use = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
                                          .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
        if (blocks) ci.pNext = &use;   // not the BC image's sampling and transfer usages
        if (vkCreateImageView(vk_ctx()->device, &ci, NULL, &view) != VK_SUCCESS)
            rt_fatal("vk: render target view (format %d) could not be created", (int)format);
        if (img->gone) {
            vk_defer_view(view);
            vk_texture_unlock();
            return view;
        }
        view_cache_insert(k, view);
    }
    vk_texture_unlock();
    return view;
}

int vk_exec_image_gone(VkImage image) {
    vk_exec_bc_gone(image);
    vk_hdr_image_gone(image);
    if (!views_by_image.klen) return 0;
    int purged = 0;
    for (ViewNode *n = nvn_hm_del(&views_by_image, &image), *next; n; n = next, purged++) {
        next = n->next;
        nvn_hm_del(&view_of, &n->k);
        vk_defer_image_owned_view(image, n->view);
        free(n);
    }
    return purged;
}

// ---- program to shaders

// (program, stage, answers) -> shader, 4-way set-associative, most recently used first. A miss costs a SHA-256 of the
// whole shader code (gfx_shader.c req_init), slow on CPUs without SHA instructions: a field frame looks up ~3000 and
// the 2048-slot direct-mapped table this replaced missed 3% of them on conflicts.
#define SHADER_SETS 2048
#define SHADER_WAYS 4
typedef struct { uint64_t serial; int stage; int used; GfxShaderAnswers a; const GfxShader *s; } ShaderEnt;
static ShaderEnt shader_tab[SHADER_SETS][SHADER_WAYS];

// Stage and code length of a control section. NVN1 (0x880 bytes): stage at +0x714, length at +0x704, c1 offset at
// +0x700, workgroup size at +0x748. NVN2 (Switch 2, 0xe0 bytes, magic 0x98761234 at +0): stage in bits 16+ of +0x54,
// length at +0x38, workgroup size at +0x58, no c1 part (gfx_shader.c, "NVN2").
static int ctl_nvn2(const uint8_t *c) {
    uint32_t magic;
    memcpy(&magic, c, 4);
    return magic == 0x98761234u;
}
static void ctl_stage_len(const uint8_t *c, uint32_t *st, uint32_t *len) {
    if (ctl_nvn2(c)) {
        uint32_t c1s, c1e;
        memcpy(st, c + 0x54, 4), *st >>= 16;
        memcpy(len, c + 0x38, 4);
        // NVN2: the c1 constants (BRX jump tables) follow the code from +0x40 to +0x44, in the same storage; the
        // length covers them so gfx_shader.c req_init sends them (with the code length alone it never could)
        memcpy(&c1s, c + 0x40, 4), memcpy(&c1e, c + 0x44, 4);
        if (c1s >= *len && c1e > c1s && c1e - *len < (1u << 20)) *len = c1e;
    } else {
        memcpy(st, c + 0x714, 4);
        memcpy(len, c + 0x704, 4);
    }
}
static uint32_t ctl_c1(const uint8_t *c, uint32_t len) {   // offset of the c1 constants (len: none)
    uint32_t c1 = len;
    if (!ctl_nvn2(c)) memcpy(&c1, c + 0x700, 4);
    else memcpy(&c1, c + 0x40, 4);   // NVN2: after the code and its padding, up to +0x44
    return c1;
}
static const uint8_t *ctl_local(const uint8_t *c) { return c + (ctl_nvn2(c) ? 0x58 : 0x748); }

static int find_stage_scan(const prog_t *p, int nvn_stage, const uint8_t **ctl, const uint8_t **code, uint32_t *len) {
    for (uint32_t i = 0; i < p->nstage && i < 6; i++) {
        const uint8_t *c = p->sd[i].control;
        if (!c || !p->sd[i].data) continue;
        uint32_t st;
        ctl_stage_len(c, &st, len);
        if ((int)st != nvn_stage) continue;
        *ctl = c, *code = (const uint8_t *)(uintptr_t)p->sd[i].data;
        return 1;
    }
    return 0;
}

// Which shader of a program serves each NVN stage, and its code length, per program serial (new at every
// nvnProgramSetShaders): the scan reads two words of every stage's control block, cold guest cache lines, and runs
// several times a draw. Direct-mapped (DrawCtx.stagem); a collision only scans again.
static int find_stage(DrawCtx *cx, const prog_t *p, int nvn_stage, const uint8_t **ctl, const uint8_t **code, uint32_t *len) {
    if (!p->serial || (unsigned)nvn_stage >= 6) return find_stage_scan(p, nvn_stage, ctl, code, len);
    StageMemo *m = &cx->stagem[p->serial * 0x9E3779B97F4A7C15ull >> 55];
    if (m->serial != p->serial) {
        m->serial = p->serial;
        memset(m->idx, -1, sizeof m->idx);
        for (uint32_t i = 0; i < p->nstage && i < 6; i++) {
            const uint8_t *c = p->sd[i].control;
            if (!c || !p->sd[i].data) continue;
            uint32_t st, len;
            ctl_stage_len(c, &st, &len);
            if (st < 6 && m->idx[st] < 0) m->idx[st] = (int8_t)i, m->len[st] = len;
        }
    }
    int i = m->idx[nvn_stage];
    if (i < 0) return 0;
    *ctl = p->sd[i].control, *code = (const uint8_t *)(uintptr_t)p->sd[i].data, *len = m->len[nvn_stage];
    return 1;
}

// Texture and image types of a stage's first 32 slots, each kept with the handle and the generation and slot token it
// was looked up under: a slot is looked up again, a hash probe, only when the handle changed or its slot may resolve
// otherwise (slot_still). DrawCtx.AC, per stage.

// vk_texture_slot_token of the slot a texture or image handle names; an empty handle always resolves to nothing.
static uint64_t token_of(uint64_t h) { return h ? vk_texture_slot_token((int)(h & 0xfffff)) : 1; }

// Whether what handle h resolved to under the global generation *egen and its slot token etok (both read before that
// lookup) still holds at global generation gen: nothing at all changed since, or not its slot (the token, read only when
// the global generation moved, about every 16 draws). A token hit moves *egen to gen.
static int slot_still(uint32_t *egen, uint64_t etok, uint64_t h, uint32_t gen) {
    if (*egen == gen) return 1;
    uint64_t t = token_of(h);
    if (!t || t != etok) return 0;
    *egen = gen;
    return 1;
}
static int shader_memo_on(void);

// The slots of (program, stage) whose types its translation reads (gfx_shader_slot_mask), learned from its first
// shader; ~0u while unknown. The types of other slots select the same shader, so answers_for leaves them zero instead
// of looking up all 64 handles. Direct-mapped by serial and stage (DrawCtx.slotm); a collision only relearns.
static uint32_t slotm_idx(uint64_t serial, int st) { return (uint32_t)((serial * 8 + (uint64_t)st) * 0x9E3779B97F4A7C15ull >> 52); }

static uint32_t slot_mask_of(DrawCtx *cx, uint64_t serial, int st) {
    const SlotMask *e = &cx->slotm[slotm_idx(serial, st)];
    return serial && e->serial == serial && e->st == st ? e->m : ~0u;
}

static void slot_mask_learn(DrawCtx *cx, uint64_t serial, int st, const GfxShader *s) {
    if (!serial || slot_mask_of(cx, serial, st) != ~0u) return;
    cx->slotm[slotm_idx(serial, st)] = (SlotMask){serial, st, gfx_shader_slot_mask(s)};
}

// Shader specialization needs descriptor metadata, not current texture contents or a GPU allocation. Resolve both
// answers once under the slot lock; ambiguous metadata remains unavailable instead of selecting a guessed variant.
static int answer_of_handle(uint64_t h,int image,uint8_t *type,uint8_t *format) {
    view_t v={0};VkTexImage metadata={0};int hv=0;
    *type=*format=0;
    int resolved=h?vk_texture_metadata_locked((int)(h&0xfffff),&metadata,&v,&hv):0;
    if(resolved<0){
        // Only ambiguous metadata takes the compatibility resolver. Preserve its ordered retry signal, including
        // mandatory compute dispatches that must not mistake an unavailable answer for an untranslated shader.
        __atomic_add_fetch(&effect_metadata_unavailable,1,__ATOMIC_RELAXED);
        const VkTexImage *actual=vk_texture_by_id_locked((int)(h&0xfffff),&v,&hv);
        if(vk_texture_deferred())return 0;
        if(actual)metadata=*actual,resolved=1;else resolved=0;
    }
    if(!resolved)return 1;
    const VkTexImage *img=&metadata;
    *type=(uint8_t)gfx_type_of(img,&v,hv);
    if(!image)return 1;
    VkFormat f = VK_FORMAT_UNDEFINED;
    static int logged;
    if (hv && v.set_format && int_view_format(v.format, NULL) && logged < 8)
        logged++, rt_log("vk: image view format: handle %#llx view nvn format %#x on vk format %d -> %d",
                         (unsigned long long)h, v.format, img->format, int_view_format(v.format, NULL));
    if (hv && v.set_format && int_view_format(v.format, &f) && texel_bytes(f)==texel_bytes(img->format) && texel_bytes(f))
        *format=(uint8_t)int_view_format(v.format,NULL);
    return 1;
}

// Resolve one answer under a current slot stamp. A preceding lookup can replace a later slot, including while
// acquiring the lock. An incomplete ordered lookup cannot seed this cache or an outer shader-selection cache.
static int answer_slot(VkExec *ex, int st, int slot, int image, int check, int *locked,
                       uint8_t *type, uint8_t *format) {
    AcSlots *c = &ex->dc->AC[st];
    uint64_t h = image ? ex->img[st][slot] : ex->tex[st][slot];
    uint64_t *old = image ? &c->img[slot] : &c->tex[slot];
    uint64_t *tok = image ? &c->itok[slot] : &c->ttok[slot];
    uint32_t *generation = image ? &c->igen[slot] : &c->tgen[slot];
    uint8_t *value = image ? &c->it[slot] : &c->tt[slot];
    uint32_t gen = vk_texture_slots_gen();
    int miss = *old != h || !*tok || !slot_still(generation, *tok, h, gen);
    if ((miss || check) && !*locked) {
        vk_texture_lock(), *locked = 1, BS.ac_miss++;
        gen = vk_texture_slots_gen();
        miss = *old != h || !*tok || !slot_still(generation, *tok, h, gen);
    }
    if (miss || check) {
        uint64_t token = token_of(h);
        uint8_t next,fmt;
        if(!answer_of_handle(h,image,&next,&fmt)) { *tok=0;return 0; }
        if (!miss && (next != *value || (image && fmt != c->ifmt[slot])))
            rt_fatal("vk_exec: kept %s type of stage %d slot %d differs from a lookup", image ? "image" : "texture", st, slot);
        if (miss) {
            *old = h, *tok = token, *generation = gen, *value = next;
            if (image) c->ifmt[slot] = fmt;
        }
    }
    *type = *value;
    if (image) *format = c->ifmt[slot];
    return 1;
}

// The answers of stage st for the slots in mask; the types of other slots stay zero. Zero means a resource lookup
// must be retried in order. Such partial answers must not reach shader lookup, translation or ready-result caches.
static int answers_for(VkExec *ex, int st, const uint8_t *ctl, uint32_t mask, GfxShaderAnswers *a) {
    memset(a, 0, sizeof *a);
    if (st == NVN_STAGE_VS) vk_pipeline_answers(&ex->pipe, a, NULL);
    else if (st == NVN_STAGE_FS) vk_pipeline_answers(&ex->pipe, NULL, a);
    else
        for (int k = 0; k < 3; k++) {
            uint32_t l;
            memcpy(&l, ctl_local(ctl) + 4 * k, 4);
            a->local[k] = (uint16_t)(l ? l : 1);
        }
    int locked = 0, check = shader_memo_on() == 2;
    for (uint32_t m = mask; m; m &= m - 1) {
        int slot = __builtin_ctz(m);
        if (!answer_slot(ex, st, slot, 0, check, &locked, &a->tex_type[slot], NULL) ||
            !answer_slot(ex, st, slot, 1, check, &locked, &a->img_type[slot], &a->img_format[slot])) {
            if (locked) vk_texture_unlock();
            return 0;
        }
    }
    if (locked) vk_texture_unlock();
    return 1;
}

// *present: the program has this stage. Returns NULL when it has not or the translation failed. pending (graphics
// stages, vk_pipeline_async_on): a shader not translated yet is queued and NULL returned with *pending = 1. await_ms:
// a shader queued earlier is waited for instead, that long at most (gfx_shader_await; UINT32_MAX: until it is done),
// and *pending = 1 says the wait ended first.
// DrawCtx.sf_mvprev: shader_for asks for the vertex shader's last-frame variant (per-object motion).

// Probes only (mesh_fb_probe.c): the shader of the program stage whose control section is ctl, in place of a
// translation. The probes build their programs from modules made here, which no translator has an input for.
static struct { const uint8_t *ctl; const GfxShader *s; } probe_sh[16];
static int n_probe_sh;
void vk_exec_probe_shader(const uint8_t *ctl, const GfxShader *s) {
    if (n_probe_sh < 16) probe_sh[n_probe_sh].ctl = ctl, probe_sh[n_probe_sh].s = s, n_probe_sh++;
}
static const GfxShader *shader_for_resolve_answers(VkExec *ex, int st, int *present, int *pending, uint32_t await_ms,
                                                  const GfxShaderAnswers *captured_answers) {
    const uint8_t *ctl, *code;
    uint32_t len;
    *present = 0;
    if (pending) *pending = 0;
    if (!ex->prog || !find_stage(ex->dc, ex->prog, st, &ctl, &code, &len)) return NULL;
    *present = 1;
    for (int i = 0; i < n_probe_sh; i++)
        if (probe_sh[i].ctl == ctl) return probe_sh[i].s;
    GfxShaderAnswers a;
    uint64_t serial = ex->prog->serial;
    if(captured_answers)a=*captured_answers;
    else if (!answers_for(ex, st, ctl, slot_mask_of(ex->dc, serial, st), &a)) return NULL;
    a.mvprev = (uint8_t)(ex->dc->sf_mvprev && st == NVN_STAGE_VS);
    ShaderEnt *set = NULL;
    if (serial) {
        uint64_t h = (serial * 0x9E3779B97F4A7C15ull ^ (uint64_t)st) ^ nvn_hm_hash(&a, sizeof a);   // a is zero-padded
        set = shader_tab[(h ^ h >> 29) & (SHADER_SETS - 1)];
        int lk = vk_exec_shared();   // only while a parallel group records do several threads look up at once
        if (lk) plat_mutex_lock(&shader_lock);
        for (int w = 0; w < SHADER_WAYS && set[w].used; w++) {
            ShaderEnt *e = &set[w];
            if (e->serial != serial || e->stage != st || memcmp(&e->a, &a, sizeof a)) continue;
            if (w) {   // to the front
                ShaderEnt hit = *e;
                memmove(&set[1], &set[0], w * sizeof *set);
                set[0] = hit;
            }
            const GfxShader *found = set[0].s;
            if (lk) plat_mutex_unlock(&shader_lock);
            return found;
        }
        if (lk) plat_mutex_unlock(&shader_lock);
    }
    int gs = st == NVN_STAGE_VS ? GFX_STAGE_VS : st == NVN_STAGE_FS ? GFX_STAGE_FS : st == NVN_STAGE_TASK ? GFX_STAGE_TS
           : st == NVN_STAGE_MESH ? GFX_STAGE_MS : GFX_STAGE_CS;
    int late = 0;
    if (await_ms && !pending) pending = &late;
    const GfxShader *s = await_ms ? gfx_shader_await(gs, ctl, code, len, &a, await_ms, pending)
                       : pending && (vk_pipeline_async_on() || a.mvprev) ? gfx_shader_get_async(gs, ctl, code, len, &a, pending)
                                                           : gfx_shader_get(gs, ctl, code, len, NULL, &a);
    if (pending && *pending) return NULL;
    if (s) slot_mask_learn(ex->dc, serial, st, s);
    if (!s) warn_once(W_SHADER, "a stage %d shader of program %llu failed to translate: draws with it are skipped", st,
                      (unsigned long long)serial);
    else if (set) {   // in front, the least recently used way drops out
        int lk = vk_exec_shared();
        if (lk) plat_mutex_lock(&shader_lock);
        memmove(&set[1], &set[0], (SHADER_WAYS - 1) * sizeof *set);
        set[0] = (ShaderEnt){.serial = serial, .stage = st, .used = 1, .a = a, .s = s};
        if (lk) plat_mutex_unlock(&shader_lock);
    }
    return s;
}
static const GfxShader *shader_for_resolve(VkExec *ex,int st,int *present,int *pending,uint32_t await_ms) {
    return shader_for_resolve_answers(ex,st,present,pending,await_ms,NULL);
}

#include "vk_shader_packet.h"

// ---- descriptors

// The mesh fallback (below, "mesh fallback") runs a program's task and mesh stages as compute modules: while it binds
// one's resources, a compute module's bindings are those of this NVN stage (6 task, 7 mesh), not of the compute stage
// (DrawCtx.mfb_stage).

static int nvn_stage_of(int gfx_stage) {
    if (gfx_stage == GFX_STAGE_CS && dc->mfb_stage) return dc->mfb_stage;
    return gfx_stage == GFX_STAGE_VS ? NVN_STAGE_VS : gfx_stage == GFX_STAGE_FS ? NVN_STAGE_FS
         : gfx_stage == GFX_STAGE_TS ? NVN_STAGE_TASK : gfx_stage == GFX_STAGE_MS ? NVN_STAGE_MESH : NVN_STAGE_CS;
}

static VkDescriptorBufferInfo zero_info(uint64_t max) {
    return (VkDescriptorBufferInfo){Z.zbuf, 0, max < ZERO_BYTES ? max : ZERO_BYTES};
}

// Per-binding descriptor reuse (bind_resources, PB): while a descriptor that may be kept resolves, pb_cap is where its
// census count goes, so a later reuse counts the same bytes again; pb_spoiled is set when the resolution copied guest
// bytes into transient memory or counted more than once, and such a descriptor is not kept (both in DrawCtx).

// vk_mem_count, also kept per (class, use) while a graphics build runs (RS).
static void count_use(DrawCtx *cx, int cls, int use, uint64_t n) {
    vk_mem_count(cls, use, n);
    if (cx->pb_cap) {
        if (cx->pb_cap->has) cx->pb_spoiled = 1;
        else *cx->pb_cap = (PbCount){cls, use, 1, n};
    }
    if (!cx->RS.rec) return;
    for (int i = 0; i < cx->RS.ncnt; i++)
        if (cx->RS.cnt[i].cls == cls && cx->RS.cnt[i].use == use) {
            cx->RS.cnt[i].bytes += n;
            return;
        }
    if (cx->RS.ncnt < (int)(sizeof cx->RS.cnt / sizeof cx->RS.cnt[0])) cx->RS.cnt[cx->RS.ncnt++] = (RsCount){cls, use, n};
    else cx->RS.cnt_over = 1;
}

#include "vk_regular_buffer_draw.inc"
#include "vk_regular_device_result.inc"
#include "vk_regular_device_draw.inc"

static int regular_device_prepare_binding(uint64_t address, uint64_t bytes, const VkMemSpan *selected,
    RcRegistryPosition at, int trace_resolved, VkRegularDeviceRead *read) {
    static int mirror_trace;
    int mode = __atomic_load_n(&mirror_trace, __ATOMIC_RELAXED);
    if (!mode) {
        mode = 1 + (rt_knob("MIRROR_ORIGIN_TRACE", "0") == 1);
        __atomic_store_n(&mirror_trace, mode, __ATOMIC_RELAXED);
    }
    if (trace_resolved || mode == 2 || vk_regular_buffer_trace() || regular_device_world_trace())
        return regular_device_prepare_input(address, bytes, selected, at, read);
    return vk_regular_device_bind_input(address, bytes, selected, at, read);
}

// A buffer descriptor for [addr, addr+size) of guest memory: its backing (a pool's VRAM mirror when it has one) when
// aligned, a copy in transient memory when the backing is host memory with an unaligned offset. 0 when neither works.
// written: the shader stores into it (a mirror's range goes back to guest memory at the end of the submission).
static int resolved_input_reuse(VkExec *, uint64_t, uint64_t, uint64_t, uint64_t,
                                VkRegularDeviceRole, VkDescriptorBufferInfo *);
static void resolved_input_capture(VkExec *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                    const VkMemSpan *, VkRegularDeviceRole);

static int bind_range(VkExec *ex, uint64_t addr, uint64_t size, uint64_t align, uint64_t max, int use, int written,
                      uint32_t regular_member, VkRegularDeviceRole native_role, VkDescriptorBufferInfo *out) {
    if (!written && resolved_input_reuse(ex, addr, size, align, max, native_role, out)) return 1;
    VkRegularBufferRole role = use == VK_MUSE_UBO ? REGULAR_BUFFER_UBO : REGULAR_BUFFER_SSBO;
    if (!written && regular_member != UINT32_MAX && size) {
        VkRegularBufferRead *retained = regular_lookup(ex, role, regular_member, addr, size < max ? size : max);
        if (retained) { *out = retained->descriptor; return 1; }
    }
    VkMemSpan sp;
    if (!addr || !vk_mem_resolve(addr, 1, &sp)) return 0;
    uint64_t n = size && size < sp.avail ? size : sp.avail;
    if (n > max) n = max;
    if (!n) return 0;
    if (sp.offset % align == 0) {
        VK_MEM_USE(sp);
        *out = (VkDescriptorBufferInfo){sp.buffer, sp.offset, n};
        if (!written) resolved_input_capture(ex, addr, size, align, max, n, &sp, native_role);
        if (written) {
            note_written(ex, addr, n, &sp);
            vk_mem_gpu_wrote_shader(&sp, n);
            vk_usnap_drop(addr, n);
        }
        count_use(ex->dc, sp.cls, use, n);
        VK_MEM_BOUND(sp);
        return 1;
    }
    if (sp.alloc) return 0;
    if (!written && regular_member != UINT32_MAX && size && n == (size < max ? size : max) &&
        regular_descriptor_raw(ex, role, regular_member, addr, n, align, &sp, out)) return 1;
    VkBuffer b;
    VkDeviceSize o;
    ex->dc->RS.volatile_ = 1;
    ex->dc->pb_spoiled = 1;
    memcpy(scratch(ex, n, &b, &o), (const void *)(uintptr_t)addr, n);
    vk_mem_count(sp.cls, VK_MUSE_CPU_READ, n);
    vk_mem_count(VK_MCLS_SCRATCH, use, n);
    *out = (VkDescriptorBufferInfo){b, o, n};
    return 1;
}

static void c0_table(uint8_t *at, const p_bind_buf b[16], int rows) {
    for (int r = 0; r < rows; r++) {
        uint64_t a = b[r].addr;
        uint32_t n = (uint32_t)b[r].size;
        memcpy(at + 16 * r, &a, 8);
        memcpy(at + 16 * r + 8, &n, 4);
    }
}

// The driver constant bank c0 as GLSLC-compiled shaders read it. Storage-buffer tables {u64 address, u32 size} every
// 16 bytes at 0x110 (vertex), 0x510 (fragment), 0x310 (compute): the translator's GlobalToStorage fallback loads each
// candidate base from here and compares the global pointer against it. Compute: dispatch size at 0x200, the uniform
// buffer table at 0x210 + 16 r. Graphics: the largest point size (Maxwell's limit, GLSLC clamps gl_PointSize to it) at
// 0x610, the base instance at 0x644. NVN2 task and mesh stages: storage tables at 0x670 and 0x770 (the game binds
// slots 0-2 there, and their programs read 0x670.. and 0x770..). The mesh table starts 0x90 bytes before the bank's
// end: it holds the 9 slots that fit, and sixteen would write 0x6C bytes past the bank. Other stages: zeros. Unbound
// slots read zero, since the replay keeps them zero.
// Byte offset of a stage's storage buffer table in c0, -1 for none.
static int c0_ssbo_base(int stage) {
    return stage == NVN_STAGE_VS ? 0x110 : stage == NVN_STAGE_FS ? 0x510 : stage == NVN_STAGE_CS ? 0x310
         : stage == NVN_STAGE_TASK ? 0x670 : stage == NVN_STAGE_MESH ? 0x770 : -1;
}

void vk_c0_fill(uint8_t bank[VK_C0_BYTES], int stage, const p_bind_buf ssbo[16], const p_bind_buf ubo[16],
                const uint32_t dispatch[3], uint32_t base_instance) {
    memset(bank, 0, VK_C0_BYTES);
    int base = c0_ssbo_base(stage);
    if (base < 0) return;
    int rows = (int)(VK_C0_BYTES - (uint32_t)base) / 16;
    c0_table(bank + base, ssbo, rows < 16 ? rows : 16);
    if (stage == NVN_STAGE_TASK || stage == NVN_STAGE_MESH) return;
    if (stage == NVN_STAGE_CS) {
        memcpy(bank + 0x200, dispatch, 12);
        c0_table(bank + 0x210, ubo, 16);
        return;
    }
    const float max_point = 2047.0f;
    memcpy(bank + 0x610, &max_point, 4);
    memcpy(bank + 0x644, &base_instance, 4);
}

static int c0_on(void) {   // NX2NAVI_FIX_C0=0: c0 reads zeros instead of the driver constants
    static int on = -1;
    if (on < 0) {
        on = cfg_bool("NX2NAVI_FIX_C0");
    }
    return on;
}

// c0 from replay scratch; a bank equal to the stage's previous one reuses its range, so it costs no copy.
static void nvn2_cs_tables(const uint8_t *ctl, uint32_t *ubos, uint32_t *ssbos);
static uint32_t nvn2_cs_tables_at(const uint8_t *ctl);

static void c0_capture_bytes(uint8_t bank[VK_C0_BYTES], const VkExec *ex, int st,
                             const uint32_t dim[3], uint32_t binst, int nvn2_push, const uint8_t *pctl) {
    vk_c0_fill(bank, st, ex->ssbo[st], ex->ubo[st], dim, binst);
    if (nvn2_push) {
        // the pushed constants from 0x10, the driver's tables after them (push_ptr, nvn2_cs_tables_at)
        uint32_t nu, ns, ta = nvn2_cs_tables_at(pctl);
        nvn2_cs_tables(pctl, &nu, &ns);
        uint32_t pn = ta - 0x10 < sizeof ex->cs_push ? ta - 0x10 : sizeof ex->cs_push;
        memcpy(bank + 0x10, ex->cs_push, pn < VK_C0_BYTES - 0x10 ? pn : VK_C0_BYTES - 0x10);
        // Bytes 0-0xb of an NVN2 compute bank are the dispatch's group counts (x, y, z). The fog pass after the
        // integration (passes 0115/0116 of a Kokiri frame) maps each thread to tid / (groups * 16 - 1): with zeros
        // there every thread read the same point. An indirect dispatch leaves them 0 (op_dispatch_indirect).
        memcpy(bank, dim, 12);
        for (uint32_t k = 0; k < nu + ns && ta + 16 * k + 12 <= VK_C0_BYTES; k++) {
            const p_bind_buf *sb = k < nu ? (k < 18 ? &ex->ubo[st][k] : NULL) : (k - nu < 16 ? &ex->ssbo[st][k - nu] : NULL);
            if (!sb) continue;
            uint32_t sz = (uint32_t)sb->size;
            memcpy(bank + ta + 16 * k, &sb->addr, 8), memcpy(bank + ta + 16 * k + 8, &sz, 4);
        }
    }
}

static VkDescriptorBufferInfo c0_info(VkExec *ex, int st) {
    VkDescriptorBufferInfo captured;
    if (effect_uniform_descriptor(ex,st,0,&captured)) return captured;
    DrawCtx *const cx = ex->dc;
    int k = st == NVN_STAGE_VS ? 0 : st == NVN_STAGE_FS ? 1 : 2;
    // vk_c0_fill reads the storage slots, and the uniform slots and dispatch size for compute or the base instance for
    // graphics: equal inputs give the same bank, so neither the fill nor the 2 KiB compare is needed.
    // A vertex or fragment bank depends on the storage slots and the base instance alone (the rest of its inputs record
    // is zero): those two are compared without building and comparing the whole 1.8 KiB record on every draw.
    if (k < 2 && cx->B.c0_valid[k] && cx->B.c0_in[k].binst == cx->c0_binst &&
        !memcmp(cx->B.c0_in[k].ssbo, ex->ssbo[st], sizeof cx->B.c0_in[k].ssbo))
        return (VkDescriptorBufferInfo){cx->B.c0_buf[k], cx->B.c0_off[k], VK_C0_BYTES};
    typeof(cx->B.c0_in[0]) in;
    memset(&in, 0, sizeof in);
    memcpy(in.ssbo, ex->ssbo[st], sizeof in.ssbo);
    if (st == NVN_STAGE_CS) memcpy(in.ubo, ex->ubo[st], sizeof in.ubo), memcpy(in.dim, cx->c0_dim, sizeof in.dim);
    else in.binst = cx->c0_binst;
    // NVN2 compute: the bank holds the push constants from byte 0x10 (then the program's handle table, which the
    // host does not read: textures and images are bound by slot).
    const uint8_t *pctl = NULL, *pcode;
    uint32_t plen;
    int nvn2_push = st == NVN_STAGE_CS && ex->prog && find_stage(ex->dc, ex->prog, st, &pctl, &pcode, &plen) && ctl_nvn2(pctl);
    if (nvn2_push) memcpy(in.push, ex->cs_push, sizeof in.push);
    if (cx->B.c0_valid[k] && !memcmp(&in, &cx->B.c0_in[k], sizeof in))
        return (VkDescriptorBufferInfo){cx->B.c0_buf[k], cx->B.c0_off[k], VK_C0_BYTES};
    cx->B.c0_in[k] = in;
    uint8_t tmp[VK_C0_BYTES];
    c0_capture_bytes(tmp, ex, st, cx->c0_dim, cx->c0_binst, nvn2_push, pctl);
    if (!cx->B.c0_valid[k] || memcmp(tmp, cx->B.c0[k], VK_C0_BYTES)) {
        memcpy(scratch(ex, VK_C0_BYTES, &cx->B.c0_buf[k], &cx->B.c0_off[k]), tmp, VK_C0_BYTES);
        memcpy(cx->B.c0[k], tmp, VK_C0_BYTES);
        cx->B.c0_valid[k] = 1;
    }
    return (VkDescriptorBufferInfo){cx->B.c0_buf[k], cx->B.c0_off[k], VK_C0_BYTES};
}

// The buffer range limits, read once: the device's properties are a cold cache line on every binding of every draw.
static struct { uint64_t ubo_max, ubo_align, sbo_max, sbo_align; } LIM;

static void limits_init(void) {
    const VkPhysicalDeviceLimits *l = &vk_ctx()->props.limits;
    LIM.ubo_align = l->minUniformBufferOffsetAlignment, LIM.sbo_max = l->maxStorageBufferRange;
    LIM.sbo_align = l->minStorageBufferOffsetAlignment;
    __atomic_store_n(&LIM.ubo_max, l->maxUniformBufferRange, __ATOMIC_RELEASE);
}

// Per-object motion (section at the end): while it records a draw again, these replace the uniform bindings of the
// vertex stage's slots 18-20 (last frame's camera, bones and place) and the fragment stage's slot 3 (its parameters)
// (DrawCtx.mo_ovr).

static int inline_uniform_input(VkExec *, unsigned member, uint64_t address, uint64_t bytes,
                                uint64_t alignment, VkDescriptorBufferInfo *);

typedef struct { uint64_t ns; unsigned outcome; } MixedLookupTiming;

static VkDescriptorBufferInfo ubo_info_with_hint(VkExec *ex, int st, int slot, uint32_t *region_hint,
                                             VkMixedUniformGroup *group, MixedLookupTiming *timing) {
    DrawCtx *const cx = ex->dc;
    cx->resolved_descriptor_binding = (uint32_t)slot;
    if (cx->mo_ovr_on && (st == NVN_STAGE_VS || st == NVN_STAGE_FS) && slot >= 0 && slot < 32 &&
        cx->mo_ovr[st][slot].buffer)
        return cx->mo_ovr[st][slot];
    VkDescriptorBufferInfo captured;
    if (effect_uniform_descriptor(ex,st,slot,&captured)) return captured;
    if (!__atomic_load_n(&LIM.ubo_max, __ATOMIC_ACQUIRE)) limits_init();
    uint64_t max = LIM.ubo_max, align = LIM.ubo_align;
    VkDescriptorBufferInfo bi;
    if (slot == 0 && c0_on()) {
        VkDescriptorBufferInfo result=c0_info(ex,st);
        effect_uniform_record(ex,st,0,result,cx->B.c0[st==NVN_STAGE_VS?0:st==NVN_STAGE_FS?1:2]);
        return result;
    }
    if (slot == 1 && ex->prog) {   // compiler constants stored after the shader code
        const uint8_t *ctl, *code;
        uint32_t len, c1;
        if (find_stage(ex->dc, ex->prog, st, &ctl, &code, &len)) {
            c1 = ctl_c1(ctl, len);
            if (ctl_nvn2(ctl)) memcpy(&len, ctl + 0x44, 4);   // NVN2: c1 is [+0x40, +0x44) after the code
            if (c1 < len && bind_range(ex, (uint64_t)(uintptr_t)code + c1, len - c1, align, max, VK_MUSE_UBO, 0, UINT32_MAX, REGULAR_DEVICE_UNIFORM, &bi)) {
                effect_uniform_record(ex,st,1,bi,code+c1);return bi;
            }
        }
    } else if (slot >= 3 && slot - 3 < 18) {
        const p_bind_buf *b = &ex->ubo[st][slot - 3];
        uint64_t extent = b->size < max ? b->size : max;
        uint32_t member = (uint32_t)(st * 32 + slot);
        if (resolved_input_reuse(ex, b->addr, b->size, align, max, REGULAR_DEVICE_UNIFORM, &bi)) return bi;
        VkRegularBufferRead *acquired = regular_lookup(ex, REGULAR_BUFFER_UBO, member, b->addr, extent);
        if (acquired) return acquired->descriptor;
        VkUsnapLease lease;
        const uint64_t lookup_start = timing ? kern_now_ns() : 0;
        int snapped = 0;
        if (extent) {
            if (group)
                snapped = vk_usnap_find_lease_grouped(b->addr, extent, align, &bi, &lease, region_hint, group,
                                                     (unsigned)st * 18 + (unsigned)slot - 3);
            else if (region_hint)
                snapped = vk_usnap_find_lease_hinted(b->addr, extent, align, &bi, &lease, region_hint);
            else
                snapped = vk_usnap_find_lease(b->addr, extent, align, &bi, &lease);
        }
        if (timing) *timing = (MixedLookupTiming){kern_now_ns() - lookup_start, (unsigned)snapped + 1};
        if (cx->prep_capture) *cx->prep_capture = snapped ? lease : (VkUsnapLease){0};
        if (snapped) {   // as of the submit call
            regular_submit_snapshot(ex, st, slot, &lease, bi, 1);
            count_use(ex->dc, VK_MCLS_SCRATCH, VK_MUSE_UBO, bi.range);
            if(vk_usnap_map())effect_uniform_record(ex,st,slot,bi,vk_usnap_map()+bi.offset);
            return bi;
        }
        if (extent && inline_uniform_input(ex, member, b->addr, extent, align, &bi)) return bi;
        if (bind_range(ex, b->addr, b->size, align, max, VK_MUSE_UBO, 0, member, REGULAR_DEVICE_UNIFORM, &bi)) return bi;
    }
    return zero_info(max);
}

static VkDescriptorBufferInfo ubo_info(VkExec *ex, int st, int slot) {
    return ubo_info_with_hint(ex, st, slot, NULL, NULL, NULL);
}

typedef struct ShaderBufferSelection ShaderBufferSelection;
typedef struct {
    uint32_t set,binding;
    BufferPointerRead pointer_source;
    uint64_t addr,size,authority_size;
    VkDescriptorBufferInfo descriptor;
    VkMemSpan span;
    const uint8_t *bytes;
    CbRes *regular_owner;
    ScratchUse *regular_storage;
    ShaderBufferSelection *native;
    int finite_direct;
    int immutable,written;
} EffectStorageCapture;
typedef struct {
    VkExec *ex;
    const GfxShader *shader;
    int stage;
    uint32_t groups[3], base_instance;
    uint8_t c0[VK_C0_BYTES];
    int c0_ready, uniform_write_plan;
    VkUsnapLease lease[32];
    uint32_t leased;
    VkDescriptorBufferInfo uniform[32];
    const uint8_t *uniform_bytes[32];
    uint32_t uniforms;
    EffectStorageCapture *storage;
    uint32_t storage_count,storage_capacity;
    RcRegistryPosition read_position;
    int narrowed;
    uint32_t vertex_lo,vertex_hi,instance_lo,instance_hi;
    int vertices_known,direct_dispatch,read_proof_active;
    uint64_t input_refused;
} EffectInputCapture;

typedef struct {
    const GfxShaderRes *resource;
    uint64_t handle,size;
    int stage,slot,written,has_view;
    view_t view;
    VkTexImage image;
    VkDescriptorImageInfo descriptor;
} EffectImageCapture;
typedef struct {
    VkTexImage output;
    uint64_t size;
    VkDlaaSceneEffects scene;
} EffectFallbackCapture;
struct EffectDeclaration {
    ResourceCommandEffects *commands;
    ResolvedBufferInput *resolved;
    uint32_t resolved_count, resolved_capacity;
    BufferPointerMemo *buffer_pointers;
    uint32_t buffer_pointer_count, buffer_pointer_capacity;
    uint8_t reused_resolved_packet, reused_buffer_sets;
    VkNativeEffectSet *native_effects;
    RcRegistryPosition position;
    unsigned opaque_reasons;
    int opaque_gpa_only, companion_writes, possible_linear_writes;
    const VkGpaNativeFootprint *physical_writes;
    uint64_t physical_writer_part;
    uint32_t physical_buffer_members, physical_image_members;
    VkGpaNativeRange explicit_buffer;
    uint64_t explicit_buffer_address;
    uint32_t opcode;
    const prog_t *program;
    uint64_t program_serial;
    MeshArgumentRead *mesh_argument;
    VkDescriptorBufferInfo indices;
    CbRes *regular_index_owner;
    ScratchUse *regular_index_storage;
    uint32_t vertex_lo,vertex_hi;
    int index_captured;
    uint64_t index_addr;
    const GfxShader *shader[8];
    EffectInputCapture *capture[8];
    EffectImageCapture *images;
    EffectFallbackCapture *fallback;
    uint32_t image_count;
    VkGpaWriteScope *gpa;
    VkGpaBinding *gpa_binding;
    uint64_t gpa_binding_generation, gpa_binding_part, gpa_effect_topology;
    VkDescriptorBufferInfo gpa_binding_descriptor;
    VkGpaEffectRange *gpa_effects;
    uint32_t gpa_count;
    uint64_t gpa_part;
    uint8_t gpa_world;
    int gpa_unknown,gpa_declared,gpa_prepared,gpa_recorded;
    const char *range_trace_gate;
    uint32_t range_trace_count, range_trace_status;
    const GfxShader *fallback_shader;
    uint8_t fallback_shader_stage, fallback_shader_status, fallback_shader_priority;
    uint8_t writer_scope_gate, writer_scope_has_binding;
    uint32_t writer_scope_set, writer_scope_binding;
};
static void fallback_writer_shader(EffectDeclaration *d, int stage, const GfxShader *shader,
                                   uint8_t status, uint8_t priority) {
    if (priority <= d->fallback_shader_priority) return;
    d->fallback_shader = shader;
    d->fallback_shader_stage = (uint8_t)stage;
    d->fallback_shader_status = status;
    d->fallback_shader_priority = priority;
}
static int effect_range_trace(const EffectDeclaration *d) {
    static uint64_t target = UINT64_MAX;
    uint64_t serial = __atomic_load_n(&target, __ATOMIC_RELAXED);
    if (serial == UINT64_MAX) {
        const char *setting = cfg_get("NX2NAVI_EFFECT_RANGE_TRACE_PROGRAM");
        serial = 0;
        if (setting && setting[0] >= '0' && setting[0] <= '9') {
            char *end;
            uint64_t parsed = strtoull(setting, &end, 10);
            if (!*end && parsed < UINT64_MAX) serial = parsed;
        }
        __atomic_store_n(&target, serial, __ATOMIC_RELAXED);
    }
    return serial && d && d->program_serial == serial;
}
// The allocation already contains the original immutable descriptor bytes. Keep only this exact
// allocation in the tail owner, and keep its earlier offsets out of the tail scratch allocator.
static CbRes *effect_adopt_scratch(VkExec *ex, CbRes *prefix, CbRes *prior,
                                   ScratchUse *storage, VkDescriptorBufferInfo descriptor) {
    if (prior != prefix || !storage) return prior;
    if (descriptor.buffer != storage->buffer || descriptor.offset > storage->size ||
        descriptor.range > storage->size - descriptor.offset)
        rt_fatal("vk: original effect input lost its captured scratch range");
    CbRes *tail = cb_res(ex);
    for (int i = 0; i < tail->nchunks; ++i)
        if (tail->chunks[i].use == storage) return tail;
    if (tail->nchunks == tail->cchunks) tail->chunks = grow(tail->chunks, &tail->cchunks, sizeof *tail->chunks);
    vk_regular_buffer_storage_retain(storage, REGULAR_STORAGE_SCRATCH);
    tail->chunks[tail->nchunks++] = (Chunk){.buf = storage->buffer, .alloc = storage->alloc,
        .map = storage->map, .size = storage->size, .used = storage->size, .use = storage};
    return tail;
}

static void effect_adopt_prefix_inputs(VkExec *ex, CbRes *prefix) {
    EffectDeclaration *decl = effect_current;
    if (!decl || !decl->position.ordinal || decl->program != ex->prog || decl->position.scene != prefix->fence)
        return;
    const RcRegistryPosition read = {decl->position.scene, decl->position.ordinal - 1};
    if (rc_registry_position_compare(read, vk_exec_resource_position())) return;
    for (unsigned st = 0; st < 8; ++st) {
        EffectInputCapture *capture = decl->capture[st];
        if (!capture || capture->ex != ex || !capture->narrowed) continue;
        for (uint32_t i = 0; i < capture->storage_count; ++i) {
            EffectStorageCapture *storage = &capture->storage[i];
            if (storage->immutable && !storage->written)
                storage->regular_owner = effect_adopt_scratch(ex, prefix, storage->regular_owner,
                                                               storage->regular_storage, storage->descriptor);
        }
    }
    if (decl->index_captured && decl->capture[NVN_STAGE_VS] && decl->capture[NVN_STAGE_VS]->narrowed)
        decl->regular_index_owner = effect_adopt_scratch(ex, prefix, decl->regular_index_owner,
                                                         decl->regular_index_storage, decl->indices);
}
static int effect_storage_input_read(EffectInputCapture *,uint32_t,uint32_t,uint64_t,size_t,void *);
static int effect_input_builtin(void *,uint32_t,uint32_t,uint64_t *,uint64_t *);
static int effect_capture_uniform(EffectInputCapture *capture,int slot) {
    if (slot<0 || slot>=32) return 0;
    if(capture->uniforms & (1u<<slot)) return 1;
    VkExec *ex=capture->ex;
    if(slot==0 && c0_on()) {
        if(capture->stage==NVN_STAGE_CS && !capture->direct_dispatch)return 0;
        const uint8_t *ctl=NULL,*code;uint32_t len;
        int nvn2=capture->stage==NVN_STAGE_CS && ex->prog &&
            find_stage(ex->dc,ex->prog,capture->stage,&ctl,&code,&len) && ctl_nvn2(ctl);
        c0_capture_bytes(capture->c0,ex,capture->stage,capture->groups,capture->base_instance,nvn2,ctl);
        capture->uniform_bytes[0]=capture->c0;capture->c0_ready=1;
        capture->uniform[0].range=VK_C0_BYTES;
    } else {
        if(slot<3 || slot-3>=18) return 0;
        if(!__atomic_load_n(&LIM.ubo_max,__ATOMIC_ACQUIRE)) limits_init();
        const p_bind_buf *b=&ex->ubo[capture->stage][slot-3];
        uint64_t n=b->size<LIM.ubo_max?b->size:LIM.ubo_max;
        if(!b->addr || !n || rc_registry_read_range_at(rc_registry_runtime(),(RcSourceRange){1,b->addr,n},
                                                      capture->read_position)!=RC_REGISTRY_OK) return 0;
        VkUsnapLease lease;VkDescriptorBufferInfo descriptor;
        if(!vk_usnap_find_lease(b->addr,n,LIM.ubo_align,&descriptor,&lease)) return 0;
        const uint8_t *bytes=vk_usnap_map();
        if(!bytes || !vk_usnap_lease_valid(&lease)) return 0;
        capture->lease[slot]=lease;capture->leased|=1u<<slot;
        capture->uniform[slot]=descriptor;capture->uniform_bytes[slot]=bytes+descriptor.offset;
    }
    capture->uniforms|=1u<<slot;return 1;
}

static int effect_input_current(const EffectInputCapture *capture) {
    for (uint32_t bits = capture->leased; bits; bits &= bits - 1)
        if (!vk_usnap_lease_valid(&capture->lease[(unsigned)__builtin_ctz(bits)])) return 0;
    return 1;
}

static int effect_input_read_impl(void *context,uint32_t set,uint32_t binding,uint64_t offset,
                             size_t size,void *destination) {
    EffectInputCapture *capture=context;
    if(!size || size>UINT64_MAX-offset || capture->ex->dc->mo_ovr_on) return 0;
    const GfxShaderRes *resources;
    int n=gfx_shader_resources(capture->shader,GFX_RES_UBO,&resources);
    for(int i=0;i<n;i++) if(resources[i].set==set && resources[i].binding==binding) {
        int slot=resources[i].slot;
        // Only the driver-owned bank is immutable independently of guest
        // buffer aliases across all stages of this draw.
        if(capture->uniform_write_plan && slot != 0) return 0;
        if(!effect_capture_uniform(capture,slot)) return 0;
        uint64_t length=capture->uniform[slot].range;
        if(offset>length || size>length-offset) return 0;
        memcpy(destination,capture->uniform_bytes[slot]+offset,size);return 1;
    }
    return !capture->uniform_write_plan && effect_storage_input_read(capture,set,binding,offset,size,destination);
}

static int effect_input_read(void *context,uint32_t set,uint32_t binding,uint64_t offset,size_t size,void *out) {
    int result=effect_input_read_impl(context,set,binding,offset,size,out);
    if(!result)((EffectInputCapture *)context)->input_refused++;
    return result;
}

static RcEffectResult effect_shader_ranges(EffectInputCapture *capture, int direct_dispatch,
                                           RcEffectRange *ranges, size_t capacity, size_t *count) {
    const RcEffectProgram *program = gfx_shader_effects(capture->shader);
    *count = 0;
    if (!program || !rc_effect_supported(program)) return RC_EFFECT_UNKNOWN;
    capture->uniform_write_plan = rc_effect_uniform_write_plan(program);
    DrawCtx *cx = capture->ex->dc;
    size_t workspace = rc_effect_workspace_size(program);
    if (workspace > cx->effect_workspace_bytes) {
        void *p = realloc(cx->effect_workspace, workspace);
        if (!p) return RC_EFFECT_UNKNOWN;
        cx->effect_workspace = p;
        cx->effect_workspace_bytes = workspace;
    }
    RcEffectInputs inputs = {.read = effect_input_read, .context = capture,
        .direct_dispatch = (uint32_t)direct_dispatch, .workspace = cx->effect_workspace,
        .workspace_bytes = cx->effect_workspace_bytes, .builtin=effect_input_builtin};
    memcpy(inputs.groups, capture->groups, sizeof inputs.groups);
    gfx_shader_local_size(capture->shader, inputs.local);
    RcEffectMemo *memo=effect_memo_for(cx,capture->shader,capture->stage);
    int reused=0;
    RcEffectResult result = memo ? rc_effect_evaluate_memo(program, &inputs, memo, ranges, capacity, count, &reused) :
        rc_effect_evaluate(program, &inputs, ranges, capacity, count);
    if(reused)effect_stats.memo_hits++;else effect_stats.memo_misses++;
    // A memo replays exact read/builtin dependencies through this command's bound-input capture callbacks.
    // Dependency equality never bypasses the current leases or command-wide input/output alias validation.
    if (!effect_input_current(capture)) { *count = 0; return RC_EFFECT_UNKNOWN; }
    return result;
}

// The NVN slot of a storage binding. The translator numbers a shader's storage buffers in the order it meets them
// (GfxShaderRes.slot); the NVN slot is the entry of the driver constant buffer c0 that holds the buffer's address
// (cbuf_slot 0, handle = word offset): 16-byte entries at byte 0x110 (vertex), 0x510 (fragment) and 0x310 (compute).
// A compute address at c0 0x210..0x30f is uniform block (offset - 0x210) / 16 read as storage: *ubo is set. -1: the
// address is not in c0 (the shader loads it from a user uniform block: ubo_ptr) or the stage has no known table.
// Contains code Copyright (c) 2026 jhaizhou (MIT; see THIRD_PARTY_NOTICES.md).
static int ssbo_slot(const GfxShaderRes *r, int st, int *ubo) {
    *ubo = 0;
    if (r->cbuf_slot != 0) return -1;
    int off = r->handle * 4, base = c0_ssbo_base(st);
    if (st == NVN_STAGE_CS && off >= 0x210 && off < 0x310 && (off - 0x210) % 16 == 0) {
        *ubo = 1;
        return (off - 0x210) / 16;
    }
    return base >= 0 && off >= base && off < base + 0x100 && (off - base) % 16 == 0 ? (off - base) / 16 : -1;
}

// 1 when the shader loads the storage buffer's address from a user uniform block (cbuf_slot 3.., NVN uniform slot
// cbuf_slot - 3, byte offset handle * 4). Some terrain reads its vertices through one, about 500 draws a frame;
// with a zero buffer they collapse and the ground is missing.
static int ubo_ptr_res(const GfxShaderRes *r) {
    return r->cbuf_slot >= 3 && r->cbuf_slot - 3 < 18;
}

// The inline uniform updates of the submission being replayed, newest last (a ring of UPD_N). op_update_ub writes them
// into the buffer's GPU copy; guest memory gets them only from the write-back when the submission ends. The terrain
// rewrites its pointer block this way before every draw, all at one address, so ubo_ptr reads the latest update that
// covers the pointer, else memory. Payloads stay in the recorded command buffer for the whole replay.
#define UPD_N 4096
static struct {
    uint64_t fence;                      // the submission the entries belong to
    uint32_t n;                          // updates noted in it
    struct { uint64_t lo, hi; const uint8_t *data; VkRegularInlineUpdate native; } u[UPD_N];
} UPD;

static void upd_note(const VkExec *ex, const p_update_ub *u, VkRegularInlineUpdate native) {
    if (UPD.fence != ex->fence) UPD.fence = ex->fence, UPD.n = 0;
    UPD.u[UPD.n++ % UPD_N] = (typeof(UPD.u[0])){u->dst, u->dst + u->size, u->data, native};
}

#include "vk_inline_uniform_draw.inc"

// 1 when an update of this submission supplied [a, a+n).
static int upd_read(const VkExec *ex, uint64_t a, void *out, size_t n) {
    if (UPD.fence != ex->fence) return 0;
    uint32_t top = vk_exec_upd_top(UPD.n);   // a replay worker's chunk: the updates before its group
    for (uint32_t i = top, end = top > UPD_N ? top - UPD_N : 0; i-- > end;) {
        const typeof(UPD.u[0]) *e = &UPD.u[i % UPD_N];
        if (a >= e->hi || a + n <= e->lo) continue;
        if (a < e->lo || a + n > e->hi) return 0;   // partly covered: memory
        memcpy(out, e->data + (a - e->lo), n);
        return 1;
    }
    return 0;
}

// That address as the bound block holds it at this point of the replay; 0 when the block is unbound or too short. The
// block has no size field.
static BufferPointerRead buffer_pointer_word(const VkExec *ex, uint64_t address, uint64_t offset, int verify) {
    BufferPointerRead read = {.address = address, .offset = offset};
    if (!address || address > UINT64_MAX - offset || address + offset > UINT64_MAX - 8) return read;
    if (upd_read(ex, address + offset, &read.value, 8)) read.kind = BUFFER_SELECTOR_INLINE;
    else {
        VkMemSpan span;
        if (vk_mem_lookup(address + offset, 8, &span)) {
            const uint8_t *visible = NULL;
            VkRegularBufferRead source = {.position = vk_exec_resource_position(), .address = address + offset, .bytes = 8};
            if (verify) {
                const char *reason;
                if (regular_cpu_read_select(&source, &span, &reason))
                    visible = regular_cpu_read_hold(&source, &reason);
            }
            if (visible) {
                memcpy(&read.value, visible, 8);
                mem_regular_read_release();
                read.mapping = source.mapping;
                read.authority = source.authority;
                read.kind = BUFFER_SELECTOR_VERIFIED_HOST;
            } else {
                memcpy(&read.value, (const void *)(uintptr_t)(address + offset), 8);
                read.kind = BUFFER_SELECTOR_HOST;
            }
        }
    }
    return read;
}

static BufferPointerRead uniform_pointer_read(const VkExec *ex, int st, const GfxShaderRes *r, int verify) {
    const p_bind_buf *u = &ex->ubo[st][r->cbuf_slot - 3];
    const uint64_t off = (uint64_t)r->handle * 4;
    return u->size < off + 8 ? (BufferPointerRead){0} : buffer_pointer_word(ex, u->addr, off, verify);
}

static uint64_t ubo_ptr(const VkExec *ex, int st, const GfxShaderRes *r) {
    return uniform_pointer_read(ex, st, r, 0).value;
}

// NVN2 compute c0 (fitted to the storage offsets of 2549 compute programs against their control sections, round 24):
// from byte 0x10 the constants the game pushed (PushComputeConstants), then a table of uniform buffers and one of
// storage buffers, {u64 address, u32 size} every 16 bytes (counts: bytes 1 and 2 of control +0xb0), then 8-byte entries
// (byte 3 of +0xb0, then byte 2 of +0xb4); +0xb8 (high half) is the end of it all, which gives the pushed size. Entry k
// of the storage part is storage slot k (BindStorageBuffer), entry k of the uniform part uniform slot k. Progs 98 and
// 99 (the compute after the composite: auto exposure) push 0x74 bytes, rounded to 0x80, and read storage entries 9 and 8
// at c0+0x120 / +0x1c0; most programs push nothing and have their tables at 0x10.
static void nvn2_cs_tables(const uint8_t *ctl, uint32_t *ubos, uint32_t *ssbos) {
    uint32_t w;
    memcpy(&w, ctl + 0xb0, 4);
    *ubos = w >> 8 & 0xff, *ssbos = w >> 16 & 0xff;
}

// Where the tables start: after the pushed constants.
static uint32_t nvn2_cs_tables_at(const uint8_t *ctl) {
    uint32_t b0, b4, b8;
    memcpy(&b0, ctl + 0xb0, 4), memcpy(&b4, ctl + 0xb4, 4), memcpy(&b8, ctl + 0xb8, 4);
    uint32_t rest = 16 * ((b0 >> 8 & 0xff) + (b0 >> 16 & 0xff)) + 8 * ((b0 >> 24) + (b4 >> 16 & 0xff)), end = b8 >> 16;
    if (!(b0 >> 8 & 0xffff)) return 0x10 + 1024;   // no tables: all of c0 from 0x10 is the pushed constants
    return end >= 0x10 + rest ? end - rest : 0x10;
}

// An NVN2 compute program that takes a storage buffer's address from c0 (c0_info): an entry of the driver's tables
// (the bound uniform or storage slot), or the {u64 address, u32 size} at that place of the constants the game pushed.
// 1 with *out filled; 0 when the program is not NVN2 or the offset is in neither.
static int push_ptr(const VkExec *ex, int st, const GfxShaderRes *r, p_bind_buf *out) {
    const uint8_t *pctl, *pcode;
    uint32_t plen;
    uint32_t o = (uint32_t)r->handle * 4;   // c0 byte offset
    if (st != NVN_STAGE_CS || r->cbuf_slot != 0 || o < 0x10 || !ex->prog || !find_stage(ex->dc, ex->prog, st, &pctl, &pcode, &plen) ||
        !ctl_nvn2(pctl))
        return 0;
    uint32_t nu, ns, ta = nvn2_cs_tables_at(pctl);
    nvn2_cs_tables(pctl, &nu, &ns);
    if (o < ta) {   // in the pushed constants: a pointer the game passes itself
        uint64_t a;
        uint32_t n = 0;
        if (o - 0x10 + 8 > sizeof ex->cs_push) return 0;
        memcpy(&a, ex->cs_push + (o - 0x10), 8);
        if (o - 0x10 + 12 <= sizeof ex->cs_push) memcpy(&n, ex->cs_push + (o - 0x10) + 8, 4);
        *out = (p_bind_buf){0, 0, a, n < (1u << 30) ? n : 0};   // size 0: up to the end of the backing
        return 1;
    }
    uint32_t t = (o - ta) / 16;
    if ((o - ta) % 16 == 0 && t < nu + ns) {
        *out = t < nu ? (t < 18 ? ex->ubo[st][t] : (p_bind_buf){0}) : (t - nu < 16 ? ex->ssbo[st][t - nu] : (p_bind_buf){0});
        return 1;
    }
    static int logged;   // diagnosis: offsets past the tables
    if (logged++ < 16) {
        uint32_t b0, b4, b8;
        memcpy(&b0, pctl + 0xb0, 4), memcpy(&b4, pctl + 0xb4, 4), memcpy(&b8, pctl + 0xb8, 4);
        rt_log("vk: NVN2 compute c0+%#x is past the tables (prog %llu, +0xb0 %08x +0xb4 %08x +0xb8 %08x, tables at %#x)", o,
               (unsigned long long)ex->prog->serial, b0, b4, b8, ta);
    }
    return 0;
}

// The buffer a storage resource names by where its address lives (GfxShaderRes.ptr aside): an NVN slot of the stage, a
// pointer in a user uniform block (size 0: up to the end of the backing), or an NVN2 compute push pointer. *tmp holds
// the last two. NULL when it names none.
static const p_bind_buf *ssbo_direct(const VkExec *ex, int st, const GfxShaderRes *r, int *ubo, p_bind_buf *tmp) {
    int slot = ssbo_slot(r, st, ubo);
    *tmp = (p_bind_buf){0};
    if (slot >= 0 && slot < 16) return *ubo ? &ex->ubo[st][slot] : &ex->ssbo[st][slot];
    if (ubo_ptr_res(r)) return tmp->addr = ubo_ptr(ex, st, r), tmp;
    return push_ptr(ex, st, r, tmp) ? tmp : NULL;
}

// The address of a storage resource read through a pointer table (GfxShaderRes.ptr): the u64 at offset ptr - 1 of the
// buffer it names, as that buffer holds it at this point of the replay (like ubo_ptr); 0 when the buffer is unbound,
// too short or not backed. Ocarina binds such a table as NVN storage slot 1 of most stages (five pointers at 0-0x20)
// and its vertex, pixel and mesh shaders read their instance and light data through them (PORT-HANDOFF.md 7.17).
static BufferPointerRead storage_pointer_read(const VkExec *ex, int st, const GfxShaderRes *r, int verify) {
    p_bind_buf tmp;
    int ubo;
    const p_bind_buf *b = ssbo_direct(ex, st, r, &ubo, &tmp);
    const uint64_t off = r->ptr - 1u;
    return !b || !b->addr || (b->size && b->size < off + 8) ? (BufferPointerRead){0} :
        buffer_pointer_word(ex, b->addr, off, verify && !ubo_ptr_res(r));
}

static uint64_t ptr_addr(const VkExec *ex, int st, const GfxShaderRes *r) {
    return storage_pointer_read(ex, st, r, 0).value;
}
// The equality signature and the descriptor consume the same original selector observation.
// This carries the selector value, without granting CPU visibility for the raw compatibility read.
static BufferPointerRead original_buffer_pointer(const VkExec *ex, int stage, const GfxShaderRes *res) {
    EffectDeclaration *effect = effect_current;
    const int memo = effect && effect->position.scene == ex->fence && effect->program == ex->prog &&
        !ex->dc->mo_ovr_on && !ex->dc->sf_mvprev;
    if (memo)
        for (uint32_t i = 0; i < effect->buffer_pointer_count; ++i) {
            const BufferPointerMemo *entry = &effect->buffer_pointers[i];
            if (entry->key.st == stage && entry->key.res == res) return entry->read;
        }
    int retain = memo;
    if (retain && effect->buffer_pointer_count == effect->buffer_pointer_capacity) {
        uint32_t cap = effect->buffer_pointer_capacity ? effect->buffer_pointer_capacity * 2 : 8;
        if (cap > MAX_BINDINGS) cap = MAX_BINDINGS;
        void *next = cap > effect->buffer_pointer_capacity ? realloc(effect->buffer_pointers, cap * sizeof *effect->buffer_pointers) : NULL;
        if (next) {
            effect->buffer_pointers = next;
            effect->buffer_pointer_capacity = cap;
        } else retain = 0;
    }
    const BufferPointerRead read = res->ptr ?
        storage_pointer_read(ex, stage, res, retain) : uniform_pointer_read(ex, stage, res, retain);
    if (retain)
        effect->buffer_pointers[effect->buffer_pointer_count++] = (BufferPointerMemo){.key = {stage, res}, .read = read};
    return read;
}



// vk_dump.c: the guest address a storage resource of NVN stage st resolves to, 0 when none.
uint64_t vk_exec_storage_addr(const VkExec *ex, int st, const GfxShaderRes *r) {
    p_bind_buf tmp;
    int ubo;
    if (r->ptr) return ptr_addr(ex, st, r);
    const p_bind_buf *b = ssbo_direct(ex, st, r, &ubo, &tmp);
    return b ? b->addr : 0;
}

uint64_t vk_exec_cs_storage_addr(const VkExec *ex, const GfxShaderRes *r) { return vk_exec_storage_addr(ex, NVN_STAGE_CS, r); }

// Resolve descriptor addresses from the same immutable uniform values the declared shader will consume.
// Mutable pointer fallbacks retain the broad compatibility reservation instead of guessing a write footprint.
static int effect_binding_address(EffectInputCapture *c,const GfxShaderRes *r,p_bind_buf *out, BufferPointerRead *source) {
    int ubo=0,slot=ssbo_slot(r,c->stage,&ubo);
    if(slot>=0 && slot<16) *out=ubo?c->ex->ubo[c->stage][slot]:c->ex->ssbo[c->stage][slot];
    else if(ubo_ptr_res(r)) {
        int cs=r->cbuf_slot;uint64_t off=(uint64_t)r->handle*4;
        if(!effect_capture_uniform(c,cs) || off>c->uniform[cs].range || 8>c->uniform[cs].range-off) return 0;
        *out=(p_bind_buf){0};memcpy(&out->addr,c->uniform_bytes[cs]+off,8);
        *source = (BufferPointerRead){.value=out->addr,.address=c->ex->ubo[c->stage][cs - 3].addr,
            .offset=off,.kind=BUFFER_SELECTOR_CAPTURED};
    } else if(!push_ptr(c->ex,c->stage,r,out)) return 0;
    if(r->ptr) {
        // A pointer table must itself be captured, not dereferenced from live guest memory.
        uint64_t off=r->ptr-1,addr=0;VkDescriptorBufferInfo bi;VkUsnapLease lease;
        if(!out->size || off>out->size || 8>out->size-off ||
           rc_registry_read_range_at(rc_registry_runtime(),(RcSourceRange){1,out->addr,out->size},c->read_position)!=RC_REGISTRY_OK ||
           !vk_usnap_find_lease(out->addr,out->size,1,&bi,&lease) || !vk_usnap_map()) return 0;
        memcpy(&addr,vk_usnap_map()+bi.offset+off,8);
        *source = (BufferPointerRead){.value=addr,.address=out->addr,.offset=off,.kind=BUFFER_SELECTOR_CAPTURED};
        if(!vk_usnap_lease_valid(&lease)) return 0;
        out->addr=addr;out->size=0;
    }
    return out->addr!=0;
}
static EffectStorageCapture *effect_storage_find(EffectInputCapture *c,uint32_t set,uint32_t binding) {
    for(uint32_t i=0;i<c->storage_count;i++)
        if(c->storage[i].set==set && c->storage[i].binding==binding) return &c->storage[i];
    return NULL;
}
static EffectStorageCapture *effect_storage_bind(EffectInputCapture *c,const GfxShaderRes *r) {
    EffectStorageCapture *old=effect_storage_find(c,r->set,r->binding);
    if(old) return old;
    if(r->cbuf_slot==VK_GPA_CB_SLOT || r->count>1 ||
       (r->cbuf_slot>=MESHFB_CB_TASK && r->cbuf_slot<=MESHFB_CB_LIST)) return NULL;
    if(!__atomic_load_n(&LIM.ubo_max,__ATOMIC_ACQUIRE)) limits_init();
    p_bind_buf b={0};VkMemSpan sp;
    BufferPointerRead source = {0};
    if(!effect_binding_address(c,r,&b,&source)) return NULL;
    uint64_t lead=vk_caps.sbuf_align?b.addr&(vk_caps.sbuf_align-1):0;
    uint64_t addr=b.addr-lead;
    if(!vk_mem_resolve(addr,1,&sp) || sp.offset%LIM.sbo_align) return NULL;
    uint64_t n=b.size && b.size<=UINT64_MAX-lead && b.size+lead<sp.avail?b.size+lead:sp.avail;
    if(n>LIM.sbo_max)n=LIM.sbo_max;
    if(!n || n>UINT64_MAX-addr) return NULL;
    if(c->storage_count==c->storage_capacity) {
        uint32_t cap=c->storage_capacity?c->storage_capacity*2:8;
        void *p=realloc(c->storage,(size_t)cap*sizeof *c->storage);
        if(!p) return NULL;c->storage=p;c->storage_capacity=cap;
    }
    // Match bind_range: mirror selection may replace the imported buffer. Capture the selected GPU backing,
    // not the pre-selection guest import, so narrowed inputs/writers execute against the same storage as normal binds.
    VK_MEM_USE(sp);
    EffectStorageCapture *v=&c->storage[c->storage_count++];
    *v=(EffectStorageCapture){.set=r->set,.binding=r->binding,.pointer_source=source,.addr=addr,.size=n,.authority_size=n,
        .descriptor={sp.buffer,sp.offset,n},.span=sp,.written=!!(r->flags&1),
        .finite_direct=b.size && !r->ptr && !ubo_ptr_res(r) &&
                       b.size <= UINT64_MAX - lead && n == b.size + lead};
    return v;
}
static int effect_storage_input_read(EffectInputCapture *c,uint32_t set,uint32_t binding,uint64_t off,size_t size,void *out) {
    const GfxShaderRes *rs;int n=gfx_shader_resources(c->shader,GFX_RES_SSBO,&rs);
    const GfxShaderRes *r=NULL;
    for(int i=0;i<n;i++) if(rs[i].set==set && rs[i].binding==binding) {r=&rs[i];break;}
    if(!r || (r->flags&1)) return 0;
    EffectStorageCapture *v=effect_storage_bind(c,r);
    if(!v || off>v->size || size>v->size-off) return 0;
    if(!v->immutable) {
        // A full immutable descriptor is preferred. Large descriptors require the effect compiler's complete read
        // footprint before reducing the copied prefix; never silently replace unread bytes with zeros.
        uint64_t capture_size=v->size;
        if(capture_size>CHUNK_BYTES) {
            if(c->read_proof_active)return 0;
            const RcEffectProgram *program=gfx_shader_effects(c->shader);
            DrawCtx *cx=c->ex->dc;size_t bytes=rc_effect_workspace_size(program);
            if(bytes>cx->effect_read_workspace_bytes) {
                void *p=realloc(cx->effect_read_workspace,bytes);
                if(!p)return 0;cx->effect_read_workspace=p;cx->effect_read_workspace_bytes=bytes;
            }
            RcEffectInputs inputs={.read=effect_input_read,.context=c,.direct_dispatch=c->direct_dispatch,
                .workspace=cx->effect_read_workspace,.workspace_bytes=cx->effect_read_workspace_bytes,
                .builtin=effect_input_builtin};
            memcpy(inputs.groups,c->groups,sizeof inputs.groups);gfx_shader_local_size(c->shader,inputs.local);
            RcEffectRange ranges[128];size_t count=0;c->read_proof_active=1;
            RcEffectResult result=rc_effect_read_ranges(program,&inputs,set,binding,ranges,128,&count);
            c->read_proof_active=0;
            if(result!=RC_EFFECT_COMPLETE)return 0;
            capture_size=0;
            for(size_t i=0;i<count;i++) {
                if(ranges[i].begin>v->size || ranges[i].size>v->size-ranges[i].begin)return 0;
                uint64_t end=ranges[i].begin+ranges[i].size;if(end>capture_size)capture_size=end;
            }
            if(!capture_size || capture_size>CHUNK_BYTES)return 0;
        }
        if(off>capture_size || size>capture_size-off)return 0;
        RcSourceRange range={1,v->addr,capture_size};
        uint64_t authority=rc_registry_authority_epoch(rc_registry_runtime());
        if(!authority || rc_registry_read_range_at(rc_registry_runtime(),range,c->read_position)!=RC_REGISTRY_OK) return 0;
        VkDescriptorBufferInfo old;VkUsnapLease lease;
        const uint8_t *src=NULL;
        int snapped=vk_usnap_find_lease(v->addr,capture_size,1,&old,&lease);
        if(snapped && vk_usnap_map()) src=vk_usnap_map()+old.offset;
        uint64_t protection=0,mapping=0;
        int held=0;
        if(!src) {
            if(!vk_mem_cpu_visible_span(&v->span,v->addr,capture_size)) return 0;
            for(uint64_t p=v->addr&~((1ull<<21)-1);p<v->addr+capture_size;p+=1ull<<21)
                if(!mem_freeze(p) || !mem_frozen_stable(p)) return 0;
            protection=mem_protection_serial();mapping=mem_mapping_serial();
            if(!protection || !mapping || !(held=mem_read_hold(v->addr,capture_size))) return 0;
            src=(const uint8_t *)(uintptr_t)v->addr;
        }
        VkBuffer buffer;VkDeviceSize offset;
        uint8_t *copy=scratch(c->ex,capture_size,&buffer,&offset);
        memcpy(copy,src,(size_t)capture_size);
        int valid=snapped?vk_usnap_lease_valid(&lease):
            mem_mapping_range_unchanged(v->addr,capture_size,mapping) &&
            mem_protection_range_unchanged(v->addr,capture_size,protection);
        if(held) mem_read_release();
        if(!valid || authority!=rc_registry_authority_epoch(rc_registry_runtime()) ||
           rc_registry_read_range_at(rc_registry_runtime(),range,c->read_position)!=RC_REGISTRY_OK) return 0;
        v->descriptor=(VkDescriptorBufferInfo){buffer,offset,capture_size};v->bytes=copy;v->immutable=1;
        v->regular_owner = cb_res(c->ex);
        v->regular_storage = v->regular_owner->chunks[v->regular_owner->nchunks-1].use;
    }
    if(off>v->descriptor.range || size>v->descriptor.range-off)return 0;
    memcpy(out,v->bytes+off,size);return 1;
}
static int effect_input_builtin(void *context,uint32_t builtin,uint32_t component,uint64_t *lo,uint64_t *hi) {
    EffectInputCapture *c=context;
    if(component || !c->vertices_known) return 0;
    if(builtin==42) {*lo=c->vertex_lo;*hi=c->vertex_hi;return 1;}
    if(builtin==43) {*lo=c->instance_lo;*hi=c->instance_hi;return 1;}
    return 0;
}
static EffectDeclaration *effect_for_program(VkExec *ex) {
    EffectDeclaration *d=effect_current;
    if(!d || ex->prog!=d->program || !ex->prog ||
       ex->prog->serial!=d->program_serial || ex->dc->mo_ovr_on || ex->dc->sf_mvprev) return NULL;
    return d;
}
static EffectInputCapture *effect_capture_for_shader(VkExec *ex,int st) {
    if (st < 0 || st >= 8) return NULL;
    EffectDeclaration *d = effect_for_program(ex);
    return d ? d->capture[st] : NULL;
}
static EffectInputCapture *effect_active_capture(VkExec *ex,int st) {
    EffectInputCapture *c=effect_capture_for_shader(ex,st);return c && c->narrowed?c:NULL;
}
#include "vk_shader_buffer.inc"
#include "vk_resolved_buffer_draw.inc"
#include "vk_finite_buffer_trace.inc"
static const GfxShader *effect_selected_shader(VkExec *ex,int st) {
    EffectDeclaration *d=effect_current;
    if(!d || st<0 || st>=8 || ex->prog!=d->program || !ex->prog ||
       ex->prog->serial!=d->program_serial || ex->dc->mo_ovr_on || ex->dc->sf_mvprev) return NULL;
    return d->shader[st];
}
static int effect_uniform_descriptor(VkExec *ex,int st,int slot,VkDescriptorBufferInfo *out) {
    EffectInputCapture *c=effect_active_capture(ex,st);
    if(!c || slot<0 || slot>=32 || !(c->uniforms&(1u<<slot))) return 0;
    if (slot == 0 && c->c0_ready && !c->uniform[0].buffer) {
        // Effect declaration owns the original constants. Pack them after any completed prefix into
        // the part that will bind them, using exactly those bytes even if guest state changed meanwhile.
        VkBuffer buffer;
        VkDeviceSize offset;
        memcpy(scratch(ex, VK_C0_BYTES, &buffer, &offset), c->c0, VK_C0_BYTES);
        c->uniform[0] = (VkDescriptorBufferInfo){buffer, offset, VK_C0_BYTES};
    }
    *out=c->uniform[slot];return out->buffer!=VK_NULL_HANDLE;
}
static int effect_storage_descriptor(VkExec *ex,int st,const GfxShaderRes *r,int written,VkDescriptorBufferInfo *out) {
    EffectInputCapture *c=effect_capture_for_shader(ex,st);
    EffectStorageCapture *v=c?effect_storage_find(c,r->set,r->binding):NULL;
    if(!v || (!c->narrowed && (!written || !v->native))) return 0;
    *out=v->descriptor;
    if (!written && v->immutable) regular_retain_packed(ex, REGULAR_BUFFER_SSBO,
        (uint32_t)(st * 32 + v->binding), v->addr, v->descriptor.range, v->descriptor, VK_INDEX_TYPE_MAX_ENUM, 0, v->regular_owner, v->regular_storage);
    else if (!written) {
        ex->dc->resolved_pointer_source = v->pointer_source;
        ResolvedBufferInput *input = resolved_input_find(ex, v->addr, v->size, 1, v->size, REGULAR_DEVICE_READONLY_STORAGE);
        if (input) resolved_input_bind(input);
        else
        resolved_input_capture(ex, v->addr, v->size, 1, v->size, v->descriptor.range, &v->span,
                               REGULAR_DEVICE_READONLY_STORAGE);
    }
    if(written) {
        shader_buffer_prepare_write(v);
        note_written(ex,v->addr,v->authority_size,&v->span);
        vk_mem_gpu_wrote_shader(&v->span,v->authority_size);vk_usnap_drop(v->addr,v->authority_size);
    }
    return 1;
}
static int effect_gpa_prepare(VkExec *ex) {
    EffectDeclaration *d=effect_current;
    if(!d || !d->gpa || d->position.scene!=ex->fence) return 0;
    d->gpa_prepared=1;return 1;
}
static void effect_gpa_commit(void) {
    EffectDeclaration *d = effect_current;
    if (!d || !d->gpa_prepared || d->gpa_recorded) return;
    d->gpa_recorded = 1;
    if (d->gpa_binding) {
        vk_gpa_binding_confirm(d->gpa, d->gpa_binding);
        const VkGpaNativeFootprint *footprint = vk_gpa_write_footprint(d->gpa);
        if (rt_knob("GPA_BINDING_TRACE", "0")) {
            static unsigned issues[2];
            const unsigned world = frame_step_world_us() >= 0;
            if (__atomic_fetch_add(&issues[world], 1, __ATOMIC_RELAXED) < 24)
                rt_log("resource-core gpa-table issued world=%u scene=%llu ordinal=%llu part=%llu generation=%llu "
                       "descriptor=%p offset=%llu bytes=%llu program=%llu opcode=%u finite_ranges=%u first_address=%#llx first_size=%llu "
                       "physical_complete=%d physical_ranges=%u",
                       world, (unsigned long long)d->position.scene, (unsigned long long)d->position.ordinal,
                       (unsigned long long)d->gpa_binding_part, (unsigned long long)d->gpa_binding_generation,
                       (void *)d->gpa_binding_descriptor.buffer, (unsigned long long)d->gpa_binding_descriptor.offset,
                       (unsigned long long)d->gpa_binding_descriptor.range, (unsigned long long)d->program_serial,
                       d->opcode, d->gpa_count, (unsigned long long)d->gpa_effects[0].addr,
                       (unsigned long long)d->gpa_effects[0].size, footprint != NULL, vk_gpa_footprint_count(footprint));
        }
    }
}

static void pool_domain_note_storage(VkExec *, const GfxShaderRes *, const p_bind_buf *, VkDescriptorBufferInfo);

static VkDescriptorBufferInfo ssbo_info(VkExec *ex, int st, const GfxShaderRes *r, int written) {
    ex->dc->resolved_pointer_source = (BufferPointerRead){0};
    ex->dc->resolved_descriptor_binding = r->binding;
    VkDescriptorBufferInfo captured;
    if (effect_storage_descriptor(ex,st,r,written,&captured)) return captured;
    // The device address table (vk_gpa.c, translator patch 0030). Mirrored pools are not synced for its readers: a sync
    // of every mirror at a table reader's draw copied stale guest bytes over what the GPU had written into the mirrors
    // earlier in the frame, and Kokiri Forest's lit areas went black. A pool read only through the table is rarely a
    // mirrored one (mirrors are made for pools bound as buffers, which sync then). With shadow storage every pool the
    // table names is a copy of guest memory, and nothing resolves the pools such a reader reaches: the binding is
    // noted here, and the copies are brought up to date before the part is submitted (vk_memory.c
    // vk_mem_shadow_table_read). A draw that reuses the descriptors of the one before it (bind_resources) comes after
    // a build in the same command buffer, and the packed descriptors of mo_desc are built in the same guest
    // submission as their draws: either way this ran for the guest submission.
    if (r->cbuf_slot == VK_GPA_CB_SLOT) {
        vk_mem_shadow_table_read();
        VkDescriptorBufferInfo t = vk_gpa_info();
        if (written && t.buffer && !effect_gpa_prepare(ex)) {
            CbRes *resources = cb_res(ex);
            vk_native_effect_unordered(vk_exec_resource_position());
            // An eventual GPA writer missed by original declaration can reach imported mirrors too.
            // The command's opaque guard owns its ordered exclusion until actual disposition.
            if (effect_current) resource_effects_opaque(effect_current->commands);
            if (!resources->gpa_writes) resources->gpa_writes = vk_gpa_write_begin();
        }
        return t.buffer ? t : (VkDescriptorBufferInfo){Z.zbuf, 0, VK_WHOLE_SIZE};
    }
    // The mesh fallback's own buffers (mesh_fb.c): no guest memory behind them
    if (r->cbuf_slot >= MESHFB_CB_TASK && r->cbuf_slot <= MESHFB_CB_LIST) return vk_meshfb_buffer(r->cbuf_slot);
    if (!__atomic_load_n(&LIM.ubo_max, __ATOMIC_ACQUIRE)) limits_init();
    uint64_t max = LIM.sbo_max, align = LIM.sbo_align;
    VkDescriptorBufferInfo bi;
    int ubo = 0;
    p_bind_buf up = {0};
    const p_bind_buf *b;
    if (r->ptr || ubo_ptr_res(r)) {
        ex->dc->resolved_pointer_source = original_buffer_pointer(ex, st, r);
        up.addr = ex->dc->resolved_pointer_source.value;
        b = &up;
    } else b = ssbo_direct(ex, st, r, &ubo, &up);
    if (b) {
        // vk_caps.c: shaders translated for sbuf_align address the buffer from its address rounded down to it.
        uint64_t lead = vk_caps.sbuf_align ? b->addr & (vk_caps.sbuf_align - 1) : 0;
        int direct_ubo;
        int direct = ssbo_slot(r, st, &direct_ubo);
        int ordinary = !written && !r->ptr && !direct_ubo && st != NVN_STAGE_CS && direct >= 0 && direct < 16 &&
            b->size && b->size <= UINT64_MAX - lead;
        uint32_t member = ordinary ? (uint32_t)(st * 32 + direct) : UINT32_MAX;
        if (bind_range(ex, b->addr - lead, b->size ? b->size + lead : 0, align, max, ubo ? VK_MUSE_UBO : VK_MUSE_SSBO,
                       written, member, REGULAR_DEVICE_READONLY_STORAGE, &bi)) {
            pool_domain_note_storage(ex, r, b, bi);
            return bi;
        }
        if (b->addr) warn_once(W_SSBO_ALIGN, "storage buffer %#llx is not backed or not aligned: a zero buffer is bound",
                               (unsigned long long)b->addr);
    } else {
        warn_once(W_SSBO_SLOT, "a storage buffer whose address is at c%d+%#x (stage %d) is not replayed: a zero buffer is bound",
                  r->cbuf_slot, r->handle * 4, st);
        static int logged;   // diagnosis: what c1 of an NVN2 compute program is (its control section's c1 range, the
        const uint8_t *ctl, *code;   // uniform slots the game bound)
        uint32_t len;
        if (logged < 4 && r->cbuf_slot == 1 && ex->prog && find_stage(ex->dc, ex->prog, st, &ctl, &code, &len)) {
            uint32_t c1s, c1e, size;
            memcpy(&size, ctl + 0x38, 4), memcpy(&c1s, ctl + 0x40, 4), memcpy(&c1e, ctl + 0x44, 4);
            char line[512];
            int o = snprintf(line, sizeof line, "vk: c1 storage address, prog %llu: code %#x, c1 [%#x, %#x), len %#x; c1 words:",
                             (unsigned long long)ex->prog->serial, size, c1s, c1e, len);
            for (uint32_t k = 0; k < 4 && c1s + 4 * k + 4 <= len; k++) {
                uint32_t wv;
                memcpy(&wv, code + c1s + 4 * k, 4);
                o += snprintf(line + o, sizeof line - o, " %08x", wv);
            }
            for (int k = 0; k < 6 && o < (int)sizeof line - 40; k++)
                if (ex->ubo[st][k].addr)
                    o += snprintf(line + o, sizeof line - o, " ubo%d=%#llx+%#x", k + 3, (unsigned long long)ex->ubo[st][k].addr,
                                  (unsigned)ex->ubo[st][k].size);
            rt_log("%s", line);
            logged++;
        }
    }
    // A shader that writes it gets the sink: the zero buffer also stands in for missing vertex buffers and read-only
    // storage, and words written into it came back as garbage loop counts (a GPU hang at the first gameplay frame).
    if (written && Z.sink) return (VkDescriptorBufferInfo){Z.sink, 0, max < ZERO_BYTES ? max : ZERO_BYTES};
    return zero_info(max);
}

// ---- feedback loops (maxwell.md 1.9, vk.h VkCtx.feedback)
// NX2navi's G-buffer and terrain shaders sample targets of the pass that renders them, at their own pixel, after earlier
// draws of the pass wrote them (albedo, normals, R32F linear depth). Maxwell reads see those writes; in Vulkan the read
// is undefined without a barrier, and on the RX 9070 it showed as dark screen-aligned blocks on the island ground
// and hid Tulin's sage spirit. Before a draw whose fragment shader samples an attachment of
// the open pass that a draw or clear of the pass wrote since the pass began or the last barrier:
// - VK_FEEDBACK_LAYOUT: the image is learned (VkTexImage.fb_learned; it has the feedback usage since its creation), the
//   pass restarts once with it in ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT, and from then on its passes attach it in that
//   layout, its descriptors carry that layout, the draws that sample it use a pipeline with the feedback flag
//   (VkPipeState.feedback) and a by-region barrier precedes such a draw.
// - VK_FEEDBACK_RESTART: the pass ends and restarts behind the full barrier (vk_exec_pass_begin).
static int in_fbl(const VkExec *ex, VkImage img) {
    for (int i = 0; i < ex->nfbl; i++)
        if (ex->fbl_img[i] == img) return 1;
    return 0;
}

// The image and the levels [l0, l1) and layers [a0, a1) a texture's view covers.
typedef struct { VkImage image; uint32_t l0, l1, a0, a1; } SubRange;

static SubRange sub_of(const VkTexImage *img, const view_t *v, int hv) {
    SubRange r = {img->image, 0, img->levels, 0, img->layers};
    if (hv && v->set_levels) r.l0 = v->base_level, r.l1 = v->base_level + (v->nlevels ? v->nlevels : img->levels);
    if (hv && v->set_layers) r.a0 = v->min_layer, r.a1 = v->min_layer + (v->nlayers ? v->nlayers : img->layers);
    return r;
}

// Attachment slots of the open pass (bit 8 depth) whose subresource r covers.
static uint32_t attached_as(const VkExec *ex, const SubRange *r) {
    uint32_t m = 0;
    if (!r->image) return 0;
    for (uint32_t i = 0; i < 9; i++) {
        const VkExecTarget *t = i < 8 ? &ex->color[i] : &ex->depth;
        if ((i < 8 && i >= ex->pass_ncolor) || t->image != r->image) continue;
        if (t->level < r->l0 || t->level >= r->l1) continue;
        if (!t->is3d && (t->base_layer + t->layers <= r->a0 || t->base_layer >= r->a1)) continue;
        m |= 1u << i;
    }
    return m;
}

// Knobs the draw and dispatch paths test on every call, read once: each cfg lookup walks the settings table
// (cfg.c raw_get), about 0.2 ms a frame of replay in Kokiri Forest when they ran per draw.
static int knob_log_mesh(void) {   // NX2NAVI_LOG_MESH=1: the first mesh draws' state
    static int on = -1;
    if (on < 0) on = rt_knob("LOG_MESH", "0");
    return on;
}
static int knob_tm_dispatch(void) {   // NX2NAVI_TM_DISPATCH: the scene upscaler stand-in's mode
    static int on = -1;
    if (on < 0) on = rt_knob("TM_DISPATCH", "1");
    return on;
}
static int knob_log_cs_binds(void) {   // NX2NAVI_LOG_CS_BINDS set: the compute bindings of each program's first dispatch
    static int on = -1;
    if (on < 0) on = cfg_get("NX2NAVI_LOG_CS_BINDS") != NULL;
    return on;
}

// NX2NAVI_TEX_MEMO (tex_info, feedback_scan): 0 off, 1 on, 2 (=check) computes every hit again and stops on a difference.
static int td_mode(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_value("NX2NAVI_TEX_MEMO");
        on = !strcmp(e, "check") ? 2 : strcmp(e, "0") != 0;
    }
    return on;
}

// The subresource a texture handle samples, per handle, kept while its slot resolves the same (slot_still): a draw's
// texture bindings change the whole-scan memo below, but the handles they bind were mostly looked up before, in this
// pass or an earlier one. Direct-mapped.
#define FM_N 8192
typedef struct { uint64_t h, tok, authority; uint32_t gen; uint16_t type; SubRange r; uint8_t cpu_disjoint; } FmEnt;   // DrawCtx.fm: one table per recording thread
static int binding_image_current(uint64_t handle, VkImage image) {
    if (!handle) return !image;
    vk_texture_lock();
    int current = vk_texture_binding_current_locked(NVN_HANDLE_TEX(handle), image);
    vk_texture_unlock();
    return current;
}

#include "direct_native_draw.inc"

static int cpu_sample_retry_active(const VkExec *ex) {
    const DrawCtx *draw = ex->dc;
    return draw->cpu_sample_retry && draw->cpu_sample_count &&
        !rc_registry_position_compare(draw->cpu_samples[0].read.position, vk_exec_resource_position());
}

static CpuDrawSample *cpu_sample_retry_input(const VkExec *ex, uint64_t handle, uint16_t type,
                                            int stage, int slot, int separate, const VkPipeBinding *binding) {
    DrawCtx *draw = ex->dc;
    if (!cpu_sample_retry_active(ex)) return NULL;
    for (uint32_t i = 0; i < draw->cpu_sample_count; i++) {
        CpuDrawSample *sample = &draw->cpu_samples[i];
        if (sample->handle != handle || sample->type != type || sample->stage != stage ||
            sample->slot != slot || sample->separate != separate) continue;
        if (binding && (sample->binding != binding->binding || sample->set != binding->set)) continue;
        return sample;
    }
    return NULL;
}

static int ordered_feedback_matches(const VkExec *ex, const OrderedFeedback *proof) {
    return proof->effect && proof->effect == effect_current && ex->in_pass && proof->command == ex->cb &&
        ex->pass_serial == proof->pass && !rc_registry_position_compare(proof->at, vk_exec_resource_position());
}

static int ordered_feedback_select_locked(const VkExec *ex, int slot, uint64_t handle, uint16_t type) {
    OrderedFeedback *proof = &ex->dc->ordered_feedback;
    if (!ordered_feedback_matches(ex, proof))
        return vk_cpu_sample_feedback_disjoint_locked(NVN_HANDLE_TEX(handle), type, ex);
    const unsigned index = (unsigned)slot & (ORDERED_FEEDBACK_SLOTS - 1u);
    OrderedFeedbackMember *member = &proof->members[index];
    const int disjoint = vk_cpu_sample_feedback_select_locked(NVN_HANDLE_TEX(handle), type, ex, &member->selection);
    proof->members_seen &= ~(1u << index);
    if (disjoint) {
        member->handle = handle;
        member->slot = slot;
        proof->members_seen |= 1u << index;
    }
    return disjoint;
}

static int ordered_feedback_reuse_locked(const VkExec *ex, int slot, uint64_t handle, uint16_t type,
                                          VkCpuSampleSelection *out) {
    OrderedFeedback *proof = &ex->dc->ordered_feedback;
    const unsigned index = (unsigned)slot & (ORDERED_FEEDBACK_SLOTS - 1u);
    if (!(proof->members_seen & 1u << index) || !ordered_feedback_matches(ex, proof)) return 0;
    const OrderedFeedbackMember *member = &proof->members[index];
    if (member->handle != handle || member->slot != slot ||
        !vk_cpu_sample_feedback_reuse_locked(NVN_HANDLE_TEX(handle), type, ex, &member->selection)) return 0;
    proof->reused = 1;
    if (out) *out = member->selection;
    return 1;
}

static void ordered_feedback_begin(VkExec *ex, const GfxShader *fs) {
    OrderedFeedback *proof = &ex->dc->ordered_feedback;
    proof->members_seen = 0;
    proof->reused = 0;
    proof->effect = NULL;
    const EffectDeclaration *effect = effect_for_program(ex);
    if (!effect || (effect->opcode != OP_DRAW && effect->opcode != OP_DRAW_IDX) ||
        !fs || effect->shader[NVN_STAGE_FS] != fs || effect->opaque_reasons || effect->image_count ||
        effect->companion_writes || cpu_sample_retry_active(ex) || ex->tonemap_extent.width ||
        vk_dlaa_swap_img || !ex->in_pass || !ex->target_binding_mask) return;
    const RcRegistryPosition at = vk_exec_resource_position();
    if (!rc_registry_position_valid(at) || at.scene != effect->position.scene ||
        at.ordinal + 1 != effect->position.ordinal) return;
    proof->effect = effect;
    proof->command = ex->cb;
    proof->at = at;
    proof->pass = ex->pass_serial;
}

static int feedback_bindings_current(const VkExec *ex, const GfxShader *fs) {
    if (cpu_sample_retry_active(ex)) return 0;
    const GfxShaderRes *resources;
    int n = gfx_shader_resources(fs, GFX_RES_TEX, &resources), current = 1;
    const FmEnt *memo = ex->dc->fm;
    if (!memo) return 0;
    vk_texture_lock();
    for (int i = 0; current && i < n; i++) {
        const GfxShaderRes *r = &resources[i];
        if (r->pool || r->slot < 0 || r->slot >= 128) continue;
        int count = r->count ? r->count : 1;
        if (count > 128 - r->slot) count = 128 - r->slot;
        for (int k = 0; k < count; k++) {
            uint64_t h = ex->tex[NVN_STAGE_FS][r->slot + k];
            if (!h) continue;
            const FmEnt *entry = &memo[(h * 0x9E3779B97F4A7C15ull) >> 51];
            int cpu_disjoint = ordered_feedback_select_locked(ex, r->slot + k, h, r->type);
            if (cpu_disjoint || entry->cpu_disjoint) {
                current = cpu_disjoint && entry->cpu_disjoint && entry->h == h && entry->type == r->type;
                if (!current) break;
                continue;
            }
            if (entry->h != h || entry->type != r->type || !vk_texture_binding_current_locked(NVN_HANDLE_TEX(h), entry->r.image)) {
                current = 0;
                break;
            }
        }
    }
    vk_texture_unlock();
    return current;
}

static SubRange sampled_sub(VkExec *ex, uint64_t h, uint16_t type) {   // texture lock held
    view_t v;
    int hv;
    const VkTexImage *img = NULL;
    VkDirectSourceStatus status = direct_source_for(ex, h, type, &img, &v, &hv);
    if (status == VK_DIRECT_SOURCE_DEFERRED) return (SubRange){0};
    if (status == VK_DIRECT_SOURCE_OTHER) img = vk_texture_by_id_locked(NVN_HANDLE_TEX(h), &v, &hv);
    if (img && res_view_type(type) == VK_IMAGE_VIEW_TYPE_3D && img->type == VK_IMAGE_TYPE_2D) {
        // This descriptor samples an independent copy, not the attached source. Its layer is folded into the copy.
        img = vk_texture_flat3d_locked(img, hv && v.set_layers ? v.min_layer : 0, VK_NULL_HANDLE, 1);
        return img ? (SubRange){img->image, 0, img->levels, 0, 1} : (SubRange){0};
    }
    return img ? sub_of(img, &v, hv) : (SubRange){0};
}

// Attachments of the open pass the fragment shader fs samples; kept while the shader, the texture bindings and the
// pass stay the same.
static uint32_t feedback_scan(VkExec *ex, const GfxShader *fs) {
    uint64_t authority = rc_registry_authority_epoch(rc_registry_runtime());
    if (authority && ex->fb_authority == authority && ex->fb_fs == fs && ex->fb_serial == ex->tex_serial &&
        ex->fb_pass == ex->pass_serial && feedback_bindings_current(ex, fs)) return ex->fb_sampled;
    const GfxShaderRes *res;
    int n = gfx_shader_resources(fs, GFX_RES_TEX, &res);
    uint32_t m = 0, gen = vk_texture_slots_gen();   // before any lookup
    int memo = td_mode(), locked = 0;
    FmEnt *fm = ex->dc->fm;
    if (!fm && !(fm = ex->dc->fm = calloc(FM_N, sizeof *fm))) rt_fatal("vk: out of memory (feedback memo)");
    for (int r = 0; r < n; r++) {
        // Only bound slots (0..127) are looked at. The texture and sampler pool arrays (res.pool: 32768 and 4096
        // descriptors, bindless handles) have slot -1: walking them ran up to about 100,000 empty iterations per scan,
        // about 3.6 ms of replay per frame in Kokiri Forest, and read tex[FS][0..127] for them by mistake.
        if (res[r].pool || res[r].slot < 0) continue;
        int count = res[r].count ? res[r].count : 1;
        if (count > 128 - res[r].slot) count = 128 - res[r].slot;
        for (int k = 0; k < count; k++) {
            int slot = res[r].slot + k;
            uint64_t h = ex->tex[NVN_STAGE_FS][slot];
            if (!h) continue;
            FmEnt *f = &fm[(h * 0x9E3779B97F4A7C15ull) >> 51];
            if (vk_cpu_sample_direct_type(res[r].type)) {
                if (!locked) ROUTE_CALL(ROUTE_LOCK, vk_texture_lock()), locked = 1;
                const CpuDrawSample *retained = cpu_sample_retry_input(ex, h, res[r].type,
                    NVN_STAGE_FS, slot, res[r].separate, NULL);
                if (retained || ordered_feedback_select_locked(ex, slot, h, res[r].type)) {
                    // The captured BC image is private, read-only and cannot be a render attachment.
                    if (retained && in_fbl(ex, retained->read.image))
                        rt_fatal("vk: captured converted texture became a feedback attachment");
                    *f = (FmEnt){.h = h, .type = res[r].type, .cpu_disjoint = 1};
                    continue;
                }
            }
            if (!f->cpu_disjoint && authority && f->authority == authority && memo && f->h == h && f->type == res[r].type && slot_still(&f->gen, f->tok, h, gen) &&
                binding_image_current(h, f->r.image)) {
                if (memo == 2) {
                    if (!locked) ROUTE_CALL(ROUTE_LOCK, vk_texture_lock()), locked = 1;
                    SubRange c = sampled_sub(ex, h, res[r].type);
                    if (memcmp(&c, &f->r, sizeof c))
                        rt_fatal("vk_exec: feedback memo of handle %#llx differs from a lookup", (unsigned long long)h);
                }
                m |= attached_as(ex, &f->r);
                continue;
            }
            uint64_t tok = token_of(h);   // before the lookup
            if (!locked) ROUTE_CALL(ROUTE_LOCK, vk_texture_lock()), locked = 1;
            SubRange sr = sampled_sub(ex, h, res[r].type);
            m |= attached_as(ex, &sr);
            if (tok) *f = (typeof(*f)){.h = h, .tok = tok, .authority = authority, .gen = gen, .type = res[r].type, .r = sr};
            else f->h = 0;
        }
    }
    if (locked) vk_texture_unlock();
    ex->fb_authority = authority, ex->fb_fs = fs, ex->fb_serial = ex->tex_serial, ex->fb_pass = ex->pass_serial, ex->fb_sampled = m;
    return m;
}

// Before the pipeline lookup of a draw with fragment shader fs: learns and restarts as the mode says. Returns the
// sampled attachments in the feedback layout (the pipeline's feedback flag and feedback_barrier).
static uint32_t feedback_prepare(VkExec *ex, const GfxShader *fs) {
    int mode = vk_ctx()->feedback;
    if (mode == VK_FEEDBACK_OFF || !fs || !ex->in_pass) return 0;
    ordered_feedback_begin(ex, fs);
    uint32_t m = feedback_scan(ex, fs);
    uint32_t d = m & ex->fb_dirty;
    if (d) vk_exec_frame.fb_draws++;
    if (d & ~(mode == VK_FEEDBACK_LAYOUT ? ex->fbl_mask : 0)) {
        if (mode == VK_FEEDBACK_LAYOUT)
            for (uint32_t i = 0; i < 9; i++) {
                const VkExecTarget *t = i < 8 ? &ex->color[i] : &ex->depth;
                if ((d >> i & 1) && t->img && t->img->fb_usage) ((VkTexImage *)t->img)->fb_learned = 1;
            }
        vk_exec_pass_end(ex);
        vk_exec_pass_begin(ex);   // learned targets now in the feedback layout; the full barrier cleared fb_dirty
        vk_exec_frame.fb_restarts++;
    }
    return mode == VK_FEEDBACK_LAYOUT ? m & ex->fbl_mask : 0;
}

// By-region barrier inside the pass: earlier attachment writes become visible to this draw's fragment shader reads.
static void feedback_barrier(VkExec *ex) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                                           VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                           .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                           .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
                           .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(ex->cb, &di);
    ex->recorded++;
    ex->fb_dirty = 0;
    vk_exec_frame.fb_barriers++;
}

// Write after read inside the open pass: the GPU orders attachment writes after earlier attachment writes, not after
// earlier draws' texture reads of the same image (feedback layout), so a draw or clear writing a target an earlier
// draw of the pass sampled could land before those reads finish and they read the new value (a band of the picture
// a frame out: the fog's flat colour, a dark shadow band). A by-region barrier from fragment shader reads to
// attachment writes orders them; written: the attachments about to be written (bit i colour i, bit 8 depth).
void vk_exec_feedback_war(VkExec *ex, uint32_t written) {
    if (!(written & ex->fb_read)) return;
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                           .srcAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                                           VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                           .dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
                           .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(ex->cb, &di);
    ex->recorded++;
    ex->fb_read = 0;
    vk_exec_frame.fb_war_barriers++;
}

// The attachments the draw with state s writes: colour targets with a nonzero effective write mask, depth with depth
// writes or the stencil test on.
static uint32_t feedback_writes(const VkExec *ex, const VkPipeState *s) {
    uint32_t w = ex->depth.image && ((s->ds.dt && s->ds.dw) || s->ds.st) ? 0x100u : 0;
    for (uint32_t i = 0; i < ex->pass_ncolor; i++)
        if (ex->color[i].image && vk_pipeline_target_wmask(s, (int)i)) w |= 1u << i;
    return w;
}

#include "depth_alias_observer.inc"

// Marks the attachments the draw with state s writes, after ordering them behind earlier draws' reads of them
// (vk_exec_feedback_war); sampled: what this draw itself samples in the feedback layout, which a later write must wait
// for in turn (a draw reading and writing one target is the game's own feedback loop, ordered by region as it is).
static void feedback_written(VkExec *ex, uint32_t w, uint32_t sampled) {
    if (vk_ctx()->feedback == VK_FEEDBACK_OFF) return;
    vk_exec_feedback_war(ex, w);
    ex->fb_dirty |= w;
    ex->fb_read |= sampled;
}

static int tex_info_full(VkExec *ex, const GfxShaderRes *r, uint64_t h, int storage, int separate,
                         VkDescriptorImageInfo *out, VkImage *image, int demanded);

static _Thread_local int twin_dispatch;

// Ordinary sampled images use an explicit readiness boundary. Storage writes and reconstruction substitutions
// retain their ordered path; querying a ready CPU image neither allocates nor uploads it.
static const VkTexImage *sampled_resource(VkExec *ex, const GfxShaderRes *r, uint64_t h, int storage,
                                         view_t *view, int *has_view) {
    int id = (int)(h & 0xfffff);
    if (storage || vk_dlaa_swap_img || twin_dispatch || ex->dc->mo_ovr_on)
        return vk_texture_by_id_locked(id, view, has_view);
    if (!r->exact) {
        VkTextureSample sample = {0};
        VkTextureSampleStatus status = vk_texture_sample_query_locked(id, &sample);
        if (status == VK_TEXTURE_SAMPLE_PREPARE) status = vk_texture_sample_prepare_locked(id, &sample);
        if (status == VK_TEXTURE_SAMPLE_READY) {
            vk_texture_sample_use_locked(&sample);
            if (view) *view = sample.view;
            if (has_view) *has_view = sample.has_view;
            return sample.image;
        }
        if (status != VK_TEXTURE_SAMPLE_FALLBACK) return NULL;
    }
    if (ex->dc->regular_graphics) {
        const VkTexImage *native = NULL;
        VkDirectSourceStatus status = direct_source_for(ex, h, r->type, &native, view, has_view);
        if (status != VK_DIRECT_SOURCE_OTHER) return native;
    }
    return vk_texture_by_id_locked(id, view, has_view);
}

// Sampled-texture descriptors per (handle, resource type, separate), kept while nothing they derive from changed: the
// slot's resolution and texture entry (slot_still) and the samplers (vk_sampler_gen); the layout is set again on every
// hit from the images in the feedback layout (in_fbl of the image kept with it). The first binding of a slot in a submission (vk_texture_epoch) still makes the slot lookup
// for its storage check; a re-upload writes the same image, so the descriptor stays. Draws bind the same textures
// thousands of times a frame (15,000 lookups a frame in the monsters fight); a hit skips the slot lookup, the view key
// with its hash probe and the sampler lookup. Storage images, which note their binding per submission, are
// not kept. Direct-mapped; texture lock held. NX2NAVI_TEX_MEMO=0 turns it off; =check computes every hit again and stops
// on a difference.
#define TD_N 8192
static struct {
    uint64_t h, tok, authority;
    uint32_t gen, epoch, sgen;
    uint16_t type;
    uint8_t separate, valid;
    uint8_t reduced;   // the image was made without its top levels and the resource did not mind (GfxShaderRes.exact)
    VkImage image;
    VkDescriptorImageInfo out;
} TD[TD_N];

static void tex_info_lookup(VkExec *ex, const GfxShaderRes *r, uint64_t h, int storage, int separate,
                            VkDescriptorImageInfo *out, VkImage *img_out) {
    int td_on = td_mode();
    VkImage image = VK_NULL_HANDLE;
    if (!h || storage || !td_on) {
        tex_info_full(ex, r, h, storage, separate, out, &image, 1);
        if (img_out) *img_out = image;
        return;
    }
    uint32_t gen = vk_texture_slots_gen(), ep = vk_texture_epoch(), sg = vk_sampler_gen();   // before any lookup
    uint64_t authority = rc_registry_authority_epoch(rc_registry_runtime());
    typeof(TD[0]) *m = &TD[(h * 0x9E3779B97F4A7C15ull ^ (uint64_t)r->type << 7 ^ (uint64_t)separate) >> 51];
    if (authority && m->authority == authority && m->valid && m->h == h && m->type == r->type && m->separate == separate && m->sgen == sg &&
        !(m->reduced && r->exact) && slot_still(&m->gen, m->tok, h, gen)) {
        int incomplete = vk_texture_deferred();
        if (m->epoch != ep || !vk_texture_binding_current_locked(NVN_HANDLE_TEX(h), m->image)) {
            // Declarations can precede all workers. An unchanged global epoch does not prove that this read
            // remains before the source's next logical writer.
            const VkTexImage *fresh = sampled_resource(ex, r, h, storage, NULL, NULL);
            incomplete = vk_texture_deferred();
            if (incomplete) m->valid = 0;
            else {
                // The storage check can take back or replace the entry. Its old descriptor is reusable only if
                // that check preserved the slot token; an incomplete check must be retried in stream order.
                if (!fresh || fresh->image != m->image || !slot_still(&m->gen, m->tok, h, vk_texture_slots_gen())) goto resolve;
                m->epoch = ep;
            }
        }
        *out = m->out;
        out->imageLayout = m->image && ex->nfbl && in_fbl(ex, m->image) ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT
                                                                          : VK_IMAGE_LAYOUT_GENERAL;
        if (img_out) *img_out = m->image;
        if (!incomplete) direct_native_selected_locked(ex, h, m->image, out->imageView);
        if (td_on == 2 && !incomplete) {
            VkDescriptorImageInfo full;
            tex_info_full(ex, r, h, storage, separate, &full, &image, 1);
            if (vk_texture_deferred()) m->valid = 0;
            else if (full.sampler != out->sampler || full.imageView != out->imageView || full.imageLayout != out->imageLayout)
                rt_fatal("vk_exec: texture descriptor memo of handle %#llx type %#x differs from a lookup",
                         (unsigned long long)h, r->type);
        }
        return;
    }
resolve:;
    uint64_t tok = token_of(h);   // before the lookup
    int reduced = tex_info_full(ex, r, h, storage, separate, out, &image, 1);
    // a lookup that made the texture whole again changed the slot's resolution after the stamps above were read: the
    // entry never matches, and the next binding fills it
    *m = (typeof(*m)){.h = h, .tok = tok, .authority = authority, .gen = gen, .epoch = ep, .sgen = sg, .type = r->type,
                      .separate = (uint8_t)separate, .valid = (uint8_t)!vk_texture_deferred(),
                      .reduced = (uint8_t)reduced, .image = image, .out = *out};
    if (img_out) *img_out = image;
}

// Returns whether the image bound was made without its top mip levels (texture detail, VkTexImage.skip).
static int tex_info_full(VkExec *ex, const GfxShaderRes *r, uint64_t h, int storage, int separate,
                         VkDescriptorImageInfo *out, VkImage *image, int demanded) {
    int ms = (r->type & 0x200) != 0, reduced = 0;
    *image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler samp = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL;
    if (h) {
        view_t v;
        int hv;
        const VkTexImage *img = demanded ? sampled_resource(ex, r, h, storage, &v, &hv)
            : vk_texture_by_id_locked((int)(h & 0xfffff), &v, &hv);
        // A shader that reads this binding's texels by position, or asks for its size, needs every level of the
        // texture where the game put it (gfx_shader.c reflect_exact): one made without its top levels is made again.
        if (img && img->skip && r->exact) img = vk_texture_exact_by_id_locked((int)(h & 0xfffff), &v, &hv);
        if (img && storage && (r->flags & 4)) img = vk_texture_writable_locked(img);
        reduced = img && img->skip;
        if (img) view = get_view_actual(ex, img, &v, hv, r->type, storage, image, demanded || flat3d_pool_consuming);
        if (demanded && !storage) direct_native_selected_locked(ex, h, *image, view);
        if (img && demanded && !storage && ex->in_pass && !vk_dlaa_swap_img && vk_cpu_sample_direct_type(r->type))
            vk_cpu_sample_note_converted_locked(NVN_HANDLE_TEX(h), img, *image, view, res_view_type(r->type), hv ? &v : NULL);
        if (*image && !storage && ex->nfbl && in_fbl(ex, *image)) layout = VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT;
        if (!storage && !separate) {
            // A depth texture sampled without a compare reads one texel on the Switch, whatever the sampler's filter:
            // blending neighbouring depths puts reconstructed positions in mid-air at object edges (shadow masks).
            int sid = (int)(h >> 20 & 0xfff);
            int point = img && (img->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && !(r->type & 0x400) &&
                        vk_exec_view_aspect(img, &v, hv) != VK_IMAGE_ASPECT_STENCIL_BIT;
            samp = point ? vk_sampler_point_by_id_locked(sid)
                 : r->type & 0x400 ? vk_sampler_compare_by_id_locked(sid)
                 : reduced ? vk_sampler_detail_by_id_locked(sid, img->skip) : vk_sampler_by_id_locked(sid);
        }
    }
    if (!view) {
        // The descriptor below holds a stand-in, not the unsuccessfully viewed source image. Keep the publication
        // and reuse identity aligned with what is actually bound. Slot/mapping changes still retry its resolution.
        *image = VK_NULL_HANDLE;
        reduced = 0;
        layout = VK_IMAGE_LAYOUT_GENERAL;
        int di = dummy_index(res_view_type(r->type), ms);
        view = storage ? storage_dummy(di, r->format) : Z.img[di].view;
    }
    if (!samp) samp = r->type & 0x400 ? Z.samp_shadow : Z.samp;
    *out = (VkDescriptorImageInfo){separate || storage ? VK_NULL_HANDLE : samp, view, layout};
    return reduced;
}

// ---- texture and sampler pools (bindless)
// Shaders that take texture handles from memory (TEX.B and kin) index the whole texture pool: the translator declares
// arrays of VK_POOL_TEX images and VK_POOL_SAMP samplers (index =
// handle & 0xfffff and handle >> 20), which vk_pipeline.c spirv_pool_rebind moves to set 2, one image binding per view
// kind (vk.h). One set serves every such pipeline: entry id of binding k holds texture slot id viewed as kind k (a
// stand-in when the slot is empty or cannot be viewed so), entry id of binding VK_POOL_KINDS sampler slot id. pool_sync
// rewrites the entries whose slot changed (vk_texture_slot_token) and fills the kinds a new pipeline asked for; with
// update-after-bind (descriptorIndexing) a write never invalidates a command buffer being recorded. Each submit's first
// sync also looks every registered slot up once, the freshness check a bound texture gets (vk_texture_by_id_locked).
// The set is one of a ring of POOL_SETS, one per submission: on the Switch the GPU reads the pool as it goes, but it
// runs a submission right after nvnQueueSubmitCommands, so what it reads is the pool as of about the submit. Here the
// GPU runs a submission several milliseconds later, and Ocarina registers slots for its next submission right after
// submitting: with one set, an in-flight submission sampled a texture registered for the next one, the lit materials
// of distant characters read the wrong texture as their light or probe data, wrote NaN and bloom spread it (white
// dialogue frames, a fifth of them; none once each submission waited for its GPU work, NX2NAVI_SUBMIT_FINISH). A
// submission's first pool_sync takes the next set (pool_take_set), waits for the GPU only if that set's last
// submission is still running, and brings it up to date from the change log (every entry written since the set was
// last current; the per-entry last change when that segment of the log has wrapped). Writes within a submission
// go to its own set at once, until a
// part of the submission goes to the queue early (vk_exec.c maybe_split): that part may read any entry of the set, so
// the set is sealed (vk_exec_pool_split) and the next sync takes the following set as if a new submission began.
// Writing into it instead updated descriptors a pending command buffer reads, which Vulkan does not allow: the part
// sampled textures registered after it went, and on RADV a texture whose memory was mapped after the part's submit is
// absent from that submit's page tables, a GPU page fault on the 128x128 probe pass of Kokiri Forest's first frame
// (RADV's radv_wait_for_vm_map_updates hid it, as did NX2NAVI_SPLIT_DRAWS=0).
volatile uint32_t vk_pool_kinds_used;
// Per texture slot, what pool_fill keeps between refills: the descriptor hash of the registration it was read under,
// and the lookup memo stamp its entries were last written from (0: none) with the kinds that write covered.
typedef struct { uint64_t kh; uint32_t kreg, stamp, fmask; } PoolSlot;
#define POOL_SETS 32   // publication_updates has one bit per regular or overflow set
enum { NAMED_DIRECT_SPARES = 4, NAMED_DIRECT_IDLE = 120, NAMED_DIRECT_RETRY = 60 };
#define NAMED_DIRECT_HOST_BYTES (12ull * 1024 * 1024)
#define POOL_REPAIR_WORDS ((VK_POOL_KINDS * VK_POOL_TEX + 63) / 64)
enum { POOL_REBUILD_RETIRED = 1, POOL_REBUILD_NEW = 2 };
#define POOL_LOG (1u << 20)   // entries of the change log: binding * VK_POOL_TEX + id, one per write
static struct {
    VkDescriptorSetLayout layout, empty;
    VkDescriptorPool dpool;
    VkDescriptorSet set;               // the current submission's (sets[cur])
    VkDescriptorSet sets[POOL_SETS];
    VkDescriptorPool overflow[POOL_SETS];
    RcBudgetTicket direct_charge[POOL_SETS];
    uint64_t direct_idle[POOL_SETS], direct_retry;
    uint64_t direct_admits, direct_refused, direct_used;
    uint32_t direct_mask, direct_bank_limit;
    TextureImagePublication *publication[POOL_SETS];
    uint8_t set_rebuild[POOL_SETS];
    uint64_t *set_repair[POOL_SETS];  // retired entries not yet overwritten in this dormant set
    uint32_t publication_updates;      // owners with descriptor writes queued for pool_flush
    int wanted_reconcile;              // pressure retired a cached manifest; revalidate wanted raw handles
    uint64_t set_fence[POOL_SETS];     // the timeline value of the last submission that bound it
    uint64_t set_synced[POOL_SETS];    // the change-log position up to which it holds every write
    int nsets, regular_sets, cur, all;               // all: the first fill, written to every set
    uint64_t cur_fence;                // the submission sets[cur] serves
    uint64_t completed_generation;     // advanced only after refresh, catch-up and flush finish
    uint64_t authority;                // compatibility guard until all pool slots hold per-resource authority captures
    int publication_exhausted;         // generation wrap disables group reuse rather than permitting an ABA match
    uint32_t *log;                     // POOL_LOG entries
    uint64_t logn;                     // writes so far
    uint64_t unjournaled_images;      // First fills can broadcast typed images without appending the journal.
    uint64_t *last;                    // per entry: one-based newest logical write, zero for an initial/default value
    uint64_t switches, waits, catchup, written, rewrites, catch_ns, sync_ns, n_slots, n_refill, n_fresh;
    uint64_t descriptor_prefixes;
    uint32_t overflow_high, held_high;
    uint64_t n_walk[2], walk_visit[2], walk_refill[2], walk_ns[2];   // dirty walks: at a submission's start, within one
    uint64_t n_visit;                  // slots the dirty walks looked at
    uint64_t n_gwalk, n_gskip, n_gskip_slots, n_grep;   // POOL_GROUP: groups walked, left alone and their slots, first
                                       // members looked up for the memo
    uint64_t n_gchk_writes, n_gchk_groups;   // POOL_GROUP_CHECK: writes the groups left alone got all the same, and in how many
    uint64_t n_gchk_pending, n_gchk_bad;     // of members registered since their last fill (not counted above); this group's
    uint64_t n_gnouni, n_gchanged;     // groups walked member by member: not known to hold one resolution, first member changed
    int gmode;                         // pool_group() as of the last sync
    uint64_t n_by_reg, n_by_addr;      // refills whose token changed by a registration, by an address generation only
    uint64_t full_ns, n_full;          // the walks over every slot (a submission's first sync) and their time
    uint64_t ep_ns, n_ep, n_ep_ent;    // POOL_FAST: a submission's freshness check of the noted entries instead
    uint64_t unres_ns, n_unres_walks;  // of it: the walks over the slots without an entry
    uint32_t unres_mg;                 // mem_map_gen of the last such walk
    int unres_more;                    // it left a lookup for the creation budget: the next submission walks again
    PoolSlot *ps;                      // [id]
    uint8_t *unres_on;                 // [id]: its last fill resolved to no entry (POOL_FAST: retried each submission)
    uint8_t *unres_in;                 // [id]: the slot is in unres (once: pool_unres never lists it a second time)
    int *unres, nunres, cunres;        // those slots (some may have left: unres_on clear, dropped by the next walk)
    uint32_t *ent;                     // [id]: the entry its last fill resolved to, held there (pool_hold); 0: none
    uint64_t dirty_pos;                // vk_texture_dirty_slots_locked position (0: the next sync walks every slot)
    int ready, uab, sealed;            // sealed: a part of the current submission already reads sets[cur]
    uint32_t kinds, gen, epoch, sgen;
    int retry;                         // the last sync left slots to the creation budget
    uint64_t frame, frame_ns;          // the frame of the last sync, and the sync time spent in it (pool_create_ns)
    uint64_t n_frame_stops, n_defer_skips;   // syncs that created nothing for the frame's time, lookups they skipped
    uint64_t *tok;                     // per texture slot: vk_texture_slot_token it was filled under (0: stand-ins)
    VkImage *image;                    // exact image identity accompanying each wanted descriptor view
    VkImageView *view;                 // [kind * VK_POOL_TEX + id]: what the entry holds
    uint64_t writes;
    // pool marks (vk_exec_pool_marks): the device buffer the marked shaders write, read-back copies in a ring
    VkBuffer marks;
    VmaAllocation marks_alloc;
    struct { VkBuffer buf; VmaAllocation alloc; const uint32_t *p; uint64_t fence; int named; } rb[4];
    int marks_named;
    uint32_t named_mark_allocations;
    int rb_head, rb_n, marks_ready;
    uint32_t marks_since;              // submissions that recorded work since the last copy
} PL;

#include "vk_sampler_pool_observer_draw.inc"
#include "vk_sampler_publication_draw.inc"
#include "vk_pool_image_domain_observer.h"

int vk_pool_image_domain_observer_on(void) {
    static int enabled;
    int result = __atomic_load_n(&enabled, __ATOMIC_RELAXED);
    if (!result) {
        result = 1 + (rt_knob("POOL_IMAGE_DOMAIN_OBS", "0") == 1);
        __atomic_store_n(&enabled, result, __ATOMIC_RELAXED);
    }
    return result == 2;
}
#include "vk_pool_image_domain_observer.inc"

static void pool_marks_make(void);
static void pool_mark_set(VkDescriptorSet set);

static VkResult pool_alloc_sets(VkDescriptorSetLayout layout, int count, int marks,
                                VkDescriptorPool *pool, VkDescriptorSet *sets) {
    VkDevice device = vk_ctx()->device;
    VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_POOL_KINDS * VK_POOL_TEX * (uint32_t)count},
        {VK_DESCRIPTOR_TYPE_SAMPLER, VK_POOL_SAMP * (uint32_t)count},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, (uint32_t)count},
    };
    VkDescriptorPoolCreateInfo create = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = PL.uab ? VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT : 0,
        .maxSets = (uint32_t)count, .poolSizeCount = marks ? 3u : 2u, .pPoolSizes = sizes};
    VkResult result = vkCreateDescriptorPool(device, &create, NULL, pool);
    if (result != VK_SUCCESS) return result;
    VkDescriptorSetLayout layouts[VK_POOL_SETS];
    for (int i = 0; i < count; i++) layouts[i] = layout;
    VkDescriptorSetAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = *pool, .descriptorSetCount = (uint32_t)count, .pSetLayouts = layouts};
    result = vkAllocateDescriptorSets(device, &alloc, sets);
    if (result != VK_SUCCESS) {
        vkDestroyDescriptorPool(device, *pool, NULL);
        *pool = VK_NULL_HANDLE;
    }
    return result;
}

static VkDescriptorSetLayout pool_layout_make(void) {
    VkCtx *c = vk_ctx();
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
    vkGetPhysicalDeviceFeatures2(c->phys, &f2);   // create_device enables every supported feature
    PL.uab = f12.descriptorBindingSampledImageUpdateAfterBind && f12.descriptorBindingPartiallyBound &&
             f12.descriptorBindingUpdateUnusedWhilePending;
    int marks = vk_pool_marks_enabled();
    if (PL.uab) {
        VkPhysicalDeviceDescriptorIndexingProperties indexing = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES};
        VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &indexing};
        vkGetPhysicalDeviceProperties2(c->phys, &props);
        // Leave the small indirection heap's production descriptor allocation available independently.
        const uint32_t alternate = 2 * VK_POOL_TEX + VK_POOL_SAMP + 3;
        const uint32_t all = indexing.maxUpdateAfterBindDescriptorsInAllPools;
        if (all > alternate)
            PL.direct_bank_limit = (all - alternate) / (VK_POOL_KINDS * VK_POOL_TEX + VK_POOL_SAMP + (uint32_t)marks);
    }
    uint32_t nb = VK_POOL_KINDS + 1 + (marks ? 1u : 0u);   // the marks buffer at VK_POOL_MARK_BINDING, last
    VkDescriptorSetLayoutBinding b[VK_POOL_KINDS + 2];
    VkDescriptorBindingFlags fl[VK_POOL_KINDS + 2];
    VkDescriptorBindingFlags f = (f12.descriptorBindingPartiallyBound ? VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT : 0) |
        (PL.uab ? VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT : 0);
    for (uint32_t k = 0; k <= VK_POOL_KINDS; k++) {
        b[k] = (VkDescriptorSetLayoutBinding){k, k < VK_POOL_KINDS ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER,
                                              k < VK_POOL_KINDS ? VK_POOL_TEX : VK_POOL_SAMP, VK_SHADER_STAGE_ALL, NULL};
        fl[k] = f;
    }
    if (marks) {   // written once, before any set is bound: no update-after-bind
        b[VK_POOL_MARK_BINDING] = (VkDescriptorSetLayoutBinding){VK_POOL_MARK_BINDING, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                                                 VK_SHADER_STAGE_ALL, NULL};
        fl[VK_POOL_MARK_BINDING] = 0;
    }
    VkDescriptorSetLayoutBindingFlagsCreateInfo bf = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
                                                      .bindingCount = nb, .pBindingFlags = fl};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .pNext = &bf,
                                          .flags = PL.uab ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT : 0,
                                          .bindingCount = nb, .pBindings = b};
    VkDescriptorSetLayout l;
    if (vkCreateDescriptorSetLayout(c->device, &li, NULL, &l) != VK_SUCCESS) rt_fatal("vk: the texture pool layout failed");
    // The regular ring is allocated up front. Additional tables are attempted only when the live scene itself
    // holds every regular table and no older disposition can free one.
    for (int n = VK_POOL_SETS; n >= 1 && !PL.nsets; n--)
        if (pool_alloc_sets(l, n, marks, &PL.dpool, PL.sets) == VK_SUCCESS) PL.nsets = n;
    PL.regular_sets = PL.nsets;
    if (!PL.nsets) rt_fatal("vk: the texture pool set failed");
    if (marks) pool_marks_make();
    PL.set = PL.sets[0];
    PL.log = malloc(sizeof *PL.log * POOL_LOG);
    PL.last = calloc((size_t)VK_POOL_KINDS * VK_POOL_TEX, sizeof *PL.last);
    if (!PL.log || !PL.last) rt_fatal("vk: out of memory");
    PL.tok = calloc(VK_POOL_TEX, sizeof *PL.tok);
    PL.view = calloc((size_t)VK_POOL_KINDS * VK_POOL_TEX, sizeof *PL.view);
    PL.image = calloc((size_t)VK_POOL_KINDS * VK_POOL_TEX, sizeof *PL.image);
    PL.ps = calloc(VK_POOL_TEX, sizeof *PL.ps);
    PL.unres_on = calloc(VK_POOL_TEX, 1);
    PL.unres_in = calloc(VK_POOL_TEX, 1);
    PL.ent = calloc(VK_POOL_TEX, sizeof *PL.ent);
    if (!PL.tok || !PL.view || !PL.image || !PL.ps || !PL.unres_on || !PL.unres_in || !PL.ent) rt_fatal("vk: out of memory");
    rt_log("vk: bindless texture pools: %d kinds x %d textures, %d samplers, %s, %d sets (one per submission in turn)%s",
           VK_POOL_KINDS, VK_POOL_TEX, VK_POOL_SAMP,
           PL.uab ? "update after bind" : "no update-after-bind on this GPU (entries written while bound are undefined)", PL.nsets,
           marks ? "; shaders mark the slots they sample (NX2NAVI_TEX_DISUSE)" : "");
    return l;
}

// ---- pool marks (NX2NAVI_TEX_DISUSE; vk_pipeline.c spirv_pool_mark writes them, vk_texture.c "disuse" reads them)
// A device buffer of a uint per texture slot at VK_POOL_MARK_BINDING of every pool set: a marked shader stores 1 into
// the slot of every pool texture it samples. Every MARKS_EVERY submissions that recorded work, the end of the
// submission copies the buffer into a host-visible read-back buffer and clears it; a copy is in the submission that
// signals the timeline value, so once vk_sync_fence_done reaches that value the copy is complete, and a later
// submission hands it to vk_pool_marks_read. Up to MARKS_RB copies may be in flight; with none free, the marks stay
// and the next submission tries. The buffer starts with whatever the memory held: a stray mark only keeps a texture
// one read longer, and vk_texture.c waits for two reads before it evicts by disuse.
#define MARKS_EVERY 4
#define MARKS_RB 4

static void pool_marks_make(void) {
    VkCtx *c = vk_ctx();
    const RcVmaRequest admission = {.producer = RC_BUDGET_BUFFER, .required = 1};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)VK_POOL_TEX * 4,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (resource_core_vma_create_buffer(&admission, c->vma, &bi, &ai, &PL.marks, &PL.marks_alloc, NULL, NULL) != VK_SUCCESS)
        rt_fatal("vk: the texture pool marks buffer failed");
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo hi = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    for (int i = 0; i < MARKS_RB; i++) {
        VmaAllocationInfo info;
        if (resource_core_vma_create_buffer(&admission, c->vma, &bi, &hi, &PL.rb[i].buf, &PL.rb[i].alloc,
                                            &info, NULL) != VK_SUCCESS || !info.pMappedData) {
            pool_marks_release(c);
            rt_fatal("vk: the texture pool marks read-back buffer failed");
        }
        PL.rb[i].p = info.pMappedData;
    }
    for (int i = 0; i < PL.nsets; i++) pool_mark_set(PL.sets[i]);
    if (rt_knob("RESIDUAL_BUDGET_OBS", "0"))
        rt_log("resource-core pool-marks materialized buffers=%d requested_bytes=%llu",
               MARKS_RB + 1, (unsigned long long)bi.size * (MARKS_RB + 1));
    __atomic_store_n(&PL.marks_ready, 1, __ATOMIC_RELEASE);   // the recording thread reads the rest after this
}

static void pool_mark_set(VkDescriptorSet set) {
    if (!PL.marks) return;
    VkDescriptorBufferInfo buffer = {PL.marks, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
        .dstBinding = VK_POOL_MARK_BINDING, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffer};
    vkUpdateDescriptorSets(vk_ctx()->device, 1, &w, 0, NULL);
}

static void pool_marks_release(VkCtx *c) {   // vk_exec_draw_shutdown: a probe ends with the device idle
    if (!PL.marks) return;
    __atomic_store_n(&PL.marks_ready, 0, __ATOMIC_RELEASE);
    resource_core_vma_destroy_buffer(c->vma, PL.marks, PL.marks_alloc);
    for (int i = 0; i < MARKS_RB; i++)
        if (PL.rb[i].buf) resource_core_vma_destroy_buffer(c->vma, PL.rb[i].buf, PL.rb[i].alloc), PL.rb[i].buf = VK_NULL_HANDLE;
    PL.marks = VK_NULL_HANDLE;
    if (rt_knob("RESIDUAL_BUDGET_OBS", "0")) rt_log("resource-core pool-marks destroyed");
}

int vk_exec_draw_prefix_host_barrier(VkExec *ex) {
    if (!__atomic_load_n(&PL.named_mark_allocations, __ATOMIC_ACQUIRE)) return 0;
    const VkMemoryBarrier2 marks = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    const VkDependencyInfo host = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                 .pMemoryBarriers = &marks};
    vkCmdPipelineBarrier2(ex->cb, &host);
    return 1;
}

void vk_exec_pool_marks(VkExec *ex) {
    if (!__atomic_load_n(&PL.marks_ready, __ATOMIC_ACQUIRE)) return;
    VkCtx *c = vk_ctx();
    vk_exec_draw_prefix_host_barrier(ex);
    uint64_t done = vk_sync_fence_done();
    while (PL.rb_n) {   // the copies the GPU completed, in submission order
        int i = (PL.rb_head - PL.rb_n + MARKS_RB) % MARKS_RB;
        if (PL.rb[i].fence > done) break;
        vmaInvalidateAllocation(c->vma, PL.rb[i].alloc, 0, VK_WHOLE_SIZE);
        // A mark reports only a cell number. Mixed named publications cannot attribute it to a
        // later global texture slot for disuse eviction.
        if (!PL.rb[i].named) vk_pool_marks_read(PL.rb[i].p, VK_POOL_TEX);
        PL.rb_n--;
    }
    if (++PL.marks_since < MARKS_EVERY || PL.rb_n == MARKS_RB) return;
    PL.marks_since = 0;
    int i = PL.rb_head;
    PL.rb_head = (PL.rb_head + 1) % MARKS_RB, PL.rb_n++;
    PL.rb[i].fence = ex->fence;
    PL.rb[i].named = __atomic_exchange_n(&PL.marks_named, 0, __ATOMIC_ACQ_REL);
    VkCommandBuffer cb = ex->cb;
    // the shaders' stores before the copy; the copy's read before the clear
    VkMemoryBarrier2 mb[2] = {
        {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
         .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
         .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT}};
    VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = mb};
    vkCmdPipelineBarrier2(cb, &dep);
    VkBufferCopy region = {0, 0, (VkDeviceSize)VK_POOL_TEX * 4};
    vk_gpu_gap_note(VK_GAP_POOL_MARKS, region.size);
    vkCmdCopyBuffer(cb, PL.marks, PL.rb[i].buf, 1, &region);
    mb[0] = (VkMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT};
    vkCmdPipelineBarrier2(cb, &dep);
    vkCmdFillBuffer(cb, PL.marks, 0, VK_WHOLE_SIZE, 0);
    // the clear before later shaders' stores, and the copy visible to the host
    mb[0] = (VkMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                               .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
    mb[1] = (VkMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                               .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                               .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    dep.memoryBarrierCount = 2;
    vkCmdPipelineBarrier2(cb, &dep);
}

static PlatMutex pool_lock_ = PLAT_MUTEX_INIT;

VkDescriptorSetLayout vk_pool_set_layout(void) {
    plat_mutex_lock(&pool_lock_);
    if (!PL.layout) PL.layout = pool_layout_make();
    plat_mutex_unlock(&pool_lock_);
    return PL.layout;
}

VkDescriptorSetLayout vk_empty_set_layout(void) {
    plat_mutex_lock(&pool_lock_);
    if (!PL.empty) {
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        if (vkCreateDescriptorSetLayout(vk_ctx()->device, &li, NULL, &PL.empty) != VK_SUCCESS) rt_fatal("vk: empty set layout failed");
    }
    plat_mutex_unlock(&pool_lock_);
    return PL.empty;
}

// The translator's sampler type (GfxShaderRes.type) of pool kind k.
static uint16_t pool_kind_type(int k) {
    static const uint16_t dim[4] = {1, 3, 4, 5};   // 1D, 2D, 3D, CUBE
    return (uint16_t)(dim[k >> 1 & 3] | (k & 1 ? 0x100 : 0) | (k & 8 ? 0x400 : 0));
}

#define POOL_WBATCH 512
// Texture entries a pool sync may create (images and uploads), the rest at the next sync (NX2NAVI_POOL_CREATE_BUDGET,
// default 16). The sync holds the texture lock throughout, and with 64 streaming in new textures made frames of 20-40 ms
// with the replay and other threads waiting on that lock (24 ms of holds per slow frame in a dense area); 16 brought
// that to 5 ms with no pop-in a player could see. The slots it leaves keep their stand-in until the next sync.
// An area load is not streaming. It leaves thousands of slots at once (4,925 in the load measured below), and at the
// streaming budget they came in over a hundred frames and more: the first seconds out of a load screen showed the
// ground, the walls and the buildings as their black stand-ins. So while a sync leaves NX2NAVI_POOL_LOAD_BACKLOG slots
// or more (default 512; 0: never) the pool is loading: the count budget is off, a frame's refreshes may take
// NX2NAVI_POOL_LOAD_MS (default 50), and the presents of those frames are left out so the picture before the load
// stays up (vk_backend.c frame_hold, vk_exec_pool_loading) until fewer than POOL_LOAD_END slots are left. The load
// screen lasts those few frames longer and the area appears whole.
#define POOL_LOAD_END 64
static volatile int32_t pool_loading;   // replay: a sync left an area load's worth of slots, and they are not made yet
static uint64_t pool_load_made, pool_load_frame0;
int vk_exec_pool_loading(void) { return __atomic_load_n(&pool_loading, __ATOMIC_RELAXED); }
static int pool_load_backlog(void) {
    static int n = -1;
    if (n < 0) n = cfg_int("NX2NAVI_POOL_LOAD_BACKLOG");
    return n;
}

static void pool_note_load(uint32_t retry, uint64_t frame) {
    int backlog = pool_load_backlog();
    if (!pool_loading && backlog > 0 && retry >= (uint32_t)backlog) {
        pool_load_made = (uint64_t)retry, pool_load_frame0 = frame;
        __atomic_store_n(&pool_loading, 1, __ATOMIC_RELEASE);
    } else if (pool_loading && retry < POOL_LOAD_END) {
        __atomic_store_n(&pool_loading, 0, __ATOMIC_RELEASE);
        rt_log("vk: texture pool: an area load of about %llu textures was made in %llu frames (NX2NAVI_POOL_LOAD_BACKLOG)",
               (unsigned long long)pool_load_made, (unsigned long long)(frame - pool_load_frame0 + 1));
    }
}

// Optional texture preparation shares one frame window across both pool projections.
static uint64_t pool_create_ns(void) {
    static int64_t ns = -1, load_ns;
    if (ns < 0) {
        int ms = cfg_int("NX2NAVI_POOL_CREATE_MS"), lms = cfg_int("NX2NAVI_POOL_LOAD_MS");
        load_ns = (int64_t)(lms < 1 ? 1 : lms) * 1000000;
        ns = (int64_t)(ms < 0 ? 0 : ms) * 1000000;
    }
    return (uint64_t)(pool_loading && ns ? load_ns : ns);
}
static uint64_t pool_creation_deadline(void) {
    const uint64_t window = pool_create_ns();
    return window ? kern_now_ns() + (PL.frame_ns < window ? window - PL.frame_ns : 0) : 0;
}

static uint32_t pool_defer[VK_POOL_TEX];   // per slot: 1 + the low bits of the frame a refresh left it in
static VkPoolRetry pool_retry;
static uint64_t pool_ready_generation;
static uint64_t pool_ready_authority;
// Published with pool_ready_generation. Source schedule subscriptions and the topology epoch let unchanged
// bindings span unrelated declaration prefixes. A real producer edge, lost history or closed read position still
// requires member validation; the finite source proof itself never acquires this wider publication permission.
// Unlocked readers bracket these atomic fields with the unchanged nonzero pool_ready_generation. pool_sync
// clears that generation before mutation and publishes a new one afterward; other callers hold pool_mt.
// The sealed no-change path may restore an old generation only because it never edits this receipt.
static struct {uint64_t scene,ordinal,next_scene,next_ordinal,authority,legacy_authority,mapping,protection;uint32_t slots,epoch,samplers,kinds;} pool_order;
static int pool_order_current(void) {
    RWT_REGION(work_order, RWT_REGION_POOL_ORDER);
    RcRegistryPosition p=vk_exec_resource_position();
    RcRegistryPosition origin={__atomic_load_n(&pool_order.scene,__ATOMIC_ACQUIRE),__atomic_load_n(&pool_order.ordinal,__ATOMIC_ACQUIRE)};
    RcRegistryPosition next={__atomic_load_n(&pool_order.next_scene,__ATOMIC_ACQUIRE),__atomic_load_n(&pool_order.next_ordinal,__ATOMIC_ACQUIRE)};
    uint64_t authority=rc_registry_authority_epoch(rc_registry_runtime());
    uint64_t legacy=__atomic_load_n(&pool_order.legacy_authority,__ATOMIC_ACQUIRE);
    return p.scene && p.scene==origin.scene && rc_registry_position_compare(p,origin)>=0 &&
        (!next.scene || rc_registry_position_compare(p,next)<0) && authority &&
        authority==__atomic_load_n(&pool_order.authority,__ATOMIC_ACQUIRE) &&
        (!legacy || legacy==rc_registry_authority_epoch(rc_registry_runtime())) &&
        mem_mapping_serial()==__atomic_load_n(&pool_order.mapping,__ATOMIC_ACQUIRE) &&
        mem_protection_serial()==__atomic_load_n(&pool_order.protection,__ATOMIC_ACQUIRE) &&
        vk_texture_slots_gen()==__atomic_load_n(&pool_order.slots,__ATOMIC_ACQUIRE) &&
        vk_texture_epoch()==__atomic_load_n(&pool_order.epoch,__ATOMIC_ACQUIRE) &&
        vk_sampler_gen()==__atomic_load_n(&pool_order.samplers,__ATOMIC_ACQUIRE) &&
        __atomic_load_n(&vk_pool_kinds_used,__ATOMIC_RELAXED)==__atomic_load_n(&pool_order.kinds,__ATOMIC_ACQUIRE) &&
        rc_registry_position_open(rc_registry_runtime(),p) &&
        authority==rc_registry_authority_epoch(rc_registry_runtime());
}
typedef struct {
    uint64_t generation,authority,token,legacy_authority;
    uint32_t kinds,source,source_epoch;
    RcRegistryPosition origin,next;
} PoolMemberReceipt;
static PoolMemberReceipt pool_member[VK_POOL_TEX];
static struct {
    uint64_t generation,authority,mapping,protection;
    uint32_t slots,epoch,samplers,kinds;
} pool_member_guard;
static uint64_t pool_member_hits,pool_member_checks,pool_member_refills;
// TRACE PERF only: correlate the existing representative shortcut with later work in the same refresh.
// This cache is diagnostic evidence, never a binding certificate. A collision loses attribution, not safety.
#define POOL_DIAG_GROUPS 1024
static struct {uint64_t sync;uint32_t group,agen,kinds;} pool_diag_groups[POOL_DIAG_GROUPS];
static uint64_t pool_diag_sync,pool_diag_image_changes[VK_POOL_TEX];
static struct {
    uint64_t invalidated,grouped,after_skip,cache_replaced;
    uint64_t attempts,fills,unchanged,changed,incomplete,skip_attempts,skip_fills,skip_unchanged,skip_changed;
} pool_diag;
static void pool_diag_skip(int group,uint32_t kinds,uint64_t token) {
    if(!(rt_trace&RT_TRACE_PERF))return;
    typeof(pool_diag_groups[0]) *d=&pool_diag_groups[(uint32_t)group%POOL_DIAG_GROUPS];
    if(d->sync==pool_diag_sync && d->group!=(uint32_t)group)pool_diag.cache_replaced++;
    *d=(typeof(*d)){pool_diag_sync,(uint32_t)group,(uint32_t)token,kinds};
}
static int pool_diag_skipped(int id,uint32_t kinds) {
    int group=vk_texture_slot_group_locked(id);
    if(group<0)return 0;
    const typeof(pool_diag_groups[0]) *d=&pool_diag_groups[(uint32_t)group%POOL_DIAG_GROUPS];
    return d->sync && d->sync==pool_diag_sync && d->group==(uint32_t)group &&
        d->agen==(uint32_t)vk_texture_slot_token(id) && (d->kinds&kinds)==kinds;
}
#include "vk_pool_frontier.h"
static VkPoolFrontier pool_frontier;
static struct {uint64_t generation,authority,dirty;RcRegistryPosition position;int count;uint32_t epoch;} pool_frontier_state;
static uint32_t pool_source_members[(VK_POOL_TEX+31)/32];
static uint32_t pool_legacy_members[(VK_POOL_TEX+31)/32],pool_legacy_count,pool_legacy_total;
static uint64_t pool_legacy_authority;
static uint32_t pool_frontier_work[VK_POOL_TEX];
static uint64_t pool_frontier_rebuilds,pool_frontier_due;
static uint64_t pool_frontier_source_invalidations,pool_frontier_slot_invalidations;
static uint64_t pool_frontier_reason[8]; // mapping, protection, epoch, sampler/kind, scene, backwards, count, history
static uint64_t pool_source_cursor,pool_schedule_cursor,pool_source_authority;
typedef struct {
    uint64_t incarnation,version,generation;
    uint32_t group,entry,representative,registration,agen,kinds,head,count,active,install_pending;
    VkImage image[VK_POOL_KINDS];
    VkImageView view[VK_POOL_KINDS];
} PoolAssociation;
static PoolAssociation *pool_associations[VK_POOL_TEX];
static uint32_t pool_association_free[VK_POOL_TEX],pool_association_next,pool_association_unused;
static struct {uint32_t owner,registration,next,previous;uint64_t installed;} pool_association_slot[VK_POOL_TEX];
static uint64_t pool_association_version;
static VkPoolFrontier pool_association_frontier;
static uint32_t pool_association_work[VK_POOL_TEX];
static uint64_t pool_association_created,pool_association_renewed,pool_association_changed,pool_association_installed;
static void pool_hold(uint32_t id,uint32_t ent);
static void pool_association_schedule(uint32_t owner) {
    PoolAssociation *a=pool_associations[owner-1];
    if(a && a->active && !a->generation)vk_pool_frontier_set(&pool_association_frontier,owner-1,0);
    else vk_pool_frontier_remove(&pool_association_frontier,owner-1);
}
static void pool_association_release(uint32_t owner) {
    PoolAssociation *a=pool_associations[owner-1];
    if(!a)return;
    for(uint32_t link=a->head;link;) {
        uint32_t id=link-1;link=pool_association_slot[id].next;
        memset(&pool_association_slot[id],0,sizeof pool_association_slot[id]);
        pool_member[id].generation=0;
        if(id<(uint32_t)pool_frontier_state.count)vk_pool_frontier_set(&pool_frontier,id,0);
    }
    VkSlotGroup *g=vk_texture_group_locked((int)a->group);
    if(g->incarnation==a->incarnation && g->association==owner)g->association=0;
    vk_texture_pool_hold_locked(a->entry,0);
    vk_pool_frontier_remove(&pool_association_frontier,owner-1);
    free(a);pool_associations[owner-1]=NULL;
    pool_association_free[owner-1]=pool_association_unused;pool_association_unused=owner;
}
static void pool_association_detach(uint32_t id) {
    uint32_t owner=pool_association_slot[id].owner;
    if(!owner)return;
    PoolAssociation *a=pool_associations[owner-1];
    uint32_t before=pool_association_slot[id].previous,after=pool_association_slot[id].next;
    if(before)pool_association_slot[before-1].next=after;else a->head=after;
    if(after)pool_association_slot[after-1].previous=before;
    memset(&pool_association_slot[id],0,sizeof pool_association_slot[id]);
    a->count--;if(id<(uint32_t)pool_frontier_state.count)a->active--;
    pool_member[id].generation=0;
    if(id<(uint32_t)pool_frontier_state.count)vk_pool_frontier_set(&pool_frontier,id,0);
    if(!a->count || !a->active){pool_association_release(owner);return;}
    if(a->representative==id)a->generation=0;
    pool_association_schedule(owner);
}
static void pool_association_clear(void) {
    for(uint32_t i=0;i<pool_association_next;i++)if(pool_associations[i])pool_association_release(i+1);
}
static void pool_association_recount(int count) {
    vk_pool_frontier_reset(&pool_association_frontier);
    for(uint32_t i=0;i<pool_association_next;i++)if(pool_associations[i])pool_associations[i]->active=0;
    for(int id=0;id<count;id++)if(pool_association_slot[id].owner)
        pool_associations[pool_association_slot[id].owner-1]->active++;
    for(uint32_t i=0;i<pool_association_next;i++)if(pool_associations[i] && !pool_associations[i]->active)
        pool_association_release(i+1);
}
static int pool_association_member(uint32_t id,uint32_t kinds);
static int pool_association_refresh(VkExec *ex,int group,uint32_t kinds,int count,int spent);
static int pool_association_install_existing(uint32_t id,uint32_t kinds);
static void pool_member_invalidate(uint32_t id) {
    pool_member[id].generation=0;
    uint32_t owner=pool_association_slot[id].owner;
    if(owner){pool_associations[owner-1]->generation=0;pool_association_schedule(owner);return;}
    if(id<(uint32_t)pool_frontier_state.count)vk_pool_frontier_set(&pool_frontier,id,0);
}
static void pool_member_schedule(uint32_t id) {
    PoolMemberReceipt *r=&pool_member[id];
    uint32_t bit=1u<<(id%32);
    if(r->source)pool_source_members[id/32]|=bit;else pool_source_members[id/32]&=~bit;
    int was_legacy=(pool_legacy_members[id/32]&bit)!=0,is_legacy=r->legacy_authority!=0;
    if(is_legacy)pool_legacy_members[id/32]|=bit;else pool_legacy_members[id/32]&=~bit;
    if(was_legacy!=is_legacy) {
        if(is_legacy)pool_legacy_total++;else pool_legacy_total--;
        if(id<(uint32_t)pool_frontier_state.count) {
            if(is_legacy)pool_legacy_count++;else pool_legacy_count--;
        }
    }
    if(pool_association_slot[id].owner) {
        vk_pool_frontier_remove(&pool_frontier,id);
        pool_association_schedule(pool_association_slot[id].owner);
        return;
    }
    if(!r->generation)vk_pool_frontier_set(&pool_frontier,id,0);
    else if(r->next.scene)vk_pool_frontier_set(&pool_frontier,id,r->next.ordinal);
    else vk_pool_frontier_remove(&pool_frontier,id);
}
// pool_mt and the texture lock protect member receipts. Memory-observation and layout changes reset selector
// proofs. Read scopes belong only to SOURCE receipts; DIRECT associations retain their exact installed images.
static uint64_t pool_member_generation(void) {
    uint64_t authority=rc_registry_authority_epoch(rc_registry_runtime());
    uint64_t mapping=mem_mapping_serial(),protection=mem_protection_serial();
    uint32_t slots=vk_texture_slots_gen(),epoch=vk_texture_epoch(),samplers=vk_sampler_gen();
    uint32_t kinds=__atomic_load_n(&vk_pool_kinds_used,__ATOMIC_RELAXED);
    if(!authority || !mapping || !protection)return 0;
    if(!pool_member_guard.generation || mapping!=pool_member_guard.mapping ||
       protection!=pool_member_guard.protection ||
       samplers!=pool_member_guard.samplers || kinds!=pool_member_guard.kinds) {
        if(pool_member_guard.generation) {
            pool_frontier_reason[0]+=mapping!=pool_member_guard.mapping;
            pool_frontier_reason[1]+=protection!=pool_member_guard.protection;
            pool_frontier_reason[3]+=samplers!=pool_member_guard.samplers || kinds!=pool_member_guard.kinds;
        }
        if(!++pool_member_guard.generation) {
            memset(pool_member,0,sizeof pool_member);pool_member_guard.generation=1;
        }
        pool_member_guard.mapping=mapping;pool_member_guard.protection=protection;
        pool_member_guard.slots=slots;pool_member_guard.epoch=epoch;pool_member_guard.samplers=samplers;pool_member_guard.kinds=kinds;
    }
    pool_member_guard.authority=authority;pool_member_guard.slots=slots;pool_member_guard.epoch=epoch;
    return pool_member_guard.generation;
}
static int pool_slot_binding_receipt(uint32_t id,uint32_t kinds,RcRegistryPosition *next) {
    int grouped=pool_association_member(id,kinds);
    if(grouped>=0){if(next)*next=(RcRegistryPosition){0};return grouped;}
    PoolMemberReceipt *receipt=&pool_member[id];
    RcRegistryPosition position=vk_exec_resource_position(),edge={0};
    uint64_t generation=pool_member_generation();
    uint64_t authority=rc_registry_authority_epoch(rc_registry_runtime()),token=vk_texture_slot_token((int)id);
    uint64_t legacy=rc_registry_authority_epoch(rc_registry_runtime());
    uint32_t epoch=vk_texture_epoch();
    if(generation && receipt->generation==generation && receipt->kinds==kinds &&
        receipt->token==token && (!receipt->source || receipt->authority==authority || pool_source_authority==authority) &&
       (!receipt->legacy_authority || receipt->legacy_authority==legacy) &&
       (!receipt->source || (receipt->source_epoch==epoch && position.scene==receipt->origin.scene &&
        rc_registry_position_compare(position,receipt->origin)>=0 &&
        (!receipt->next.scene || rc_registry_position_compare(position,receipt->next)<0)))) {
        pool_member_hits++;if(next)*next=receipt->next;return 1;
    }
    pool_member_checks++;pool_member_invalidate(id);
    vk_pool_frontier_set(&pool_frontier,id,0);
    if(!generation || !position.scene)return 0;
    uint32_t source=0,uses_legacy=0;
    for(uint32_t k=0;k<VK_POOL_KINDS;k++)if(kinds>>k&1) {
        VkImage image=PL.image[(size_t)k*VK_POOL_TEX+id];RcRegistryPosition part={0};
        if(image) {
            int proof=vk_texture_binding_schedule_locked((int)id,image,&part);
            if(!proof)return 0;
            source|=(proof&VK_TEXTURE_BINDING_SOURCE)!=0;
            uses_legacy|=(proof&VK_TEXTURE_BINDING_LEGACY)!=0;
        }
        if(part.scene && (!edge.scene || rc_registry_position_compare(part,edge)<0))edge=part;
    }
    if(generation!=pool_member_generation() || token!=vk_texture_slot_token((int)id) ||
       (source && (authority!=rc_registry_authority_epoch(rc_registry_runtime()) || epoch!=vk_texture_epoch())) ||
       (uses_legacy && (!legacy || legacy!=rc_registry_authority_epoch(rc_registry_runtime()))))return 0;
    *receipt=(PoolMemberReceipt){.generation=generation,.authority=authority,.token=token,
        .legacy_authority=uses_legacy?legacy:0,.kinds=kinds,.source=source,.source_epoch=source?epoch:0,.origin=position,.next=edge};
    pool_member_schedule(id);
    if(next)*next=edge;return 1;
}
static int pool_slot_binding_current(uint32_t id,uint32_t kinds) {
    return pool_slot_binding_receipt(id,kinds,NULL);
}
// Ordinary advancement visits only the members whose proof expired. Failed members remain in the frontier,
// without making all other table members repeat resolution. Lost history and broad metadata changes rebuild.
static void pool_frontier_dirty_slot(int id,void *unused) {
    (void)unused;
    if(id>=0 && id<VK_POOL_TEX && pool_association_slot[id].owner) {
        pool_association_member((uint32_t)id,PL.kinds);
        if(pool_association_slot[id].owner)return;
    }
    if(id>=0 && id<pool_frontier_state.count && pool_member[id].token!=vk_texture_slot_token(id)) {
        if(rt_trace&RT_TRACE_PERF) {
            pool_diag.invalidated++;
            pool_diag.grouped+=vk_texture_slot_group_locked(id)>=0;
            pool_diag.after_skip+=pool_diag_skipped(id,PL.kinds);
        }
        pool_member_invalidate((uint32_t)id);pool_frontier_slot_invalidations++;
    }
}
static void pool_frontier_dirty_group(int group,void *unused) {
    (void)unused;VkSlotGroup *g=vk_texture_group_locked(group);
    uint32_t owner=g->association;
    if(owner && owner<=pool_association_next && pool_associations[owner-1] &&
       pool_associations[owner-1]->incarnation==g->incarnation) {
        PoolAssociation *a=pool_associations[owner-1];
        pool_association_member(a->representative,PL.kinds);
        return;
    }
    for(int id=g->head;id>=0;id=vk_texture_group_next_locked(id))pool_frontier_dirty_slot(id,NULL);
}
static void pool_frontier_source_slot(int id,void *unused) {
    (void)unused;
    if(id>=0 && id<VK_POOL_TEX && pool_member[id].source) {
        pool_member_invalidate((uint32_t)id);pool_frontier_source_invalidations++;
    }
}
// Drain exact content and schedule changes before acknowledging a topology epoch. A future producer only
// invalidates its dependent binding proofs; it never clears uploaded contents. Lost history explicitly requires
// all source-dependent receipts to obtain fresh permission, without forcing unchanged bytes through preparation.
static int pool_frontier_source_changes(uint64_t authority) {
    if(pool_source_authority==authority)return 1;
    RWT_REGION(work_invalidate, RWT_REGION_POOL_INVALIDATE);
    int source_complete=vk_texture_source_dirty_slots_locked(&pool_source_cursor,pool_frontier_source_slot,NULL);
    int schedule_complete=vk_texture_schedule_dirty_slots_locked(&pool_schedule_cursor,pool_frontier_source_slot,NULL);
    if(!source_complete || !schedule_complete) {
        for(uint32_t w=0;w<(uint32_t)(VK_POOL_TEX+31)/32;w++)
            for(uint32_t bits=pool_source_members[w];bits;bits&=bits-1) {
                uint32_t id=w*32+(uint32_t)__builtin_ctz(bits);
                if(id<VK_POOL_TEX) {
                    pool_member_invalidate(id);pool_frontier_source_invalidations++;
                }
            }
    }
    if(!authority || authority!=rc_registry_authority_epoch(rc_registry_runtime()))return 0;
    pool_source_authority=authority;
    return 1;
}
// A same-operation compatibility result still depends on the legacy authority epoch. Keep that dependency
// sparse and separate: later declarations preserve finite ordered receipts, but cannot extend this fallback.
static int pool_frontier_legacy_changes(uint64_t legacy) {
    if(!legacy)return 0;
    if(pool_legacy_authority==legacy)return 1;
    for(uint32_t w=0;pool_legacy_total && w<(uint32_t)(VK_POOL_TEX+31)/32;w++)
        for(uint32_t bits=pool_legacy_members[w];bits;bits&=bits-1) {
            uint32_t id=w*32+(uint32_t)__builtin_ctz(bits);
            if(id<VK_POOL_TEX && pool_member[id].legacy_authority!=legacy)pool_member_invalidate(id);
        }
    if(legacy!=rc_registry_authority_epoch(rc_registry_runtime()))return 0;
    pool_legacy_authority=legacy;
    return 1;
}
static int pool_frontier_prepare(uint32_t kinds,int count) {
    RWT_REGION(work_frontier, RWT_REGION_POOL_FRONTIER);
    RcRegistryPosition position=vk_exec_resource_position();
    uint64_t generation=pool_member_generation();
    uint64_t authority=rc_registry_authority_epoch(rc_registry_runtime());
    uint64_t legacy=rc_registry_authority_epoch(rc_registry_runtime());
    uint32_t epoch=vk_texture_epoch();
    if(!generation || !position.scene){pool_frontier_state.generation=0;return 0;}
    if(!pool_frontier_source_changes(authority))return 0;
    if(!pool_frontier_legacy_changes(legacy))return 0;
    if(pool_frontier_state.generation && !vk_texture_dirty_slots_locked(&pool_frontier_state.dirty,
        pool_frontier_dirty_slot,pool_frontier_dirty_group,NULL)) {
        pool_association_clear();pool_frontier_state.generation=0;pool_frontier_reason[7]++;
    }
    int new_epoch=epoch!=pool_frontier_state.epoch;
    int new_scene=position.scene!=pool_frontier_state.position.scene;
    int backwards=!new_scene && rc_registry_position_compare(position,pool_frontier_state.position)<0;
    pool_frontier_reason[2]+=new_epoch;pool_frontier_reason[4]+=new_scene;pool_frontier_reason[5]+=backwards;
    if(generation!=pool_frontier_state.generation || count!=pool_frontier_state.count) {
        RWT_REGION(work_rebuild, RWT_REGION_POOL_REBUILD);
        pool_frontier_reason[6]+=count!=pool_frontier_state.count;
        vk_pool_frontier_reset(&pool_frontier);pool_frontier_state.generation=0;
        // Source membership includes retained receipts outside the active frontier. Keep those entries
        // observable when the table shrinks and later grows again.
        pool_frontier_state.count=count;pool_frontier_rebuilds++;
        pool_association_recount(count);
        pool_legacy_count=0;
        for(int w=0;w<count/32;w++)pool_legacy_count+=(uint32_t)__builtin_popcount(pool_legacy_members[w]);
        if(count%32)pool_legacy_count+=(uint32_t)__builtin_popcount(pool_legacy_members[count/32]&((1u<<(count%32))-1));
        // Capture before validation; any lookup-side changes must reach the next observation, not be skipped.
        pool_frontier_state.dirty=vk_texture_dirty_pos_locked();
        for(int id=0;id<count;id++) {
            pool_slot_binding_receipt((uint32_t)id,kinds,NULL);
            pool_member_schedule((uint32_t)id); // A still-current member may have taken its fast path.
        }
        if(generation!=pool_member_generation() || authority!=rc_registry_authority_epoch(rc_registry_runtime()))return 0;
        pool_frontier_state.generation=generation;
        pool_frontier_state.authority=authority;
    } else if(new_epoch || new_scene || backwards) {
        // Scope changes revoke read permission, not the selector or physical image. Leave DIRECT owners and
        // unresolved work in place; enqueue every retained SOURCE, including currently inactive high slots.
        for(uint32_t w=0;w<(uint32_t)(VK_POOL_TEX+31)/32;w++)
            for(uint32_t bits=pool_source_members[w];bits;bits&=bits-1) {
                uint32_t id=w*32+(uint32_t)__builtin_ctz(bits);
                if(id<VK_POOL_TEX)pool_member_invalidate(id);
            }
    }
    if(epoch!=vk_texture_epoch())return 0;
    pool_frontier_state.authority=authority;
    pool_frontier_state.position=position;
    pool_frontier_state.epoch=epoch;
    if(pool_legacy_count && legacy!=rc_registry_authority_epoch(rc_registry_runtime()))return 0;
    return 1;
}
static void pool_order_publish(void) {
    RWT_REGION(work_publish, RWT_REGION_POOL_ORDER_PUBLISH);
    RcRegistryPosition position=vk_exec_resource_position(),next={0};
    uint64_t authority=rc_registry_authority_epoch(rc_registry_runtime());
    uint64_t legacy=rc_registry_authority_epoch(rc_registry_runtime());
    uint64_t mapping=mem_mapping_serial(),protection=mem_protection_serial();
    uint32_t slots=vk_texture_slots_gen(),epoch=vk_texture_epoch(),samplers=vk_sampler_gen();
    int valid=position.scene && authority && mapping && protection && rc_registry_position_open(rc_registry_runtime(),position);
    RWT_REGION_CALL(RWT_REGION_TEXTURE_LOCK, vk_texture_lock());
    int count=vk_texture_slot_count_locked();if(count>VK_POOL_TEX)count=VK_POOL_TEX;
    if(valid)valid=pool_frontier_prepare(PL.kinds,count);
    if(valid && pool_frontier.count) {
        uint64_t edge=pool_frontier.deadline[pool_frontier.ids[0]];
        if(edge<=position.ordinal)valid=0;
        else next=(RcRegistryPosition){position.scene,edge};
    }
    if(valid && pool_association_frontier.count)valid=0;
    if(authority!=rc_registry_authority_epoch(rc_registry_runtime()) || mapping!=mem_mapping_serial() ||
       (pool_legacy_count && legacy!=rc_registry_authority_epoch(rc_registry_runtime())) ||
       protection!=mem_protection_serial() || slots!=vk_texture_slots_gen() ||
       epoch!=vk_texture_epoch() || samplers!=vk_sampler_gen())valid=0;
    vk_texture_unlock();
    if(!valid)position=(RcRegistryPosition){0};
    __atomic_store_n(&pool_order.scene,position.scene,__ATOMIC_RELAXED);
    __atomic_store_n(&pool_order.ordinal,position.ordinal,__ATOMIC_RELAXED);
    __atomic_store_n(&pool_order.next_scene,next.scene,__ATOMIC_RELAXED);
    __atomic_store_n(&pool_order.next_ordinal,next.ordinal,__ATOMIC_RELAXED);
    __atomic_store_n(&pool_order.authority,authority,__ATOMIC_RELAXED);
    __atomic_store_n(&pool_order.legacy_authority,pool_legacy_count?legacy:0,__ATOMIC_RELAXED);
    __atomic_store_n(&pool_order.mapping,mapping,__ATOMIC_RELAXED);
    __atomic_store_n(&pool_order.protection,protection,__ATOMIC_RELAXED);
    __atomic_store_n(&pool_order.slots,slots,__ATOMIC_RELAXED);
    __atomic_store_n(&pool_order.epoch,epoch,__ATOMIC_RELAXED);
    __atomic_store_n(&pool_order.samplers,samplers,__ATOMIC_RELAXED);
    __atomic_store_n(&pool_order.kinds,PL.kinds,__ATOMIC_RELEASE);
}

uint64_t vk_exec_pool_generation(void) {
    uint64_t generation=__atomic_load_n(&pool_ready_generation,__ATOMIC_ACQUIRE);
    uint64_t authority = rc_registry_authority_epoch(rc_registry_runtime());
    if (!generation || !authority || authority != __atomic_load_n(&pool_ready_authority, __ATOMIC_ACQUIRE) ||
        !pool_order_current()) return 0;
    return generation==__atomic_load_n(&pool_ready_generation,__ATOMIC_ACQUIRE)?generation:0;
}

static void pool_sync_complete(void) {
    RWT_REGION(work_publish, RWT_REGION_POOL_PUBLISH);
    if (PL.set_rebuild[PL.cur] || PL.wanted_reconcile) rt_fatal("vk: unreconciled bindless publication");
    // Descriptor writes maintain exact ownership incrementally, including ring catch-up. An empty set still
    // needs an owner, but completing a refresh never rebuilds the whole table's lifetime records.
    if (!PL.publication[PL.cur])
        PL.publication[PL.cur] = vk_texture_publication_create_indexed(VK_POOL_KINDS * VK_POOL_TEX);
    if (PL.completed_generation == UINT64_MAX) PL.publication_exhausted = 1;
    if (!PL.publication_exhausted) PL.completed_generation++;
    else PL.completed_generation = 0;
    pool_order_publish();
    sampler_pool_observer_install();
    __atomic_store_n(&pool_ready_authority, PL.authority, __ATOMIC_RELEASE);
    __atomic_store_n(&pool_ready_generation, PL.completed_generation, __ATOMIC_RELEASE);
}
// Current compatibility projection. Each set adopts its own immutable exact selected use.
// This stores physical generations only. No authored registration is synthesized for an unnamed cut.
static VkTextureTableViewHold **pool_compatibility_views;
static uint32_t pool_compatibility_live;

static int pool_compatibility_drop(int all) {
    if (!pool_compatibility_views) return 0;
    int changed = 0;
    vk_texture_lock();
    for (uint32_t i = 0; i < VK_POOL_TEX * VK_POOL_KINDS; i++) {
        VkTextureTableViewHold *held = pool_compatibility_views[i];
        if (!held || (!all && !vk_texture_table_view_retired_locked(held))) continue;
        pool_compatibility_views[i] = NULL;
        vk_texture_table_view_hold_release(held);
        pool_compatibility_live--;
        changed = 1;
    }
    vk_texture_unlock();
    if (all) {
        free(pool_compatibility_views);
        pool_compatibility_views = NULL;
    }
    return changed;
}

static void named_table_forget(void);
static int named_table_view(uint32_t entry, const VkTextureTableViewHold **hold);
static void named_marks_harvest(int index);
static void named_marks_destroy(int index, int device_idle);
static void named_table_issued(const VkExec *ex);
static void indirect_pool_shutdown(void);
static void bind_pipeline(VkExec *ex, VkPipelineBindPoint bp, VkPipeline p);
static int pool_indirect_spare; // One optional bank, reserved only for the original checked operation.

static void sampler_direct_release(int index) {
    RcBudgetTicket *charge = &PL.direct_charge[index];
    if (resource_core_budget_retire(charge) != RC_ADMISSION_OK ||
        resource_core_budget_destroyed(charge) != RC_ADMISSION_OK)
        rt_fatal("vk: named descriptor bank budget release failed");
    PL.direct_mask &= ~(1u << index);
    PL.direct_idle[index] = 0;
}

// Renderer teardown only: recording and queue work have stopped before descriptor publications are released.
void vk_exec_texture_publications_clear(void) {
    plat_mutex_lock(&pool_mt);
    RWT_REGION_CALL(RWT_REGION_TEXTURE_LOCK,vk_texture_lock());
    pool_association_clear();
    vk_texture_unlock();
    __atomic_store_n(&pool_ready_generation, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&pool_ready_authority, 0, __ATOMIC_RELEASE);
    for (int i = 0; i < PL.nsets; i++) {
        named_marks_destroy(i, 1);
        vk_texture_publication_release(PL.publication[i]);
        PL.publication[i] = NULL;
        free(PL.set_repair[i]);
        PL.set_repair[i] = NULL;
        PL.set_rebuild[i] = POOL_REBUILD_NEW;
        if ((PL.direct_mask & (1u << i)) &&
            !__atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE)) {
            vkDestroyDescriptorPool(vk_ctx()->device, PL.overflow[i], NULL);
            PL.overflow[i] = VK_NULL_HANDLE;
            PL.sets[i] = VK_NULL_HANDLE;
            PL.set_fence[i] = PL.set_synced[i] = 0;
            sampler_direct_release(i);
            if (i == PL.cur) {
                PL.cur = 0;
                PL.set = PL.sets[0];
                PL.cur_fence = 0;
            }
        }
    }
    while (PL.nsets > PL.regular_sets && !PL.sets[PL.nsets - 1]) PL.nsets--;
    // The renderer is idle, but the public done tick can precede the completion callback. Only dispose
    // those sampler publications whose typed recording uses have actually settled.
    sampler_publication_shutdown();
    pool_indirect_spare = 0;
    indirect_pool_shutdown();
    pool_compatibility_drop(1);
    named_table_forget();
    PL.ready = 0;
    PL.publication_updates = 0;
    plat_mutex_unlock(&pool_mt);
}
static VkWriteDescriptorSet pool_w[POOL_WBATCH];
static VkDescriptorImageInfo pool_ii[POOL_WBATCH];
static uint32_t pool_nw, pool_ni;
static int pool_journal_only;

static void pool_flush(void) {
    if (pool_nw) ROUTE_CALL(ROUTE_DESC, vkUpdateDescriptorSets(vk_ctx()->device, pool_nw, pool_w, 0, NULL));
    PL.writes += pool_ni;
    pool_nw = pool_ni = 0;
    // Superseded entries remain owned while their earlier writes are still buffered in pool_w. Release only
    // after Vulkan has consumed that batch; a later recorded scene retains its separate exact-instance captures.
    uint32_t owners = PL.publication_updates;
    PL.publication_updates = 0;
    for (int i = 0; i < PL.nsets; i++) if (owners & (1u << i))
        vk_texture_publication_commit_updates(PL.publication[i]);
}

static void pool_write_to(VkDescriptorSet set, uint32_t binding, uint32_t id, VkImageView view, VkSampler samp) {
    if (pool_ni == POOL_WBATCH) pool_flush();
    if (binding < VK_POOL_KINDS) {
        // Acquire the incoming exact image before publishing its descriptor or dropping the old set hold.
        // Earlier recorded draws own independent captures even when this set changes again before submission.
        int owner = -1;
        for (int i = 0; i < PL.nsets; i++) if (PL.sets[i] == set) { owner = i; break; }
        if (owner < 0) rt_fatal("vk: descriptor write has no texture-pool owner");
        if (!PL.publication[owner])
            PL.publication[owner] = vk_texture_publication_create_indexed(VK_POOL_KINDS * VK_POOL_TEX);
        uint32_t entry = binding * VK_POOL_TEX + id;
        const VkTextureTableViewHold *held;
        if (!named_table_view(entry, &held) && pool_compatibility_views)
            held = pool_compatibility_views[entry];
        if (PL.image[entry] && !held) rt_fatal("vk: pooled image publication lost its selected owner");
        vk_texture_publication_update_table(PL.publication[owner], entry, PL.image[entry], held);
        PL.publication_updates |= 1u << owner;
        if (PL.set_rebuild[owner] == POOL_REBUILD_RETIRED)
            PL.set_repair[owner][entry / 64] &= ~(UINT64_C(1) << (entry % 64));
    }
    VkDescriptorImageInfo *image_info = &pool_ii[pool_ni++];
    *image_info = (VkDescriptorImageInfo){samp, view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorType type = view ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER;
    VkWriteDescriptorSet *previous = pool_nw ? &pool_w[pool_nw - 1] : NULL;
    if (previous && previous->dstSet == set && previous->dstBinding == binding &&
        previous->descriptorType == type && previous->dstArrayElement + previous->descriptorCount == id) {
        // Images in one adjacent run already occupy consecutive image-info records.
        previous->descriptorCount++;
        return;
    }
    pool_w[pool_nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
                                            .dstBinding = binding, .dstArrayElement = id, .descriptorCount = 1,
                                            .descriptorType = type, .pImageInfo = image_info};
}

// Writes the current image entry into the current set and the log for the others
// (the first fill goes into every set).
static void pool_write(uint32_t binding, uint32_t id, VkImageView view, VkSampler samp) {
    if (!pool_journal_only && PL.all) {
        if ((binding == 2 || binding == 3) && !++PL.unjournaled_images)
            rt_fatal("vk: texture descriptor journal lineage exhausted");
        for (int i = 0; i < PL.nsets; i++) if (PL.sets[i]) pool_write_to(PL.sets[i], binding, id, view, samp);
        return;
    }
    if (!pool_journal_only) pool_write_to(PL.set, binding, id, view, samp);
    uint32_t e = binding * VK_POOL_TEX + id;
    if (PL.logn == UINT64_MAX) rt_fatal("vk: texture descriptor change sequence exhausted");
    PL.last[e] = PL.logn + 1;
    PL.log[PL.logn++ % POOL_LOG] = e;
}

// Image identity is part of the descriptor history even if a raw view handle compares equal. Ring catch-up must
// transport both together so an association change cannot leave the next set holding the previous incarnation.
static void pool_set_image(uint32_t kind, uint32_t id, VkImage image, VkImageView view) {
    size_t entry = (size_t)kind * VK_POOL_TEX + id;
    int changed = PL.image[entry] != image || PL.view[entry] != view;
    PL.image[entry] = image;
    PL.view[entry] = view;
    if (changed) {
        if(rt_trace&RT_TRACE_PERF)pool_diag_image_changes[id]++;
        pool_write(kind, id, view, VK_NULL_HANDLE);
    }
}

static void pool_set_compatibility_image(uint32_t kind, uint32_t id, VkImage image, VkImageView view) {
    const uint32_t entry = kind * VK_POOL_TEX + id;
    if (image && !pool_compatibility_views) {
        pool_compatibility_views = calloc(VK_POOL_TEX * VK_POOL_KINDS, sizeof *pool_compatibility_views);
        if (!pool_compatibility_views) rt_fatal("vk: compatibility descriptor projection allocation failed");
    }
    VkTextureTableViewHold *old = pool_compatibility_views ? pool_compatibility_views[entry] : NULL;
    VkTextureTableViewHold *held = image ? vk_texture_table_view_hold_locked(image) : NULL;
    if (image && !held) rt_fatal("vk: compatibility descriptor lost its physical image");
    if (pool_compatibility_views) pool_compatibility_views[entry] = held;
    pool_compatibility_live += (held != NULL) - (old != NULL);
    if (old != held && PL.image[entry] == image && PL.view[entry] == view)
        pool_write(kind, id, view, VK_NULL_HANDLE);
    else pool_set_image(kind, id, image, view);
    vk_texture_table_view_hold_release(old);
}

// Writes an image entry to the current publication. Sampler cells never enter this mutable image log.
static void pool_entry_to(VkDescriptorSet set, uint32_t e) {
    uint32_t binding = e / VK_POOL_TEX, id = e % VK_POOL_TEX;
    if (binding < VK_POOL_KINDS) {
        VkImageView v = PL.view[(size_t)binding * VK_POOL_TEX + id];
        if (v) pool_write_to(set, binding, id, v, VK_NULL_HANDLE);
    }
}

// A submission's first pool use: the next set of the ring, once the GPU is done with it. 1 when it switched; *from is
// the log position the set holds writes up to (pool_catch_up brings it level once pool_sync has refreshed the entries:
// a view written into a set must be alive, and the refresh is what replaces the views of destroyed textures).
static int pool_current(void);
static volatile uint64_t pool_takes;   // sets taken (vk_pool_takes): counted once the take's pool_sync is done

static int pool_take_set(VkExec *ex, uint64_t *from, int index) {
    // a sealed set stays bound while it is current: reading it is what the pending part does too
    if (index == PL.cur && !PL.set_rebuild[PL.cur] && PL.cur_fence == ex->fence &&
            (!PL.sealed || pool_current())) return 0;
    int i = index;
    *from = PL.set_synced[i];
    sampler_pool_observer_rotate(i);
    PL.cur = i, PL.set = PL.sets[i], PL.cur_fence = ex->fence, PL.set_fence[i] = ex->fence, PL.sealed = 0;
    return PL.nsets > 1 || PL.set_rebuild[i];
}

int vk_exec_pool_split(uint64_t fence) {
    if (PL.cur_fence != fence || PL.sealed) return 1;   // no part of this submission has the current set unsealed
    // pool_take_set moves to the next set of the ring: it must not be bound by this submission's earlier parts too
    if (PL.nsets < 2) return 0;
    int free = 0;
    for (int i = 0; i < PL.nsets; i++)
        if (i + 1 != pool_indirect_spare && i != PL.cur && PL.sets[i] && PL.set_fence[i] != fence) free = 1;
    if (!free) return 0;
    PL.sealed = 1;
    if (sampler_pool_observer_on()) sampler_observed_sets[PL.cur].sealed = 1;
    return 1;
}

uint64_t vk_pool_takes(void) { return __atomic_load_n(&pool_takes, __ATOMIC_ACQUIRE); }

// The current set gets the image entries written to the other sets in [from, to) of the log.
static uint64_t pool_memo_hits;   // pool_fill: slots that shared another slot's lookup (defined with pool_memo below)
static uint64_t pool_memo_same;   // of those, slots whose entries held the shared views already

static void pool_catch_up(uint64_t from, uint64_t to) {
    VkDescriptorSet set = PL.set;
    const int rebuild = PL.set_rebuild[PL.cur];
    if (rebuild == POOL_REBUILD_NEW) {
        // A newly allocated bank has no previous physical descriptor contents.
        PL.rewrites++;
        for (uint32_t e = 0; e < VK_POOL_KINDS * VK_POOL_TEX; e++) pool_entry_to(set, e);
    } else {
        PL.catchup += to - from;
        if (to - from > POOL_LOG) {
            // Lost journal history changes how we enumerate, not the validity of unchanged descriptors.
            // A newer stamp past 'to' was written directly into our current bank by this refresh.
            for (uint32_t e = 0; e < VK_POOL_KINDS * VK_POOL_TEX; ++e) {
                const uint64_t last = PL.last[e];
                if (last > from && last <= to) pool_entry_to(set, e), PL.written++;
            }
        } else {
            for (uint64_t q = from; q < to; q++) {
                const uint32_t e = PL.log[q % POOL_LOG];
                if (PL.last[e] == q + 1) pool_entry_to(set, e), PL.written++;
            }
        }
        if (rebuild == POOL_REBUILD_RETIRED) {
            uint64_t *repair = PL.set_repair[PL.cur];
            for (uint32_t word = 0; word < POOL_REPAIR_WORDS; ++word) {
                while (repair[word]) {
                    const uint32_t e = word * 64 + (uint32_t)__builtin_ctzll(repair[word]);
                    if (!PL.view[e]) rt_fatal("vk: retired descriptor has no reconciled view");
                    pool_entry_to(set, e);
                }
            }
        }
    }
    pool_flush();
    PL.set_rebuild[PL.cur] = 0;
    PL.switches++;
    if (PL.switches % 3600 == 0) {   // diagnosis: what invalidates the slots (vk_texture.c vk_texture_bucket_stats)
        char bs[1536];
        vk_texture_bucket_stats(bs, sizeof bs);
        rt_log("vk: texture pool buckets over 3600 switches: %s", bs);
    }
    if (PL.switches % 3600 == 0)
        rt_log("vk: texture pool sets: %llu switches, %llu waited for the GPU, %.1f log entries and %.1f writes per "
               "catch-up, %llu whole rewrites; %.3f ms catch-up and %.3f ms entry refresh per switch (%.3f ms of it in "
               "%.2f walks over every slot, %.3f ms in %.2f checks of %.0f listed entries and %d slots without one "
               "(%.3f ms in %.2f walks over those); "
               "%.0f slots, %.0f refilled: %.0f registered, %.0f address changes, %.0f "
               "shared a lookup, %.0f of them holding its views already; %.0f checked); %llu identical registrations kept; "
               "%llu refreshes created nothing for their frame's time (pool_create_ms), %llu lookups of slots left in the frame skipped",
               (unsigned long long)PL.switches, (unsigned long long)PL.waits, (double)PL.catchup / (double)PL.switches,
               (double)PL.written / (double)PL.switches, (unsigned long long)PL.rewrites,
               PL.catch_ns / 1e6 / (double)PL.switches, PL.sync_ns / 1e6 / (double)PL.switches,
               PL.full_ns / 1e6 / (double)PL.switches, (double)PL.n_full / (double)PL.switches,
               PL.ep_ns / 1e6 / (double)PL.switches, (double)PL.n_ep / (double)PL.switches,
               PL.n_ep ? (double)PL.n_ep_ent / (double)PL.n_ep : 0.0, PL.nunres,
               PL.unres_ns / 1e6 / (double)PL.switches, (double)PL.n_unres_walks / (double)PL.switches,
               (double)PL.n_slots / (double)PL.switches, (double)PL.n_refill / (double)PL.switches,
               (double)PL.n_by_reg / (double)PL.switches, (double)PL.n_by_addr / (double)PL.switches,
               (double)pool_memo_hits / (double)PL.switches, (double)pool_memo_same / (double)PL.switches,
               (double)PL.n_fresh / (double)PL.switches, (unsigned long long)vk_texture_same_regs(),
               (unsigned long long)PL.n_frame_stops, (unsigned long long)PL.n_defer_skips);
    if (PL.switches % 3600 == 0)
        rt_log("vk: texture pool dirty walks per switch: %.2f at a submission's start (%.0f slots looked at, %.0f "
               "refilled, %.3f ms), %.2f within one (%.0f looked at, %.0f refilled, %.3f ms)",
               (double)PL.n_walk[0] / (double)PL.switches, (double)PL.walk_visit[0] / (double)PL.switches,
               (double)PL.walk_refill[0] / (double)PL.switches, PL.walk_ns[0] / 1e6 / (double)PL.switches,
               (double)PL.n_walk[1] / (double)PL.switches, (double)PL.walk_visit[1] / (double)PL.switches,
               (double)PL.walk_refill[1] / (double)PL.switches, PL.walk_ns[1] / 1e6 / (double)PL.switches);
    if (PL.switches % 3600 == 0)
        rt_log("vk: texture pool slot groups per switch (NX2NAVI_POOL_GROUP): %.0f walked, %.0f left alone with %.0f "
               "slots, %.0f first members refilled (%.0f changed), %.0f not known to hold one resolution; check "
               "(NX2NAVI_POOL_GROUP_CHECK): %llu writes in %llu groups left alone so far, %llu more to members registered "
               "since their last fill",
               (double)PL.n_gwalk / (double)PL.switches, (double)PL.n_gskip / (double)PL.switches,
               (double)PL.n_gskip_slots / (double)PL.switches, (double)PL.n_grep / (double)PL.switches,
               (double)PL.n_gchanged / (double)PL.switches, (double)PL.n_gnouni / (double)PL.switches,
               (unsigned long long)PL.n_gchk_writes, (unsigned long long)PL.n_gchk_groups,
               (unsigned long long)PL.n_gchk_pending);
}

// Entry id of every kind in mask: the slot's view of that kind or the kind's stand-in. Texture lock held. 0: the
// slot's texture was left to a later sync by the creation budget (pool_sync).
// NX2NAVI_SKIP_SHADERS=<hash>,...: draws and dispatches whose shader's SPIR-V has one of these FNV-1a hashes (the "vs"/"fs"/
// "cs" hashes of the frame dump's passes.txt) are skipped (diagnosis: which pass makes an effect).
static int shader_skipped(const GfxShader *sh) {
    static uint64_t list[16];
    static int n = -1;
    static struct { const GfxShader *s; uint8_t skip; } memo[256];
    if (n < 0) {
        n = 0;
        const char *e = cfg_get("NX2NAVI_SKIP_SHADERS");
        for (const char *p = e; p && *p && n < 16;) {
            char *end;
            uint64_t v = strtoull(p, &end, 16);
            if (end == p) break;
            list[n++] = v;
            p = *end ? end + 1 : end;
        }
        if (n) rt_log("vk: NX2NAVI_SKIP_SHADERS: %d shader hashes skipped", n);
    }
    if (!n || !sh) return 0;
    uint32_t i = (uint32_t)(((uintptr_t)sh * 0x9E3779B97F4A7C15ull) >> 56);
    if (memo[i].s == sh) return memo[i].skip;
    uint64_t words = 0, h = 0xcbf29ce484222325ull;   // as vk_dump.c shader_hash
    const uint8_t *b = (const uint8_t *)gfx_shader_spirv(sh, &words);
    for (uint64_t k = 0; b && k < words * 4; k++) h = (h ^ b[k]) * 0x100000001b3ull;
    uint8_t skip = 0;
    for (int k = 0; k < n; k++) skip |= list[k] == h;
    memo[i].s = sh, memo[i].skip = skip;
    return skip;
}

// NX2NAVI_POOL=0: draws and dispatches of pipelines that index the pools are skipped (A/B against bindless shaders).
static int pool_on(void) {
    static int on = -1;
    if (on < 0) on = rt_knob("POOL", "1");
    return on;
}

// Slots that resolve alike share one lookup (vk_texture_slot_khash_locked): Ocarina keeps ~400 descriptors of each
// transient render target registered over its storage, and every finalize and initialize of that target changes their
// tokens, so a refill looked up the same texture ~400 times, ~15,000 lookups a frame in Kokiri Forest. An entry holds the
// views one slot got, for the slots with its hash, address generation and entry generation.
// Its stamp changes only when one of its views does (NX2NAVI_POOL_FAST, default on): a slot whose entries were written
// from the entry at the stamp it has now (PoolSlot) holds those views already, so a refill that finds the entry so
// compares and writes nothing. That is most refills: a transient render target released and taken back moves the
// address generation of its storage, ~1,300 slots in Kokiri Forest, and every slot resolves as before (18,500 of 18,800
// refills a submission shared a lookup, each comparing up to 16 views a quarter megabyte apart: 1.9 ms).
#define POOL_MEMO 4096
static struct { uint64_t kh, authority; uint32_t agen, egen, mask, stamp, got, ent; VkImageView view[VK_POOL_KINDS]; VkImage image[VK_POOL_KINDS]; } pool_memo[POOL_MEMO];
static uint32_t pool_stamp;   // the last stamp given out
static uint64_t pool_memo_hits, pool_memo_same;

static int pool_fast(void) {   // ab: in the B blocks
    static int on = -1;
    if (on < 0) on = rt_knob("POOL_FAST", "1");
    return RT_KNOB_ON(on);
}

// Slot id's last fill resolved to the entry ent (vk_texture_pool_note_locked; 0: none). vk_texture.c counts the slots
// that hold each entry: the entries held are the ones the walk over every slot reached with a lookup in each
// submission, and the check by list leaves their use stamps from that count (vk_texture_pool_hold_locked).
static void pool_hold(uint32_t id, uint32_t ent) {
    if (PL.ent[id] == ent) return;
    vk_texture_pool_hold_locked(PL.ent[id], ent);
    PL.ent[id] = ent;
}

// Slot id's last fill resolved to no entry (got 0) or to one: the slots without one are looked up again each
// submission (pool_sync_entries), as the walk over every slot did: an entry their storage could not have then may be
// made now, and its address generation then refills them. A slot that resolved keeps its place in the list until the
// next walk drops it; when it stops resolving before that walk, that place serves again. Listing it a second time
// made the list grow by one entry per such change (160,000 entries for the 32,768 slots after a minute in the Market),
// and every 8th submission's walk over it then held the texture lock for 15 to 30 ms.
static void pool_unres(uint32_t id, int got) {
    if (got || PL.unres_on[id]) {
        if (got) PL.unres_on[id] = 0;
        return;
    }
    PL.unres_on[id] = 1;
    if (PL.unres_in[id]) return;
    PL.unres_in[id] = 1;
    if (PL.nunres == PL.cunres) {
        int n = PL.cunres ? PL.cunres * 2 : 1024;
        int *p = realloc(PL.unres, sizeof *p * (size_t)n);
        if (!p) rt_fatal("vk: out of memory");
        PL.unres = p, PL.cunres = n;
    }
    PL.unres[PL.nunres++] = (int)id;
}

static int pool_fill(VkExec *ex, uint32_t id, uint32_t mask, uint64_t tok) {
    if(!tok)pool_association_detach(id);
    pool_member_invalidate(id); // Replaced images/views must obtain a receipt for their new exact association.
    vk_texture_create_deferred_locked();
    PoolSlot *ps = &PL.ps[id];
    uint64_t kh = 0;
    if (tok) {   // the descriptor hash changes only with a registration (the token's upper half)
        uint32_t reg = (uint32_t)(tok >> 32);
        if (ps->kreg != reg || !ps->kh) ps->kh = vk_texture_slot_khash_locked((int)id), ps->kreg = reg;
        kh = ps->kh;
    }
    uint32_t ag = (uint32_t)tok;
    uint64_t authority = rc_registry_authority_epoch(rc_registry_runtime());
    typeof(pool_memo[0]) *m = kh ? &pool_memo[(kh >> 20) % POOL_MEMO] : NULL;
    // A different descriptor/image association cannot be reused regardless of its source proof. Reject that
    // cheap identity mismatch before asking the source adapter to revalidate an unrelated memo entry.
    int memo_current=authority && m && m->authority==authority && m->kh==kh && m->agen==ag &&
        m->egen==vk_texture_entry_gen() && (m->mask&mask)==mask;
    if(memo_current)for(uint32_t k=0;k<VK_POOL_KINDS;k++)if((mask>>k&1) && m->image[k] &&
        !vk_texture_binding_current_locked((int)id,m->image[k])){memo_current=0;break;}
    if (memo_current) {
        pool_memo_hits++;
        pool_unres(id, (int)m->got);
        pool_hold(id, m->ent);
        if (ps->stamp && ps->stamp == m->stamp && (ps->fmask & mask) == mask && pool_fast()) {
            pool_memo_same++;
            return 1;
        }
        for (int k = 0; k < VK_POOL_KINDS; k++) {
            if (!(mask >> k & 1)) continue;
            pool_set_compatibility_image((uint32_t)k, id, m->image[k], m->view[k]);
        }
        ps->fmask = ps->stamp == m->stamp ? ps->fmask | mask : mask;
        ps->stamp = m->stamp;
        return 1;
    }
    view_t authored_view;
    int has_view = 0;
    const VkTexImage *chosen = tok && mask ? vk_texture_by_id_locked((int)id, &authored_view, &has_view) : NULL;
    for (int k = 0; k < VK_POOL_KINDS; k++) {
        if (!(mask >> k & 1)) continue;
        const uint16_t type = pool_kind_type(k);
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = chosen ? get_view_actual(ex, chosen, &authored_view, has_view, type, 0, &image,
                                                    flat3d_pool_consuming) : VK_NULL_HANDLE;
        if (!view) {
            image = VK_NULL_HANDLE;
            view = Z.img[dummy_index(res_view_type(type), (type & 0x200) != 0)].view;
        }
        pool_set_compatibility_image((uint32_t)k, id, image, view);
    }
    int ok = !vk_texture_create_deferred_locked();
    uint32_t ent = 0;
    int got = vk_texture_pool_note_locked((int)id, &ent);
    if (tok) pool_unres(id, got);
    pool_hold(id, tok ? ent : 0);
    ps->stamp = 0;   // its entries match no memo entry, unless the one below
    if (m && ok) {   // the generation after the lookups: an entry they created is part of what they resolved
        uint32_t eg = vk_texture_entry_gen();
        // a view that changes gives the entry a new stamp; one kept outside the mask keeps its value, so a kind that
        // comes back with another view is a change too
        int changed = !m->stamp;
        for (int k = 0; k < VK_POOL_KINDS; k++)
            if (mask >> k & 1) {
                VkImageView v = PL.view[(size_t)k * VK_POOL_TEX + id];
                if (m->image[k] != PL.image[(size_t)k * VK_POOL_TEX + id]) changed = 1;
                m->image[k] = PL.image[(size_t)k * VK_POOL_TEX + id];
                if (m->view[k] != v) m->view[k] = v, changed = 1;
            }
        if (m->kh != kh || m->agen != ag || m->egen != eg || m->authority != authority)
            m->kh = kh, m->agen = ag, m->egen = eg, m->authority = authority, m->mask = 0;
        m->mask |= mask;
        m->got = (uint32_t)got, m->ent = ent;
        if (changed) {
            if (!++pool_stamp) pool_stamp = 1;
            m->stamp = pool_stamp;
        }
        ps->stamp = m->stamp, ps->fmask = mask;
    }
    return ok;
}

static void pool_sync_entries(VkExec *ex);

static void pool_sync(VkExec *ex, int index);

#include "vk_pool_requirement.h"

// A chunk of a parallel group (vk_exec.c "replay workers") binds the set as vk_exec_draw_group_begin left it, up to date
// when the group began; the chunk that takes this submission's first set takes it in turn, under pool_mt. Elsewhere the
// replay syncs the pools at every draw that binds them, as before, under pool_mt past a group whose chunks still record
// (NX2NAVI_REPLAY_PIPE): the set is the submission's, read by the GPU when the part runs.
static uint32_t pool_reclaim_requested;
static uint64_t pool_reclaim_sets, pool_reclaim_sweeps;

void vk_exec_texture_publications_request_reclaim(void) {
    __atomic_store_n(&pool_reclaim_requested, 1, __ATOMIC_RELEASE);
}
// Only the replay coordinator calls this before recording starts. Completion callbacks must not acquire
// pool_mt: pool_take_set may hold it while waiting for those callbacks. The texture-pressure caller posts only.
static void named_table_collect_retired(void);

void vk_exec_texture_publications_reclaim(uint64_t incoming_fence) {
    if (!__atomic_exchange_n(&pool_reclaim_requested, 0, __ATOMIC_ACQ_REL)) return;
    named_table_collect_retired();
    uint64_t completed = vk_sync_fence_done();
    int again = 0;
    plat_mutex_lock(&pool_mt);
    if (pool_nw || PL.publication_updates) pool_flush();
    int changed = pool_compatibility_drop(0);
    for (int i = 0; i < PL.nsets; i++) {
        if (!PL.publication[i] || !vk_texture_publication_has_retired(PL.publication[i])) continue;
        if (__atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE) ||
            (PL.set_fence[i] <= completed && PL.set_fence[i] >= incoming_fence)) { again = 1; continue; }
        named_marks_harvest(i);
        if (!PL.set_repair[i]) {
            PL.set_repair[i] = calloc(POOL_REPAIR_WORDS, sizeof *PL.set_repair[i]);
            if (!PL.set_repair[i]) rt_fatal("vk: retaining dormant descriptor repair bits");
        }
        if (vk_texture_publication_retire_indexed(PL.publication[i], PL.set_repair[i])) {
            // The retired slots will be repaired on ordinary, lease-safe bank activation.
            // Keep unrelated descriptor custody live and leave the dormant Vulkan set untouched here.
            PL.set_rebuild[i] = POOL_REBUILD_RETIRED;
            changed = 1;
            pool_reclaim_sets++;
        }
    }
    if (changed) {
        // PL.ready must stay set: initial setup writes every ring set, including ones still in flight.
        // Raw desired views are never republished until a budgeted source reconciliation replaced them.
        PL.wanted_reconcile = 1;
        RWT_REGION_CALL(RWT_REGION_TEXTURE_LOCK,vk_texture_lock());
        pool_association_clear();
        vk_texture_unlock();
        memset(pool_memo, 0, sizeof pool_memo);
        memset(PL.ps, 0, sizeof *PL.ps * VK_POOL_TEX);
        memset(pool_member, 0, sizeof pool_member);
        pool_frontier_state.generation = 0;
        __atomic_store_n(&pool_ready_generation, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&pool_ready_authority, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&pool_order.scene, 0, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&pool_mt);
    if (again) vk_exec_texture_publications_request_reclaim();
}

static int pool_group_set_current(uint64_t fence);
static uint32_t sampler_descriptor_pressure;

static int sampler_overflow_admit(int required) {
    int index = PL.regular_sets;
    while (index < PL.nsets && PL.sets[index]) index++;
    if (index == POOL_SETS) return -1;
    VkResult r = pool_alloc_sets(PL.layout, 1, PL.marks != VK_NULL_HANDLE, &PL.overflow[index], &PL.sets[index]);
    if (r != VK_SUCCESS) {
        if (required) rt_fatal("vk: sampler descriptor overflow allocation failed (%d)", (int)r);
        return -1;
    }
    if (index == PL.nsets) PL.nsets++;
    PL.set_rebuild[index] = POOL_REBUILD_NEW;
    pool_mark_set(PL.sets[index]);
    return index;
}

static void sampler_overflow_collect(int keep) {
    for (int i = PL.regular_sets; i < PL.nsets; i++) {
        if (i == keep || i + 1 == pool_indirect_spare || !PL.sets[i] ||
            __atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE)) continue;
        const int direct = (PL.direct_mask & (1u << i)) != 0;
        if (direct && __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) < PL.direct_idle[i]) continue;
        named_marks_destroy(i, 0);
        vk_texture_publication_release(PL.publication[i]);
        PL.publication[i] = NULL;
        vkDestroyDescriptorPool(vk_ctx()->device, PL.overflow[i], NULL);
        if (direct) sampler_direct_release(i);
        PL.overflow[i] = VK_NULL_HANDLE;
        PL.sets[i] = VK_NULL_HANDLE;
        PL.set_fence[i] = PL.set_synced[i] = 0;
        free(PL.set_repair[i]);
        PL.set_repair[i] = NULL;
        sampler_publication_reset(i);
    }
    while (PL.nsets > PL.regular_sets && !PL.sets[PL.nsets - 1]) PL.nsets--;
}

#include "texture_table_draw.inc"
#include "texture_indirect_arena.inc"

int vk_exec_draw_prefix_requested(const VkExec *ex) {
    return ex->dc && ex->dc->table_prefix == TABLE_PREFIX_REQUESTED;
}

static void table_prefix_release_base(DrawCtx *draw) {
    named_table_base_release(draw->table_prefix_base);
    draw->table_prefix_base = NULL;
}

// The prefix captures the original registration and any already-proved immutable views together.
static void table_prefix_capture(DrawCtx *draw, const VkExec *ex) {
    vk_texture_lock();
    draw->table_prefix_cut = vk_texture_table_cut_locked(ex->tex_pool);
    if (draw->table_prefix_cut) draw->table_prefix_base = named_table_base_capture(draw->table_prefix_cut);
    vk_texture_unlock();
}

static void table_prefix_dispose(DrawCtx *draw) {
    table_prefix_release_base(draw);
    if (draw->table_prefix_cut) {
        vk_texture_lock();
        vk_texture_table_cut_release_locked(draw->table_prefix_cut);
        vk_texture_unlock();
        draw->table_prefix_cut = NULL;
    }
    if (draw->table_retry_sampler.authored || draw->table_retry_sampler.compatibility) {
        plat_mutex_lock(&pool_mt);
        nvn_sampler_authored_release(draw->table_retry_sampler.authored);
        sampler_compatibility_release(draw->table_retry_sampler.compatibility);
        plat_mutex_unlock(&pool_mt);
        draw->table_retry_sampler = (SamplerSelection){0};
    }
    draw->table_prefix = TABLE_PREFIX_IDLE;
    draw->table_prefix_at = (RcRegistryPosition){0};
    draw->table_prefix_point = 0;
}

void vk_exec_draw_prefix_ready(VkExec *ex, uint64_t queue_point) {
    DrawCtx *draw = ex->dc;
    if (!draw || draw->table_prefix != TABLE_PREFIX_REQUESTED) return;
    if (!queue_point) {
        vk_exec_cpu_sample_retry_end(ex);
        if (!vk_device_is_lost()) rt_fatal("vk: descriptor publication prefix could not reach completion");
        return;
    }
    draw->table_prefix_point = queue_point;
    draw->table_prefix = TABLE_PREFIX_READY;
}

static int sampler_set_allowed(int index, int limit) {
    return index + 1 != pool_indirect_spare && (index < limit || (PL.direct_mask & (1u << index)));
}

static int sampler_sets_available(int limit) {
    int available = 0;
    const int count = PL.nsets > limit ? PL.nsets : limit;
    for (int i = 0; i < count; ++i) {
        if (!sampler_set_allowed(i, limit)) continue;
        available += i >= PL.nsets || !PL.sets[i] ||
            !__atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE);
    }
    return available;
}

static void sampler_descriptor_pressure_update(void) {
    // Mesh fallback can consume task, mesh and fragment projections in one operation.
    const int need = vk_ctx()->mesh_fallback ? 3 : 1;
    uint32_t pressure = PL.nsets + need > POOL_SETS && sampler_sets_available(POOL_SETS) < need;
    if (sampler_sets_available(PL.regular_sets) < need) pressure |= 2;
    __atomic_store_n(&sampler_descriptor_pressure, pressure, __ATOMIC_RELEASE);
    uint32_t overflow = 0, held = 0;
    for (int i = 0; i < PL.nsets; ++i) {
        overflow += PL.overflow[i] != VK_NULL_HANDLE;
        held += __atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE) != 0;
    }
    if (overflow > PL.overflow_high) PL.overflow_high = overflow;
    if (held > PL.held_high) PL.held_high = held;
}

// Grow only for banks held by this scene. An existing older owner or real queue dependency
// keeps its original progression path. Allocation and its host reservation both remain optional.
static int sampler_direct_admit(uint64_t scene, int need, int available) {
    static int mode;
    if (!mode) mode = rt_knob("NAMED_DESCRIPTOR_SPARES", "1") ? 1 : -1;
    if (mode < 0 || !PL.direct_bank_limit) return 0;
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (frame < PL.direct_retry) return 0;
    unsigned allocated = 0;
    for (int i = 0; i < PL.nsets; ++i) {
        allocated += PL.sets[i] != VK_NULL_HANDLE;
        if (PL.sets[i] && sampler_set_allowed(i, PL.regular_sets) &&
            __atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE) &&
            PL.set_fence[i] != scene) return 0;
    }
    unsigned extras = (unsigned)__builtin_popcount(PL.direct_mask) + (pool_indirect_spare != 0);
    const unsigned wanted = (unsigned)(need - available);
    if (extras + wanted > NAMED_DIRECT_SPARES || allocated + wanted > PL.direct_bank_limit) return 0;
    RcAdmissionVector cost = {{0}};
    cost.amount[RC_BUDGET_RAM] = cost.amount[RC_BUDGET_COMMIT] = NAMED_DIRECT_HOST_BYTES;
    for (unsigned i = 0; i < wanted; ++i) {
        RcBudgetTicket charge = {0};
        if (resource_core_budget_reserve(RC_BUDGET_BUFFER, 0, &cost, &charge) != RC_ADMISSION_OK) goto refused;
        int index = sampler_overflow_admit(0);
        if (index < 0) {
            resource_core_budget_cancel(&charge);
            goto refused;
        }
        PL.direct_charge[index] = charge;
        const RcAdmissionStatus status = resource_core_budget_materialize(&PL.direct_charge[index], &cost);
        if (!rc_admission_accounted(status)) rt_fatal("vk: named descriptor bank reservation changed");
        PL.direct_mask |= 1u << index;
        if (status != RC_ADMISSION_OK) {
            vkDestroyDescriptorPool(vk_ctx()->device, PL.overflow[index], NULL);
            PL.overflow[index] = VK_NULL_HANDLE;
            PL.sets[index] = VK_NULL_HANDLE;
            sampler_direct_release(index);
            while (PL.nsets > PL.regular_sets && !PL.sets[PL.nsets - 1]) PL.nsets--;
            goto refused;
        }
        PL.direct_idle[index] = frame + NAMED_DIRECT_IDLE;
        PL.direct_admits++;
        rt_log("resource-core direct named bank admitted scene=%llu frame=%llu index=%d optional=%u",
               (unsigned long long)scene, (unsigned long long)frame, index,
               (unsigned)__builtin_popcount(PL.direct_mask) + (pool_indirect_spare != 0));
    }
    return 1;
refused:
    PL.direct_refused++;
    PL.direct_retry = frame + NAMED_DIRECT_RETRY;
    return sampler_sets_available(PL.regular_sets) >= need;
}

static int indirect_spare_preflight(VkExec *ex, uint32_t opcode, RcRegistryPosition at) {
    if ((opcode != OP_DRAW && opcode != OP_DRAW_IDX) || !indirect_pool.current ||
        indirect_pool.last_program != ex->prog->serial) return 0;
    const IndirectRoot *prior = &indirect_pool.root[indirect_pool.current - 1];
    if (!indirect_history_complete(prior)) return 0;
    if (vk_texture_table_cut_pool(prior->cut) != nvn_texture_pool_publication_identity(ex->tex_pool).incarnation) return 0;
    static int mode;
    if (!mode) mode = rt_knob("TEXTURE_INDIRECT_SPARE", "1") == 1 ? 1 : -1;
    if (mode < 0) return 0;
    if (!pool_indirect_spare) {
        if (__builtin_popcount(PL.direct_mask) >= NAMED_DIRECT_SPARES) return 0;
        // Optional Vulkan admission happens before opening this draw's resource scope. Failure therefore
        // still has the original prefix path, and the budget adds at most one physical bank.
        uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) + 1;
        if (indirect_pool.spare_allocation_frame == frame) return 0;
        indirect_pool.spare_allocation_frame = frame;
        int index = sampler_overflow_admit(0);
        if (index < 0) { indirect_pool.spare_refused++; return 0; }
        pool_indirect_spare = index + 1;
    }
    int index = pool_indirect_spare - 1;
    if (__atomic_load_n(&sampler_sets[index].lease.users, __ATOMIC_ACQUIRE)) {
        indirect_pool.spare_refused++;
        return 0;
    }
    ex->dc->indirect_spare_at = at;
    indirect_pool.spare_permits++;
    return 1;
}

static int table_capacity_preflight(VkExec *ex, uint32_t opcode) {
    ex->dc->indirect_spare_at = (RcRegistryPosition){0};
    const uint32_t pressure = __atomic_load_n(&sampler_descriptor_pressure, __ATOMIC_ACQUIRE);
    if (!pressure || opcode == OP_UPDATE_UB || !ex->prog || ex->dc->table_prefix == TABLE_PREFIX_READY) return 1;
    if (!(pressure & 1) && !nvn_texture_pool_publication_identity(ex->tex_pool).incarnation) return 1;
    const RcRegistryPosition at = vk_exec_resource_position();
    if (!rc_registry_position_valid(at)) return 1;
    const int compute = opcode == OP_DISPATCH || opcode == OP_DISPATCH_IND;
    const int fallback = vk_ctx()->mesh_fallback && (opcode == OP_DRAW_MESH || opcode == OP_DRAW_MESH_IND);
    // Ordered-owner admission precedes any rendering/LOAD, argument copy or descriptor push.
    // Other recorders may use already published sets; they do not hand off their own prefix.
    if (vk_exec_in_chunk()) return 1;
    vk_exec_turn();
    plat_mutex_lock(&named_table_planning);
    plat_mutex_lock(&pool_mt);
    // A named image table uses the ordinary bank even if the pending operation installs its first
    // large population. Authored and material changes cannot move it to a different capacity policy.
    const int named = nvn_texture_pool_publication_identity(ex->tex_pool).incarnation != 0;
    const int limit = named ? PL.regular_sets : POOL_SETS;
    const int need = fallback ? 3 : 1, available = sampler_sets_available(limit);
    if (available >= need || (named && sampler_direct_admit(ex->fence, need, available)) ||
        indirect_spare_preflight(ex, opcode, at)) {
        sampler_descriptor_pressure_update();
        plat_mutex_unlock(&pool_mt);
        plat_mutex_unlock(&named_table_planning);
        return 1;
    }
    DrawCtx *draw = ex->dc;
    const uint64_t capture_at = route_cadence_on ? kern_now_ns() : 0;
    table_prefix_capture(draw, ex);
    if (capture_at) {
        route_cadence_add(CAD_LEASE_REQUEST, 1);
        route_cadence_add(CAD_LEASE_CAPTURE_NS, kern_now_ns() - capture_at);
    }
    if (!fallback) draw->table_retry_sampler = sampler_publication_capture(ex,
        compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS);
    draw->table_prefix_at = at;
    draw->table_prefix = TABLE_PREFIX_REQUESTED;
    const int report = ++PL.descriptor_prefixes <= 128;
    const unsigned regular = PL.regular_sets, live = named_table.live;
    const unsigned shown_limit = (unsigned)limit + (named ? (unsigned)__builtin_popcount(PL.direct_mask) : 0);
    const unsigned held = shown_limit - (unsigned)sampler_sets_available(limit);
    const uint64_t authored = vk_texture_table_cut_publication(draw->table_prefix_cut);
    plat_mutex_unlock(&pool_mt);
    plat_mutex_unlock(&named_table_planning);
    if (report) {
        uint64_t resident, private;
        plat_process_memory(&resident, &private);
        rt_log("resource-core descriptor-prefix request scene=%llu ordinal=%llu regular=%u limit=%u held=%u active=%u authored=%llu "
               "resident_mib=%llu private_mib=%llu", (unsigned long long)at.scene, (unsigned long long)at.ordinal,
            regular, shown_limit, held, live, (unsigned long long)authored,
            (unsigned long long)(resident >> 20), (unsigned long long)(private >> 20));
    }
    return 0;
}

// Capture the original selected images and sampler policy at the real binding. A held set keeps
// both projections unchanged while recording or queued parts can use it.
static VkDescriptorSet pool_sync_draw(VkExec *ex, const VkPipeInfo *info) {
    ROUTE_STAGE(route_pool, ROUTE_POOL);
    ROUTE_CALL(ROUTE_LOCK, plat_mutex_lock(&named_table_planning));
    TextureTableRefresh named = named_table_prepare(ex, info);
    if (named.wait_turn || named.failure == VK_TEXTURE_SAMPLE_DEFERRED) {
        // The target LOAD and earlier selected inputs can already belong to this operation. Resume only
        // the pending table selection, before binding descriptors or emitting the draw or dispatch.
        if (named.failure == VK_TEXTURE_SAMPLE_DEFERRED) vk_texture_deferred_take();
        plat_mutex_unlock(&named_table_planning);
        vk_exec_turn();
        ROUTE_CALL(ROUTE_LOCK, plat_mutex_lock(&named_table_planning));
        named = named_table_prepare(ex, info);
        if (named.wait_turn || named.failure == VK_TEXTURE_SAMPLE_DEFERRED)
            rt_fatal("vk: original named texture table did not resolve at its ordered turn (cell %u)", named.failed_cell);
    }
    if (named.failure) {
        plat_mutex_unlock(&named_table_planning);
        if (named.failure == VK_CPU_SAMPLE_CANCELED) ex->dc->cpu_sample_canceled = 1;
        else if (named.failure != VK_TEXTURE_SAMPLE_DEFERRED)
            rt_fatal("vk: original named texture table unavailable at cell %u", named.failed_cell);
        return VK_NULL_HANDLE;
    }
    ROUTE_CALL(ROUTE_LOCK, plat_mutex_lock(&pool_mt));
    named_marks_collect();
    named_table_compare(&named);
    if (!PL.layout) vk_pool_set_layout();
    DrawCtx *draw = ex->dc;
    const int continued = draw->table_prefix == TABLE_PREFIX_READY;
    if (continued && rc_registry_position_compare(draw->table_prefix_at, vk_exec_resource_position()))
        rt_fatal("vk: descriptor prefix changed the original operation");
    SamplerSelection wanted = continued && (draw->table_retry_sampler.authored || draw->table_retry_sampler.compatibility) ?
        draw->table_retry_sampler : sampler_publication_capture(ex, info->bind_point);
    draw->table_retry_sampler = (SamplerSelection){0};
    const VkPipeInfo *indirect = draw->indirect_pipe_info;
    draw->indirect_issue_at = (RcRegistryPosition){0};
    const int spare = pool_indirect_spare && rc_registry_position_valid(draw->indirect_spare_at) &&
        !rc_registry_position_compare(draw->indirect_spare_at, vk_exec_resource_position()) ? pool_indirect_spare - 1 : -1;
    draw->indirect_spare_at = (RcRegistryPosition){0};
    if (route_cadence_on && indirect && (continued || !(indirect->pool & VK_PIPE_POOL_INDIRECT)))
        route_cadence_add(CAD_INDIRECT_PREFIX_OR_UNREADY, 1);
    if (indirect && !continued && (indirect->pool & VK_PIPE_POOL_INDIRECT)) {
        const uint64_t indirect_writes = route_cadence_on ? indirect_pool.writes : 0;
        vk_texture_lock();
        indirect_pool_collect_locked();
        uint32_t root = indirect_prepare(&named, &wanted);
        vk_texture_unlock();
        if (root) {
            named_table_install(ex, -1, &named);
            pipeline_recording_use(ex, draw->indirect_pipe_use);
            bind_pipeline(ex, VK_PIPELINE_BIND_POINT_GRAPHICS, draw->indirect_pipeline);
            indirect_bind(ex, indirect, root);
            if (route_cadence_on) {
                route_cadence_add(CAD_INDIRECT_ADMITTED, 1);
                route_cadence_add(CAD_INDIRECT_DRIVER_WRITES, indirect_pool.writes - indirect_writes);
            }
            indirect_report(__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED));
            draw->indirect_issue_at = vk_exec_resource_position();
            draw->table_issue = (TextureTableIssued){0};
            draw->sampler_issue = (SamplerIssued){0};
            nvn_sampler_authored_release(wanted.authored);
            sampler_compatibility_release(wanted.compatibility);
            plat_mutex_unlock(&pool_mt);
            plat_mutex_unlock(&named_table_planning);
            return indirect_pool.set[0];
        }
        indirect_pool.refused++;
        if (route_cadence_on) {
            route_cadence_add(CAD_INDIRECT_FALLBACK, 1);
            route_cadence_add(CAD_INDIRECT_DRIVER_WRITES, indirect_pool.writes - indirect_writes);
        }
        indirect_report(__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED));
    }
    for (;;) {
        int index = PL.cur;
        int same = PL.cur_fence == ex->fence && !PL.set_rebuild[index] &&
            (index + 1 != pool_indirect_spare || index == spare);
        int matching = sampler_publication_match(index, &wanted);
        int named_current = named_table_matches(index, &named);
        const int changing_image = named.cut ? !named_current : named_table.installed || !pool_current();
        if (!same || ((!matching || changing_image) && (PL.sealed ||
                __atomic_load_n(&sampler_sets[index].lease.users, __ATOMIC_ACQUIRE)))) {
            index = -1;
            uint64_t wait = 0;
            const int limit = named.cut ? PL.regular_sets : POOL_SETS;
            for (int step = 1; step <= PL.nsets; step++) {
                int i = (PL.cur + step) % PL.nsets;
                if (!sampler_set_allowed(i, limit) || !PL.sets[i]) continue;
                uint64_t prior = PL.set_fence[i];
                if (!__atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE)) {
                    index = i;
                    break;
                }
                if (prior < ex->fence && prior <= vk_sync_issued() && (!wait || prior < wait)) wait = prior;
            }
            if (index < 0 && spare >= 0 && !__atomic_load_n(&sampler_sets[spare].lease.users, __ATOMIC_ACQUIRE)) {
                index = spare;
                indirect_pool.spare_used++;
            }
            if (index < 0 && !wait && limit == POOL_SETS) index = sampler_overflow_admit(1);
            if (index < 0) {
                if (!wait) rt_fatal("vk: descriptor bank admission changed after the original operation began");
                PL.waits++;
                plat_mutex_unlock(&pool_mt);
                const uint64_t bank_wait_at = route_cadence_on ? kern_now_ns() : 0;
                if (!ROUTE_CALL(ROUTE_WAIT, vk_sync_fence_wait(wait, UINT64_MAX)))
                    rt_fatal("vk: sampler descriptor retirement wait was not handed");
                if (bank_wait_at) route_cadence_add(CAD_BANK_WAIT_NS, kern_now_ns() - bank_wait_at);
                uint64_t upload_submitted, upload_completed;
                vk_upload_progress(&upload_submitted, &upload_completed);
                vk_texture_uses_complete(wait, upload_completed);
                ROUTE_CALL(ROUTE_LOCK, plat_mutex_lock(&pool_mt));
                continue;
            }
        }
        int replay = named.replay;
        uint32_t cold = named.cold;
        int named_images = named.cut != NULL;
        if (named_images) named_table_install(ex, index, &named);
        else {
            if (named_table.installed) { named_table_forget(); PL.wanted_reconcile = 1; }
            if (index != PL.cur || !same || changing_image) pool_sync(ex, index);
        }
        if (!PL.publication[index]) rt_fatal("vk: bindless set has no image publication");
        if (!sampler_publication_match(index, &wanted)) {
            ROUTE_CALL(ROUTE_LOCK, vk_texture_lock());
            sampler_publication_install(index, &wanted);
            vk_texture_unlock();
        }
        named_marks_prepare(index, named_images, (uint32_t)info->pool & ((1u << VK_POOL_KINDS) - 1u));
        const int new_hold = !__atomic_load_n(&sampler_sets[index].lease.users, __ATOMIC_ACQUIRE);
        if (PL.direct_mask & (1u << index)) {
            PL.direct_idle[index] = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) + NAMED_DIRECT_IDLE;
            PL.direct_used += new_hold;
        }
        uint64_t part = sampler_publication_bind(index, info, ex, 1);
        if (!named_images && pool_compatibility_live && rt_knob("POOL_COMPATIBILITY_OBS", "0")) {
            static unsigned reports[2];
            const unsigned world = frame_step_world_us() >= 0;
            if (reports[world] < 4) {
                const RcRegistryPosition position = vk_exec_resource_position();
                const NvnTexturePoolIdentity pool = nvn_texture_pool_publication_identity(ex->tex_pool);
                reports[world]++;
                rt_log("resource-core pool-compatibility selected world=%u scene=%llu ordinal=%llu part=%llu "
                       "set=%u authored_pool=%llu live_views=%u", world, (unsigned long long)position.scene,
                    (unsigned long long)position.ordinal, (unsigned long long)part, (unsigned)index,
                    (unsigned long long)pool.incarnation, pool_compatibility_live);
            }
        }
        named_table_bind(ex, info, index, part, replay, cold);
        sampler_pool_observer_bind(ex, index, PL.sets[index]);
        pool_domain_bind_set(ex, (unsigned)index, PL.sets[index]);
        VkDescriptorSet set = PL.sets[index];
        nvn_sampler_authored_release(wanted.authored);
        sampler_compatibility_release(wanted.compatibility);
        sampler_overflow_collect(index);
        if (new_hold) sampler_descriptor_pressure_update();
        if (continued) {
            static unsigned reported;
            if (reported++ < 128)
                rt_log("resource-core descriptor-prefix replay scene=%llu ordinal=%llu queue_point=%llu part=%llu set_index=%u",
                    (unsigned long long)draw->table_prefix_at.scene, (unsigned long long)draw->table_prefix_at.ordinal,
                    (unsigned long long)draw->table_prefix_point, (unsigned long long)part, (unsigned)index);
            if (draw->table_prefix_cut) {
                ROUTE_CALL(ROUTE_LOCK, vk_texture_lock());
                vk_texture_table_cut_release_locked(draw->table_prefix_cut);
                vk_texture_unlock();
                draw->table_prefix_cut = NULL;
            }
            table_prefix_release_base(draw);
            draw->table_prefix = TABLE_PREFIX_IDLE;
            draw->table_prefix_at = (RcRegistryPosition){0};
            draw->table_prefix_point = 0;
        }
        plat_mutex_unlock(&pool_mt);
        plat_mutex_unlock(&named_table_planning);
        return set;
    }
}

static int mesh_ring_make(void);

// A parallel group already receives the unsealed set at its start. If the pending writes, ring cursor and
// resource versions all match the completed update, publishing it again requires no new update or version.
static int pool_group_set_current(uint64_t fence) {
    if (PL.sealed || PL.cur_fence != fence || !PL.set || pool_nw || pool_retry.count ||
        PL.set_synced[PL.cur] != PL.logn || PL.publication_exhausted) return 0;
    uint64_t generation = vk_exec_pool_generation();
    return generation && generation < UINT64_MAX && generation == PL.completed_generation && pool_current();
}

uint32_t vk_exec_draw_group_begin(VkExec *ex, VkExecPoolView *pool) {
    dummies_init();
    if (vk_ctx()->has_mesh_shader && !vk_ctx()->mesh_fallback) mesh_ring_make();   // the chunks' indirect mesh draws
    if (!__atomic_load_n(&LIM.ubo_max, __ATOMIC_ACQUIRE)) limits_init();
    if (pool_on()) {
        int lk = vk_exec_shared();   // earlier groups may still record (NX2NAVI_REPLAY_PIPE)
        if (lk) RWT_REGION_CALL(RWT_REGION_POOL_LOCK, plat_mutex_lock(&pool_mt));
        if (!named_table.installed && !nvn_texture_pool_publication_identity(ex->tex_pool).incarnation &&
            PL.cur_fence == ex->fence && !PL.sealed) {   // existing work only; no speculative first-set creation
            const int current = pool_group_set_current(ex->fence);
            const int writable = !__atomic_load_n(&sampler_sets[PL.cur].lease.users, __ATOMIC_ACQUIRE);
            if (current) {
                DrawCtx *cx = ex->dc ? ex->dc : dc;
                cx->pool_stats.group_current++;
            } else if (writable) pool_sync(ex, PL.cur);
            if (current || writable)
                vk_pool_view_publish(pool, PL.set, PL.cur_fence, PL.completed_generation, PL.kinds, pool_retry.count);
        }
        if (lk) plat_mutex_unlock(&pool_mt);
    }
    return UPD.fence == ex->fence ? UPD.n : 0;
}

static void pool_sync(VkExec *ex, int index) {
    RWT_REGION(work_sync, RWT_REGION_POOL_SYNC);
    uint64_t published = vk_exec_pool_generation();
    __atomic_store_n(&pool_ready_generation, 0, __ATOMIC_RELEASE);
    if (!PL.layout) vk_pool_set_layout();
    uint64_t from = 0, pre = PL.logn;
    int took = PL.cur_fence != ex->fence;
    int switched = RWT_REGION_CALL(RWT_REGION_POOL_TAKE, pool_take_set(ex, &from, index));   // every submission its own set, before the shortcut
    if (PL.sealed) {
        // pool_take_set leaves a set sealed only for the same fence when pool_current proves it unchanged. No
        // descriptor write or ownership change occurred, so its immutable group publication remains valid.
        // Keep the zero/take ordering: readers cannot accept a view while the current-state check is in progress.
        if (published && published < UINT64_MAX && published == PL.completed_generation && !PL.publication_exhausted)
            __atomic_store_n(&pool_ready_generation, published, __ATOMIC_RELEASE);
        else pool_sync_complete();
        return;
    }
    if (__atomic_load_n(&sampler_sets[PL.cur].lease.users, __ATOMIC_ACQUIRE))
        rt_fatal("vk: updating a leased compatibility descriptor set");
    uint64_t t0 = kern_now_ns(), f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (f != PL.frame) PL.frame = f, PL.frame_ns = 0;
    pool_sync_entries(ex);
    uint64_t t1 = kern_now_ns();
    PL.sync_ns += t1 - t0;
    PL.frame_ns += t1 - t0;
    if (switched) {
        RWT_REGION(work_catch, RWT_REGION_POOL_CATCH);
        RWT_REGION_CALL(RWT_REGION_TEXTURE_LOCK, vk_texture_lock());
        pool_catch_up(from, pre);   // what the other sets got since; this sync's own writes went into it already
        vk_texture_unlock();
        PL.catch_ns += kern_now_ns() - t1;
    }
    PL.set_synced[PL.cur] = PL.logn;
    // A set taken and up to date (with one set, the refresh above wrote into it directly), counted only when this sync
    // left no slot behind: once the frame's creation time is spent, pool_refill skips a slot it left earlier in the frame
    // and pool_sync_entries may return before the walk, and such a slot keeps its old view in this set with nothing in
    // the log, so the takes after it would not carry the change into the other sets. After a counted take, every slot
    // change made before it is in this set and in the log; vk_texture.c retire_sweep frees a retired image only after
    // more than VK_POOL_SETS of them, so no set of the ring still holds its view.
    if (took && !PL.retry) __atomic_fetch_add(&pool_takes, 1, __ATOMIC_RELEASE);
    pool_sync_complete();
}

typedef struct { VkExec *ex; uint32_t used; int n, retry, spent; } PoolDirty;

// A slot whose token changed: filled, or noted as left (pool_defer). With the frame's creation time spent (spent), a
// slot left earlier in the frame is not looked up again. A left slot holds the stand-ins (its lookup resolved to
// nothing), and a fill clears the note: kept, a slot left and then filled in the same frame was skipped later in that
// frame with the filled texture's view still in the set, also after that texture was destroyed (a released one dropped,
// one evicted), and a shader sampling the slot read freed memory.
static int pool_refill(VkExec *ex, uint32_t id, uint32_t used, uint64_t t, int spent) {
    int diagnostic=(rt_trace&RT_TRACE_PERF)!=0,after_skip=diagnostic && pool_diag_skipped((int)id,used);
    if(diagnostic){pool_diag.attempts++;pool_diag.skip_attempts+=(uint64_t)after_skip;}
    uint32_t mark = (uint32_t)PL.frame + 1;
    if (!vk_pool_retry_attempt(&pool_retry, id)) return 0;   // this sync already left the slot pending
    if (spent && pool_defer[id] == mark) {
        vk_pool_retry_add(&pool_retry, id);
        if (pool_retry.count > pool_retry_peak) __atomic_store_n(&pool_retry_peak, pool_retry.count, __ATOMIC_RELAXED);
        return PL.n_defer_skips++, 0;
    }
    uint64_t before=diagnostic?pool_diag_image_changes[id]:0;
    int filled=pool_fill(ex, id, used, t);
    if(diagnostic) {
        int changed=before!=pool_diag_image_changes[id];
        pool_diag.fills++;pool_diag.changed+=(uint64_t)changed;pool_diag.unchanged+=(uint64_t)!changed;
        pool_diag.incomplete+=(uint64_t)!filled;
        if(after_skip){pool_diag.skip_fills++;pool_diag.skip_changed+=(uint64_t)changed;pool_diag.skip_unchanged+=(uint64_t)!changed;}
    }
    if (filled) {
        pool_defer[id] = 0;
        vk_pool_retry_remove(&pool_retry, id);
        return 1;
    }
    pool_defer[id] = mark;
    vk_pool_retry_add(&pool_retry, id);
    if (pool_retry.count > pool_retry_peak) __atomic_store_n(&pool_retry_peak, pool_retry.count, __ATOMIC_RELAXED);
    return 0;
}

static int pool_association_current(uint32_t owner,uint32_t kinds) {
    PoolAssociation *a=pool_associations[owner-1];
    if(!a)return 0;
    VkSlotGroup *g=vk_texture_group_locked((int)a->group);
    uint64_t token=vk_texture_slot_token((int)a->representative);
    int valid=a->generation && a->generation==pool_member_generation() && (a->kinds&kinds)==kinds &&
        g->incarnation==a->incarnation && g->association==owner &&
        vk_texture_slot_group_locked((int)a->representative)==(int)a->group &&
        (uint32_t)(token>>32)==a->registration && (uint32_t)token==a->agen;
    if(!valid){a->generation=0;pool_association_schedule(owner);}
    return valid;
}
static int pool_association_member(uint32_t id,uint32_t kinds) {
    uint32_t owner=pool_association_slot[id].owner;
    if(!owner)return -1;
    PoolAssociation *a=pool_associations[owner-1];
    uint64_t token=vk_texture_slot_token((int)id);
    VkSlotGroup *g=vk_texture_group_locked((int)a->group);
    if((uint32_t)(token>>32)!=pool_association_slot[id].registration ||
       vk_texture_slot_group_locked((int)id)!=(int)a->group || g->incarnation!=a->incarnation) {
        pool_association_detach(id);return -1;
    }
    if(pool_association_slot[id].installed!=a->version) {
        a->install_pending=1;a->generation=0;pool_association_schedule(owner);return 0;
    }
    return pool_association_current(owner,kinds);
}
static void pool_association_install(uint32_t owner,uint32_t id,uint32_t kinds) {
    PoolAssociation *a=pool_associations[owner-1];
    if(pool_association_slot[id].owner!=owner) {
        pool_association_detach(id);
        pool_association_slot[id].owner=owner;
        pool_association_slot[id].next=a->head;
        if(a->head)pool_association_slot[a->head-1].previous=id+1;
        a->head=id+1;a->count++;a->active+=id<(uint32_t)pool_frontier_state.count;
    }
    for(uint32_t k=0;k<VK_POOL_KINDS;k++)if(kinds>>k&1)pool_set_compatibility_image(k,id,a->image[k],a->view[k]);
    pool_hold(id,0); // The group owns this selector association; each descriptor set still owns its exact images.
    pool_unres(id,1);pool_defer[id]=0;vk_pool_retry_remove(&pool_retry,id);
    PL.tok[id]=vk_texture_slot_token((int)id);PL.ps[id].stamp=0;PL.ps[id].fmask=0;
    pool_association_slot[id].registration=(uint32_t)(PL.tok[id]>>32);
    pool_association_slot[id].installed=a->version;
    memset(&pool_member[id],0,sizeof pool_member[id]);pool_member_schedule(id);
    pool_association_installed++;
}
static int pool_association_install_existing(uint32_t id,uint32_t kinds) {
    int group=vk_texture_slot_group_locked((int)id);
    if(group<0){pool_association_detach(id);return 0;}
    VkSlotGroup *g=vk_texture_group_locked(group);uint32_t owner=g->association;
    if(!owner || owner>pool_association_next || !pool_associations[owner-1])return 0;
    PoolAssociation *a=pool_associations[owner-1];
    if(!vk_texture_group_member_locked(group,a->incarnation,(int)id) || !pool_association_current(owner,kinds))return 0;
    if(pool_association_slot[id].owner!=owner || pool_association_slot[id].installed!=a->version ||
       pool_association_slot[id].registration!=(uint32_t)(vk_texture_slot_token((int)id)>>32))
        pool_association_install(owner,id,kinds);
    return 1;
}
static int pool_association_refresh(VkExec *ex,int group,uint32_t kinds,int count,int spent) {
    VkSlotGroup *g=vk_texture_group_locked(group);uint64_t incarnation=g->incarnation;
    uint32_t owner=g->association;
    if(owner && (owner>pool_association_next || !pool_associations[owner-1] ||
       pool_associations[owner-1]->incarnation!=incarnation)){g->association=0;owner=0;}
    if(owner && pool_association_current(owner,kinds))return 1;
    int rep=g->head;
    while(rep>=count && rep>=0)rep=vk_texture_group_next_locked(rep);
    if(rep<0 || !incarnation || g->n<2 || !vk_texture_group_member_locked(group,incarnation,rep))goto individual;
    if(!pool_refill(ex,(uint32_t)rep,kinds,vk_texture_slot_token(rep),spent))goto individual;
    g=vk_texture_group_locked(group);
    if(g->incarnation!=incarnation)goto individual;
    VkImage expected=VK_NULL_HANDLE;
    for(uint32_t k=0;k<VK_POOL_KINDS;k++)if(kinds>>k&1) {
        VkImage image=PL.image[(size_t)k*VK_POOL_TEX+(uint32_t)rep];
        if(image && expected && image!=expected)goto individual;
        if(image)expected=image;
    }
    uint32_t entry=0;
    if(!vk_texture_group_direct_locked(group,incarnation,rep,expected,&entry))goto individual;
    PoolAssociation *a=owner?pool_associations[owner-1]:NULL;
    if(!a) {
        unsigned reachable=0;
        for(int id=g->head;id>=0 && reachable<2;id=vk_texture_group_next_locked(id))
            reachable+=id<count && vk_texture_group_member_locked(group,incarnation,id);
        if(reachable<2 || (!pool_association_unused && pool_association_next==VK_POOL_TEX))goto individual;
        a=calloc(1,sizeof *a);if(!a)goto individual;
        if(pool_association_unused){owner=pool_association_unused;pool_association_unused=pool_association_free[owner-1];}
        else owner=++pool_association_next;
        pool_associations[owner-1]=a;a->group=(uint32_t)group;a->incarnation=incarnation;
        g->association=owner;pool_association_created++;
    }
    int changed=!a->version || a->entry!=entry || (a->kinds&kinds)!=kinds;
    for(uint32_t k=0;k<VK_POOL_KINDS;k++)if(kinds>>k&1) {
        size_t at=(size_t)k*VK_POOL_TEX+(uint32_t)rep;
        changed|=a->image[k]!=PL.image[at] || a->view[k]!=PL.view[at];
    }
    if(changed && pool_association_version==UINT64_MAX)goto individual;
    if(a->entry!=entry){vk_texture_pool_hold_locked(a->entry,entry);a->entry=entry;}
    a->representative=(uint32_t)rep;
    uint64_t token=vk_texture_slot_token(rep);
    a->registration=(uint32_t)(token>>32);a->agen=(uint32_t)token;
    a->kinds=changed?kinds:a->kinds|kinds;
    a->generation=pool_member_generation();
    if(!a->generation)goto individual;
    if(changed) {
        a->version=++pool_association_version;pool_association_changed++;
        for(uint32_t k=0;k<VK_POOL_KINDS;k++)if(kinds>>k&1) {
            size_t at=(size_t)k*VK_POOL_TEX+(uint32_t)rep;a->image[k]=PL.image[at];a->view[k]=PL.view[at];
        }
    } else pool_association_renewed++;
    if(changed || a->install_pending) {
        // A changed selection installs one complete version. Prefix growth also installs any retained alias
        // left at an older version while it was unreachable; it cannot borrow the group's newer proof alone.
        for(int id=g->head;id>=0;id=vk_texture_group_next_locked(id))if(id<count &&
            vk_texture_group_member_locked(group,incarnation,id) && (changed ||
            pool_association_slot[id].owner!=owner || pool_association_slot[id].installed!=a->version ||
            pool_association_slot[id].registration!=(uint32_t)(vk_texture_slot_token(id)>>32)))
            pool_association_install(owner,(uint32_t)id,kinds);
        a->install_pending=0;
    } else {
        pool_association_install_existing((uint32_t)rep,kinds);
    }
    pool_hold((uint32_t)rep,0); // Representative preparation may have reacquired its old per-slot activity hold.
    if(vk_texture_slot_token(rep)!=token || a->generation!=pool_member_generation())goto individual;
    pool_association_schedule(owner);return 1;
individual:
    if(owner && owner<=pool_association_next && pool_associations[owner-1])pool_association_release(owner);
    return 0;
}

static void pool_dirty_slot(int id, void *arg) {   // vk_texture_dirty_slots_locked: a slot whose token may have changed
    PoolDirty *d = arg;
    PL.n_visit++;
    if (id >= d->n) return;
    if(pool_association_install_existing((uint32_t)id,d->used))return;
    uint64_t t = vk_texture_slot_token(id);
    if (t == PL.tok[id] && !vk_pool_retry_has(&pool_retry, (uint32_t)id) && pool_slot_binding_current((uint32_t)id,d->used)) return;
    PL.n_refill++;
    if (t >> 32 != PL.tok[id] >> 32) PL.n_by_reg++;
    else PL.n_by_addr++;
    if (pool_refill(d->ex, (uint32_t)id, d->used, t, d->spent)) PL.tok[id] = t;
    else d->retry++;
}

// Every entry as the slots, kinds and samplers are now (pool_sync_entries has nothing to write).
static int pool_current(void) {
    RWT_REGION(work_current, RWT_REGION_POOL_CURRENT);
    uint64_t authority = rc_registry_authority_epoch(rc_registry_runtime());
    return !PL.wanted_reconcile && !PL.set_rebuild[PL.cur] && PL.publication[PL.cur] && pool_order_current() && authority && authority == PL.authority && PL.ready && !PL.retry && __atomic_load_n(&vk_pool_kinds_used, __ATOMIC_RELAXED) == PL.kinds &&
           vk_texture_slots_gen() == PL.gen && vk_texture_epoch() == PL.epoch && vk_sampler_gen() == PL.sgen;
}

// NX2NAVI_POOL_GROUP=1 (default), 0, ab: a dirty bucket's slot groups (vk_texture.c) are walked whole. The members of a
// group resolve alike, so once a walk of the group brought every member to the current resolution (every fill done, an
// entry for each) they all hold the same views, and later the group is left alone when its first member still holds the
// current resolution: its token did not change (its views are what that token resolves to), or its refill wrote nothing.
// A slot that joined since is at the tail and refilled on its own (its registration's entry on the dirty ring).
// The members keep their older tokens: their views are what those tokens resolved to, and what the current ones do.
// (Comparing the memo's stamps instead left half the groups to their members: the memo's entries are shared between
// hashes, so the same views came back under a new stamp.)
static int pool_group(void) {
    static int mode = -1;
    if (mode < 0) mode = rt_knob("POOL_GROUP", "1");
    return RT_KNOB_ON(mode);
}

// NX2NAVI_POOL_GROUP_CHECK=1: a group left alone is walked member by member all the same, and the writes that walk
// makes are counted (none when the rule holds; the pool log's slot groups line), but for the members registered since
// their last fill: their registration's entry on the dirty ring refills them in the same walk (counted apart).
static int pool_group_check(void) {
    static int on = -1;
    if (on < 0) on = rt_knob("POOL_GROUP_CHECK", "0") == 1;   // a diagnosis: no settings row
    return on;
}

static void pool_dirty_group(int g, void *arg) {
    PoolDirty *d = arg;
    if(pool_association_refresh(d->ex,g,d->used,d->n,d->spent))return;
    uint64_t chk = 0;
    VkSlotGroup *G = vk_texture_group_locked(g);
    int rep = G->head;
    PL.n_gwalk++;
    if (!G->stamp) PL.n_gnouni++;
    if (G->stamp && (G->fmask & d->used) == d->used && rep >= 0 && rep < d->n && !PL.unres_on[rep]) {
        uint64_t t = vk_texture_slot_token(rep);
        int same = t == PL.tok[rep] && !vk_pool_retry_has(&pool_retry, (uint32_t)rep);
        if (!same) {   // the first member's refill: nothing written, an entry found, its token taken
            uint64_t l0 = PL.logn;
            PL.n_grep++;
            pool_dirty_slot(rep, arg);
            same = PL.tok[rep] == t && PL.logn == l0 && !PL.unres_on[rep] &&
                   !vk_pool_retry_has(&pool_retry, (uint32_t)rep);
            if (!same) PL.n_gchanged++;
        }
        if (same) {
            pool_diag_skip(g,d->used,t);
            PL.n_gskip++, PL.n_gskip_slots += (uint64_t)G->n;
            if (!pool_group_check()) return;
            chk = PL.logn + 1;
        }
    }
    int r0 = d->retry, uni = 1;   // member by member: then all hold the current resolution, unless a fill was left
    d->retry = 0;
    for (int id = G->head; id >= 0; id = vk_texture_group_next_locked(id)) {
        if (id >= d->n) continue;   // outside the pool
        if (chk) {   // the check: a member registered since its last fill is refilled by its own entry anyway
            uint64_t l0 = PL.logn;
            int pending = vk_texture_slot_token(id) >> 32 != PL.tok[id] >> 32;
            pool_dirty_slot(id, arg);
            if (PL.logn != l0) {
                if (pending) PL.n_gchk_pending += PL.logn - l0;
                else PL.n_gchk_writes += PL.logn - l0, PL.n_gchk_bad++;
            }
        } else {
            pool_dirty_slot(id, arg);
        }
        if (PL.unres_on[id] || vk_pool_retry_has(&pool_retry, (uint32_t)id)) uni = 0;
    }
    if (d->retry) uni = 0;
    d->retry |= r0;
    G = vk_texture_group_locked(g);
    G->stamp = (uint32_t)uni, G->fmask = uni ? d->used : 0;
    if (chk && PL.n_gchk_bad) PL.n_gchk_groups++, PL.n_gchk_bad = 0;
}

static void pool_reconcile_wanted(VkExec *ex, uint32_t used, int n) {
    // A discarded manifest covers the entire table, including currently inactive kinds and old high slots.
    // Replace those entries with stand-ins without consulting sources; only currently reachable slots consume
    // the normal creation budget. A failed source becomes an explicit retry, never an old unowned raw view.
    pool_reclaim_sweeps++;
    for (uint32_t id = 0; id < VK_POOL_TEX; id++) {
        uint32_t inactive = id < (uint32_t)n ? 0xffffu & ~used : 0xffffu;
        if (inactive) pool_fill(ex, id, inactive, 0);
        if (id >= (uint32_t)n) {
            PL.tok[id] = 0; pool_defer[id] = 0;
            vk_pool_retry_remove(&pool_retry, id);
            continue;
        }
        uint64_t token = vk_texture_slot_token((int)id);
        if (pool_fill(ex, id, used, token) && !vk_texture_deferred()) {
            PL.tok[id] = token; pool_defer[id] = 0;
            vk_pool_retry_remove(&pool_retry, id);
        } else {
            pool_defer[id] = (uint32_t)PL.frame + 1;
            vk_pool_retry_add(&pool_retry, id);
        }
    }
    PL.dirty_pos = vk_texture_dirty_pos_locked();
    vk_texture_groups_unstamp_locked();
    PL.wanted_reconcile = 0;
}

static void pool_sync_entries(VkExec *ex) {
    RWT_REGION(work_entries, RWT_REGION_POOL_ENTRIES);
    if((rt_trace&RT_TRACE_PERF) && !++pool_diag_sync) {
        memset(pool_diag_groups,0,sizeof pool_diag_groups);pool_diag_sync=1;
    }
    uint32_t used = __atomic_load_n(&vk_pool_kinds_used, __ATOMIC_RELAXED);
    uint32_t gen = vk_texture_slots_gen(), ep = vk_texture_epoch(), sg = vk_sampler_gen();
    uint64_t authority = rc_registry_authority_epoch(rc_registry_runtime());
    int order_changed=!pool_order_current();
    int authority_changed = !authority || authority != PL.authority;
    // Crossing an already-declared producer changes which member receipts are usable. It is not a new global
    // memory event: validate/refill those members below, without replaying the whole legacy dependency walk.
    // Authority events likewise invalidate cheap member receipts first; unrelated producers do not require
    // re-resolving members whose per-source revision and actual prepared material remain valid.
    if (!PL.wanted_reconcile && !authority_changed && !order_changed && PL.ready && !PL.retry && used == PL.kinds && gen == PL.gen && ep == PL.epoch && sg == PL.sgen) return;
    int spent = pool_create_ns() && PL.frame_ns >= pool_create_ns();   // this frame creates nothing more
    if (!PL.wanted_reconcile && !authority_changed && !order_changed && spent && PL.ready && used == PL.kinds && gen == PL.gen && ep == PL.epoch && sg == PL.sgen) return;   // left slots only
    RWT_REGION_CALL(RWT_REGION_TEXTURE_LOCK, vk_texture_lock());
    vk_texture_pool_ctx(1);   // these lookups are the pool's own: a texture evicted by disuse keeps its stand-in
    vk_pool_retry_begin(&pool_retry);
    uint32_t fresh = used & ~PL.kinds;
    int n = vk_texture_slot_count_locked();
    if (n > VK_POOL_TEX) n = VK_POOL_TEX;
    if (!PL.ready) {   // every entry a stand-in first: partially bound arrays are still read out of range by guests
        PL.all = 1;
        for (uint32_t id = 0; id < VK_POOL_TEX; id++) pool_fill(ex, id, 0xffffu, 0);
        pool_flush();
        PL.all = 0;
        PL.ready = 1, PL.sgen = 0;
    }
    vk_texture_pool_work_begin_locked(pool_creation_deadline());
    int retry = 0;   // slots whose texture the creation budget left: filled again by the next sync
    if (PL.wanted_reconcile) {
        pool_reconcile_wanted(ex, used, n);
    } else if (fresh || gen != PL.gen || ep != PL.epoch || PL.retry) {
        PL.n_frame_stops += (uint64_t)spent;
        // Service old unfinished refills before new dirty discoveries can consume the creation budget. The token
        // is read again, so a reused slot never carries its previous registration into the new pool snapshot.
        uint32_t pending = pool_retry.count;
        DrawCtx *cx = ex->dc ? ex->dc : dc;
        for (uint32_t i = 0; i < pending && pool_retry.count; i++) {
            uint32_t id = vk_pool_retry_rotate(&pool_retry);
            if (id >= (uint32_t)n) { vk_pool_retry_remove(&pool_retry, id); continue; }
            uint64_t t = vk_texture_slot_token((int)id);
            PL.n_refill++;
            cx->pool_stats.retry_attempts++;
            if (pool_refill(ex, id, used, t, spent)) PL.tok[id] = t, cx->pool_stats.retry_success++;
        }
        // Only a slot change since the last sync (no new kinds, no new submission, nothing left over): the slots that
        // changed (vk_texture_dirty_slots_locked), not the whole table. With NX2NAVI_POOL_FAST (default on) a new
        // submission too: its freshness check goes through the entries the slots resolved to and the slots that
        // resolved to none (vk_texture_pool_fresh_locked, pool_unres), not every slot.
        PoolDirty pd = {ex, used, n, 0, spent};
        int newep = ep != PL.epoch;
        uint64_t v0 = PL.n_visit, f0 = PL.n_refill, w0 = kern_now_ns();
        int grp = pool_group();
        if (grp && !PL.gmode) vk_texture_groups_unstamp_locked();   // members were refilled one by one meanwhile
        PL.gmode = grp;
        int walked = !fresh && (!newep || pool_fast()) && PL.dirty_pos &&
                     vk_texture_dirty_slots_locked(&PL.dirty_pos, pool_dirty_slot, grp ? pool_dirty_group : NULL, &pd);
        if (walked) {
            int at = newep ? 0 : 1;
            PL.n_walk[at]++, PL.walk_visit[at] += PL.n_visit - v0, PL.walk_refill[at] += PL.n_refill - f0;
            PL.walk_ns[at] += kern_now_ns() - w0;
        }
        retry = pd.retry;
        if (walked && newep) {
            uint64_t te = kern_now_ns();
            PL.n_ep_ent += (uint64_t)vk_texture_pool_fresh_locked();
            // The slots without an entry are over storage the guest has not mapped (stale descriptors, 1,160 in
            // Kokiri Forest): looked up again when the mapping changed, while a lookup is left for the creation budget,
            // and every 8th submission for the rest (an entry whose creation failed, an image at their address that
            // took GPU content since: slot_resolve's alias rule)
            uint32_t mg = mem_map_gen();
            uint64_t tu = kern_now_ns();
            int walk_unres = mg != PL.unres_mg || PL.unres_more || !(PL.n_ep & 7);
            if (walk_unres) PL.unres_mg = mg, PL.n_unres_walks++, vk_texture_create_deferred_locked();
            for (int i = 0; walk_unres && i < PL.nunres;) {
                int id = PL.unres[i];
                uint64_t t = PL.unres_on[id] ? vk_texture_slot_token(id) : 0;
                int r = t && t == PL.tok[id] ? vk_texture_slot_retry_locked(id) : -1;
                if (r) {   // resolves now (an entry it made changes its token: refilled), was refilled since, or
                    PL.unres_on[id] = 0;   // resolves to none until its token changes (the refill lists it again)
                    PL.unres_in[id] = 0;
                    PL.unres[i] = PL.unres[--PL.nunres];
                    continue;
                }
                i++;
            }
            if (walk_unres) PL.unres_more = vk_texture_create_deferred_locked();
            PL.unres_ns += kern_now_ns() - tu;
            PL.n_ep++, PL.ep_ns += kern_now_ns() - te;
        }
        if (!walked) PL.dirty_pos = vk_texture_dirty_pos_locked();
        uint64_t tw = walked ? 0 : kern_now_ns();
        for (int id = 0; id < n && !walked; id++) {   // slots past n were never registered: stand-ins since the first sync
            uint64_t t = vk_texture_slot_token(id);
            if (t != PL.tok[id] || vk_pool_retry_has(&pool_retry, (uint32_t)id)) {
                PL.n_refill++;
                if (t >> 32 != PL.tok[id] >> 32) PL.n_by_reg++;
                else PL.n_by_addr++;
                if (pool_refill(ex, (uint32_t)id, used, t, spent)) PL.tok[id] = t;
                else retry++;
            } else if (t && fresh) {
                // A new kind needs a recorded retry too; the token itself does not change when kinds grow.
                if (pool_refill(ex, (uint32_t)id, used, t, spent)) PL.tok[id] = t;
                else retry++;
            } else if (t && newep) {
                PL.n_fresh++;
                vk_texture_by_id_locked(id, NULL, NULL);   // the submit's freshness check
            }
        }
        if (!walked) {
            PL.n_slots += (uint64_t)n, PL.n_full++, PL.full_ns += kern_now_ns() - tw;
            vk_texture_groups_unstamp_locked();   // the walk over every slot refilled members one by one
        }
    }
    // Maintenance may prepare changed physical contents, but has no draw position at which to repair read
    // permissions. pool_order_publish leaves its publication uncertified. The first actual consumer drains
    // pending changes and proves its own position; refilling every member here cannot grant that permission.
    if((order_changed || authority_changed) && rc_registry_position_valid(vk_exec_resource_position())) {
        RWT_REGION(work_due, RWT_REGION_POOL_DUE);
        uint32_t pending=0;
        if(pool_frontier_prepare(used,n)) {
            uint32_t groups=0;
            while(pool_association_frontier.count) {
                uint32_t owner=pool_association_frontier.ids[0]+1;
                pool_association_work[groups++]=owner;
                vk_pool_frontier_remove(&pool_association_frontier,owner-1);
            }
            for(uint32_t i=0;i<groups;i++) {
                uint32_t owner=pool_association_work[i];PoolAssociation *a=pool_associations[owner-1];
                if(!a)continue;
                VkSlotGroup *g=vk_texture_group_locked((int)a->group);
                if(g->incarnation!=a->incarnation)pool_association_release(owner);
                else pool_association_refresh(ex,(int)a->group,used,n,spent);
            }
            RcRegistryPosition position=vk_exec_resource_position();
            // Drain first so a failed preparation cannot retry itself indefinitely in this update.
            while(pool_frontier.count) {
                uint32_t id=pool_frontier.ids[0];
                if(pool_frontier.deadline[id]>position.ordinal)break;
                pool_frontier_work[pending++]=id;vk_pool_frontier_remove(&pool_frontier,id);
            }
        } else {
            // Racing external changes or a poisoned authority cannot certify the sparse index. Preserve the
            // conservative per-member resolution path; publication will still refuse an unproved aggregate.
            for(int id=0;id<n;id++)pool_frontier_work[pending++]=(uint32_t)id;
        }
        pool_frontier_due+=pending;
        for(uint32_t i=0;i<pending;i++) {
            uint32_t id=pool_frontier_work[i];
            if(PL.tok[id] && !pool_slot_binding_current(id,used)) {
                uint64_t token=vk_texture_slot_token(id);PL.n_visit++;PL.n_refill++;pool_member_refills++;
                if(pool_refill(ex,id,used,token,spent))PL.tok[id]=token;
            }
            pool_slot_binding_receipt(id,used,NULL);
            pool_member_schedule(id);
        }
    }
    retry = (int)pool_retry.count;
    PL.retry = retry != 0;   // all unfinished slots, including ones not changed in the current dirty-log window
    pool_note_load((uint32_t)retry, PL.frame);
    pool_flush();
    vk_texture_pool_work_end_locked();
    vk_texture_pool_ctx(0);
    vk_texture_unlock();
    PL.kinds = used, PL.gen = gen, PL.epoch = ep, PL.sgen = sg, PL.authority = authority;
}

// ---- depth twins: colour images under a compare sampler in a compute shader
// NX2navi's compute passes sample an R32_SFLOAT texture through a shadow sampler. Maxwell compares any single-channel
// float or unorm texel; Vulkan only formats with SAMPLED_IMAGE_DEPTH_COMPARISON (VUID-vkCmdDispatch-None-06479), which
// AMD's drivers do not give R32_SFLOAT, so the result there is undefined. Such an image gets a depth twin of the same
// size and bits (R32_SFLOAT -> D32_SFLOAT, R16_UNORM -> D16_UNORM), copied through a buffer right before each dispatch
// that samples it (a dispatch is outside any render pass), and the dispatch samples the twin. Draws keep the colour
// image: a copy cannot go inside their pass.
// NX2NAVI_DEPTH_TWIN=0: off.
#define TWINS 8
typedef struct { VkImage src, img; VmaAllocation mem; VkImageView view[2]; uint32_t w, h, layers; VkFormat fmt; } Twin;
static Twin twins[TWINS];
static unsigned twin_next;
// op_dispatch*: the resources being bound are a dispatch's, on this thread (the replay workers record draws meanwhile)
static VkBuffer twin_buf;
static VmaAllocation twin_buf_mem;
static VkDeviceSize twin_buf_cap;

static void twin_free(void *arg) {   // completion thread, after the last submission that may sample it
    Twin *t = arg;
    VkCtx *c = vk_ctx();
    for (int k = 0; k < 2; k++)
        if (t->view[k]) vkDestroyImageView(c->device, t->view[k], NULL);
    vmaDestroyImage(c->vma, t->img, t->mem);
    free(t);
}

typedef struct { VkBuffer buf; VmaAllocation mem; } TwinBuf;
static void twin_buf_free(void *arg) {   // completion thread, after the last submission that may copy through it
    TwinBuf *b = arg;
    vmaDestroyBuffer(vk_ctx()->vma, b->buf, b->mem);
    free(b);
}

static VkFormat twin_format(const VkTexImage *img) {
    static int on = -1;
    if (on < 0) on = rt_knob("DEPTH_TWIN", "1");
    if (!on || (img->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || img->samples > 1 || img->depth > 1) return VK_FORMAT_UNDEFINED;
    VkFormat df = img->format == VK_FORMAT_R32_SFLOAT ? VK_FORMAT_D32_SFLOAT
                : img->format == VK_FORMAT_R16_UNORM  ? VK_FORMAT_D16_UNORM : VK_FORMAT_UNDEFINED;
    if (!df) return df;
    static int compares[2] = {-1, -1};   // per source format: the driver compares it as it is
    int i = df == VK_FORMAT_D16_UNORM;
    if (compares[i] < 0) {
        VkFormatProperties3 p3 = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
        VkFormatProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &p3};
        vkGetPhysicalDeviceFormatProperties2(vk_ctx()->phys, img->format, &p2);
        compares[i] = (p3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT) != 0;
        rt_log("vk_exec: %s under a compare sampler: %s", i ? "R16_UNORM" : "R32_SFLOAT",
               compares[i] ? "compared by the driver" : "sampled through a depth twin in compute passes");
    }
    return compares[i] ? VK_FORMAT_UNDEFINED : df;
}

static void twins_release(VkCtx *c) {
    for (int i = 0; i < TWINS; i++) {
        for (int k = 0; k < 2; k++)
            if (twins[i].view[k]) vkDestroyImageView(c->device, twins[i].view[k], NULL);
        if (twins[i].img) vmaDestroyImage(c->vma, twins[i].img, twins[i].mem);
    }
    memset(twins, 0, sizeof twins);
    if (twin_buf) vmaDestroyBuffer(c->vma, twin_buf, twin_buf_mem);
    twin_buf = VK_NULL_HANDLE, twin_buf_mem = NULL, twin_buf_cap = 0;
}

// The twin of img holding img's current texels, the copies recorded into ex->cb; NULL when img needs none or it cannot
// be made.
static Twin *twin_update(VkExec *ex, const VkTexImage *img) {
    VkFormat df = twin_format(img);
    if (!df) return NULL;
    VkCtx *c = vk_ctx();
    uint32_t bpp = df == VK_FORMAT_D32_SFLOAT ? 4 : 2, layers = img->layers ? img->layers : 1;
    VkDeviceSize bytes = (VkDeviceSize)img->width * img->height * layers * bpp;
    if (bytes > (64u << 20)) return NULL;
    if (bytes > twin_buf_cap) {   // one copy buffer, grown; the old one goes after the submission being recorded
        VkDeviceSize want = twin_buf_cap ? twin_buf_cap * 2 : 1u << 16;
        while (want < bytes) want *= 2;
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = want,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkBuffer nb;
        VmaAllocation nm;
        if (vmaCreateBuffer(c->vma, &bi, &ai, &nb, &nm, NULL) != VK_SUCCESS) return NULL;
        if (twin_buf) {
            TwinBuf *old = malloc(sizeof *old);
            if (!old) rt_fatal("vk: out of memory (depth twin)");
            *old = (TwinBuf){twin_buf, twin_buf_mem};
            vk_completion_add(vk_sync_issued() + 1, twin_buf_free, old);
        }
        twin_buf = nb, twin_buf_mem = nm, twin_buf_cap = want;
    }
    Twin *t = NULL;
    for (int i = 0; i < TWINS && !t; i++)
        if (twins[i].img && twins[i].src == img->image && twins[i].w == img->width && twins[i].h == img->height &&
            twins[i].layers == layers && twins[i].fmt == df)
            t = &twins[i];
    if (!t) {
        t = &twins[twin_next++ % TWINS];
        if (t->img) {   // the submission being recorded may still sample the replaced twin
            Twin *old = malloc(sizeof *old);
            if (!old) rt_fatal("vk: out of memory (depth twin)");
            *old = *t;
            vk_completion_add(vk_sync_issued() + 1, twin_free, old);
        }
        *t = (Twin){.src = img->image, .w = img->width, .h = img->height, .layers = layers, .fmt = df};
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = df,
                                .extent = {img->width, img->height, 1}, .mipLevels = 1, .arrayLayers = layers,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(c->vma, &ci, &ai, &t->img, &t->mem, NULL) != VK_SUCCESS) {
            *t = (Twin){0};
            return NULL;
        }
        for (int k = 0; k < 2; k++) {
            VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->img,
                                        .viewType = k ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, .format = df,
                                        .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, k ? layers : 1}};
            if (vkCreateImageView(c->device, &vi, NULL, &t->view[k]) != VK_SUCCESS) t->view[k] = VK_NULL_HANDLE;
        }
        static int nlog;
        if (nlog++ < 8)
            rt_log("vk_exec: depth twin %ux%ux%u %s for a compute pass's compare sampler", img->width, img->height,
                   layers, df == VK_FORMAT_D32_SFLOAT ? "D32_SFLOAT" : "D16_UNORM");
    }
    // The source's earlier writes and the twin's earlier readers before the copies; the twin's old texels are dropped.
    VkMemoryBarrier2 m0 = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
    VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .image = t->img, .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, layers}};
    VkDependencyInfo d0 = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &m0,
                           .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
    vkCmdPipelineBarrier2(ex->cb, &d0);
    VkBufferImageCopy src = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, layers},
                             .imageExtent = {img->width, img->height, 1}};
    vk_gpu_gap_note(VK_GAP_TWIN, (uint64_t)img->width * img->height);
    vkCmdCopyImageToBuffer(ex->cb, img->image, VK_IMAGE_LAYOUT_GENERAL, twin_buf, 1, &src);
    VkMemoryBarrier2 m1 = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT};
    VkDependencyInfo d1 = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &m1};
    vkCmdPipelineBarrier2(ex->cb, &d1);
    VkBufferImageCopy dst = {.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, layers},
                             .imageExtent = {img->width, img->height, 1}};
    vkCmdCopyBufferToImage(ex->cb, twin_buf, t->img, VK_IMAGE_LAYOUT_GENERAL, 1, &dst);
    // The twin's texels before the dispatch; the source's next writers and the buffer's next copy after these copies.
    VkMemoryBarrier2 m2 = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo d2 = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &m2};
    vkCmdPipelineBarrier2(ex->cb, &d2);
    ex->recorded += 5;
    return t;
}

// The image descriptor of slot h; in a dispatch, a compare-sampled colour image the driver cannot compare is swapped
// for its depth twin; in a pass larger than it, the scene's light target, once DLSS scaled it this frame, for DLSS's
// output (vk_dlaa.c).
static EffectImageCapture *effect_image_capture(const GfxShaderRes *r,uint64_t h) {
    EffectDeclaration *d=effect_current;
    for(uint32_t i=0;d && i<d->image_count;i++)
        if(d->images[i].resource==r && d->images[i].handle==h)return &d->images[i];
    return NULL;
}
static void tex_info(VkExec *ex, const GfxShaderRes *r, uint64_t h, int storage, int separate, VkDescriptorImageInfo *out,
                     VkImage *img_out) {
    EffectImageCapture *captured=storage?effect_image_capture(r,h):NULL;
    if(captured) {*out=captured->descriptor;if(img_out)*img_out=captured->image.image;return;}
    tex_info_lookup(ex, r, h, storage, separate, out, img_out);
    if (h && !storage && vk_dlaa_swap_img && vk_dlaa_swap_active(ex) &&
        vk_texture_by_id_locked((int)(h & 0xfffff), NULL, NULL) == vk_dlaa_swap_img)
        out->imageView = vk_dlaa_swap_view, out->imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    if (!twin_dispatch || storage || separate || !h || !(r->type & 0x400)) return;
    VkImageViewType vt = res_view_type(r->type);
    if (vt != VK_IMAGE_VIEW_TYPE_2D && vt != VK_IMAGE_VIEW_TYPE_2D_ARRAY) return;
    const VkTexImage *img = vk_texture_by_id_locked((int)(h & 0xfffff), NULL, NULL);
    Twin *t = img ? twin_update(ex, img) : NULL;
    VkImageView v = t ? t->view[vt == VK_IMAGE_VIEW_TYPE_2D_ARRAY] : VK_NULL_HANDLE;
    if (v) out->imageView = v, out->imageLayout = VK_IMAGE_LAYOUT_GENERAL;
}

static VkDescriptorSet alloc_set(VkExec *ex, VkDescriptorSetLayout layout) {
    RWD_STAGE(work_descriptor_refill, RWT_STAGE_DESC_REFILL);
    ROUTE_STAGE(route_desc, ROUTE_DESC);
    CbRes *r = cb_res(ex);
    VkCtx *c = vk_ctx();
    for (int attempt = 0; attempt < 2; attempt++) {
        if (r->npools) {
            VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                              .descriptorPool = r->pools[r->npools - 1], .descriptorSetCount = 1,
                                              .pSetLayouts = &layout};
            VkDescriptorSet set;
            VkResult res = RWD_CALL(RWT_STAGE_DESC_ALLOC, vkAllocateDescriptorSets(c->device, &ai, &set));
            if (res == VK_SUCCESS) return set;
            if (res != VK_ERROR_OUT_OF_POOL_MEMORY && res != VK_ERROR_FRAGMENTED_POOL) rt_fatal("vk: descriptor set allocation failed (%d)", (int)res);
        }
        static const VkDescriptorPoolSize sizes[] = {
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4096}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2048},
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4096}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1024},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1024}, {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 256},
            {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 256}};
        VkDescriptorPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 256,
                                         .poolSizeCount = sizeof sizes / sizeof sizes[0], .pPoolSizes = sizes};
        if (r->npools == r->cpools) r->pools = grow(r->pools, &r->cpools, sizeof *r->pools);
        VkDescriptorPool pool = VK_NULL_HANDLE;
        plat_mutex_lock(&spare_lock);
        if (nspare_pool) pool = spare_pool[--nspare_pool];
        plat_mutex_unlock(&spare_lock);
        if (!pool) {
            VkResult res = vkCreateDescriptorPool(c->device, &pi, NULL, &pool);
            if (res == VK_ERROR_OUT_OF_DEVICE_MEMORY || res == VK_ERROR_OUT_OF_HOST_MEMORY) {   // once more, as scratch
                uint64_t freed = vk_mem_give_back();
                res = vkCreateDescriptorPool(c->device, &pi, NULL, &pool);
                rt_log("vk: descriptor pool refused: %.1f MiB given back, %s", freed / 1048576.0,
                       res == VK_SUCCESS ? "made at the second try" : "refused again");
            }
            if (res != VK_SUCCESS) rt_fatal("vk: descriptor pool failed (%d)", (int)res);
        }
        r->pools[r->npools++] = pool;
    }
    rt_fatal("vk: descriptor set allocation failed twice");
    return VK_NULL_HANDLE;
}

static void support_in(const VkExec *ex, float in[3]) {   // what support_fill reads: viewport size, point size
    float k = ex->pass_scale > 1 ? (float)ex->pass_scale : 1.0f;
    in[0] = ex->in_pass && ex->has_vp ? ex->vp[0][2] * k : (float)ex->pass_w;
    in[1] = ex->in_pass && ex->has_vp ? ex->vp[0][3] * k : (float)ex->pass_h;
    in[2] = ex->point_size > 0 ? ex->point_size : 1.0f;
}

// NX2NAVI_PCSS (percent, 0 = off): the pcss field of the support buffer, which translator patch 0010 reads in every
// explicit-LOD compare on a 2D array texture (the sun cascades). x: penumbra width in UV per unit of light-space depth
// between receiver and blocker (0 keeps the game's single compare), y and z: the narrowest and widest disc radius,
// w: the blocker search radius, all in UV of the cascade map. Radii are in UV, so they hold at any NX2NAVI_SHADOW_SCALE.
// NX2NAVI_PCSS_K overrides the depth-to-penumbra factor at 100 percent, for tuning.
static const float *pcss_params(void) {
    static float p[4] = {-1, 0, 0, 0};
    if (p[0] < 0) {
        int pct = cfg_int("NX2NAVI_PCSS");
        pct = pct < 0 ? 0 : pct > 200 ? 200 : pct;
        const char *k = cfg_get("NX2NAVI_PCSS_K");
        float k100 = k && *k ? (float)atof(k) : 0.5f;
        p[0] = k100 * (float)pct / 100.0f;
        p[1] = 0.35f / 960.0f, p[2] = 5.0f / 960.0f, p[3] = 4.0f / 960.0f;
        if (pct) rt_log("vk: soft shadows (PCSS) at %d%% (depth factor %g)", pct, p[0]);
    }
    return p;
}

// The shadow_spread field of the support buffer: the factor translator patch 0011 applies to the lighting shaders' sun
// shadow filter offset (element 56 .xy of their lighting block), 1 / NX2NAVI_SHADOW_SCALE. The game spaces its four
// compares for its own shadow map texels; with maps NX2NAVI_SHADOW_SCALE times larger, the same offset in UV spans that
// many more texels and the near cascade shows four separate copies of each edge. Dividing by the scale keeps the game's
// spacing in texels. The offset is in UV of the shadow map, so the output resolution plays no part. The scale is read
// once, as vk_texture.c shadow_scale reads it: the maps keep the size they were made with.
static const float *shadow_spread_params(void) {
    static float p[4] = {0, 0, 0, 0};
    if (p[0] == 0) {
        int scale = cfg_int("NX2NAVI_SHADOW_SCALE");
        scale = scale < 1 ? 1 : scale > 4 ? 4 : scale;
        p[0] = 1.0f / (float)scale;
    }
    return p;
}

static void support_fill(uint8_t *b, float w, float h, float point_size) {
    memset(b, 0, SUPPORT_BYTES);
    float inv[4] = {w > 0 ? 2.0f / w : 0, h > 0 ? 2.0f / h : 0, 0, 0}, size[4] = {w, h, 0, 0};
    memcpy(b + 144, inv, 16);
    memcpy(b + 160, size, 16);
    const float one = 1.0f;
    memcpy(b + 1392, &point_size, 4);   // point_size (translator patch 0008): vertex shaders that write none output it
    memcpy(b + 1408, pcss_params(), 16);   // pcss (translator patch 0010): soft sun shadows in the cascade compares
    memcpy(b + 1424, shadow_spread_params(), 16);    // shadow_spread (translator patch 0011): sun shadow filter width
    for (int i = 0; i < 73; i++) memcpy(b + 192 + 16 * i, &one, 4);   // render scale 1: the host renders at guest size
    if (vk_hdr_armed()) {   // read by the game's tonemap only, once vk_hdr.c tonemap_splice has grown its block past the translator's
        float hdr[4];
        vk_hdr_support(hdr);
        memcpy(b + 1440, hdr, sizeof hdr);
    }
}

// NX2NAVI_BIND_STATS=1: bindings and descriptors per draw of each stage (Task 2.2's choice of the pushed stage), and how
// often a draw repeats the previous one, logged every 20000 draws: pushes recorded and skipped, allocated sets written
// and reused, stage texture-type recomputations (answers_for), draws with the previous draw's program, bound state
// and textures (shaders and pipeline would be the same) and those that also have its buffers and viewport (all
// descriptors would be the same). BS is declared beside DS.
static int bind_stats_on(void) {
    if (BS.on < 0) {
        const char *e = cfg_get("NX2NAVI_BIND_STATS");
        BS.on = e && *e && strcmp(e, "0");
    }
    return BS.on;
}

static void bind_stats(const VkPipeInfo *info) {
    if (!bind_stats_on() || info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS) return;
    for (uint32_t i = 0; i < info->n_bindings; i++) {
        const VkPipeBinding *b = &info->bindings[i];
        int fs = info->n_sets > 1 ? b->set : !(b->stages & VK_SHADER_STAGE_VERTEX_BIT);
        BS.bind[fs]++, BS.desc[fs] += b->count ? b->count : 1;
    }
    if (++BS.draws % 20000 == 0) {
        double d = (double)BS.draws;
        rt_log("vk_exec: per draw over %llu draws: vertex %.2f bindings %.2f descriptors, fragment %.2f bindings %.2f descriptors",
               (unsigned long long)BS.draws, BS.bind[0] / d, BS.desc[0] / d, BS.bind[1] / d, BS.desc[1] / d);
        rt_log("vk_exec: per draw: pushes %.3f skipped %.3f, sets written %.3f reused %.3f, texture types %.3f; "
               "same program and state as the draw before %.3f, also same buffers %.3f; descriptor builds skipped %.3f",
               BS.push / d, BS.push_skip / d, BS.set_new / d, BS.set_reuse / d, BS.ac_miss / d, BS.same_prog / d,
               BS.same_all / d, BS.bind_skip / d);
    }
}

// The bound state a draw reads, compared with the previous draw's (NX2NAVI_BIND_STATS only).
static void repeat_stats(const VkExec *ex, const VkPipeInfo *info) {
    static struct {
        const prog_t *prog;
        VkPipeState pipe;
        uint64_t tex[2][128], img[2][32];
        const VkPipeInfo *info;
        p_bind_buf ubo[2][18], ssbo[2][16];
        float vp[6], point_size;
    } last, cur;
    if (!bind_stats_on()) return;
    memset(&cur, 0, sizeof cur);
    cur.prog = ex->prog, cur.pipe = ex->pipe, cur.info = info;
    const int st[2] = {NVN_STAGE_VS, NVN_STAGE_FS};
    for (int k = 0; k < 2; k++) {
        memcpy(cur.tex[k], ex->tex[st[k]], sizeof cur.tex[k]), memcpy(cur.img[k], ex->img[st[k]], sizeof cur.img[k]);
        memcpy(cur.ubo[k], ex->ubo[st[k]], sizeof cur.ubo[k]), memcpy(cur.ssbo[k], ex->ssbo[st[k]], sizeof cur.ssbo[k]);
    }
    memcpy(cur.vp, ex->vp[0], sizeof cur.vp), cur.point_size = ex->point_size;
    size_t prog_part = offsetof(typeof(cur), info);
    if (!memcmp(&cur, &last, prog_part)) {
        BS.same_prog++;
        if (!memcmp((const char *)&cur + prog_part, (const char *)&last + prog_part, sizeof cur - prog_part)) BS.same_all++;
    }
    last = cur;
}

static int push_skip_on(void) {   // NX2NAVI_PUSH_SKIP=0: every graphics draw pushes its set again
    static int on = -1;
    if (on < 0) {
        on = cfg_bool("NX2NAVI_PUSH_SKIP");
    }
    return on;
}

// A graphics draw whose descriptor inputs equal the previous graphics draw's in this command buffer skips building its
// sets: every write would be the same, the push would be skipped and the allocated set reused without a bind (about a
// quarter of field and monsters2 draws, NX2NAVI_BIND_STATS). The inputs, compared and stored in place, are what
// bind_resources and its helpers read beyond the pipeline info's fixed bindings and Z's stand-ins:
// - the info (bindings, layouts), the program and its serial (the compiler-constant range of UBO slot 1);
// - vk_texture_slots_gen, vk_texture_epoch (a slot's image, view and once-per-submit storage check), vk_sampler_gen;
// - vk_mem_gen (buffer and offset of a span, mirror creation and per-submission sync);
// - the images in the feedback layout (the sampled layout);
// - per binding: the support inputs, c0's storage table and base instance, the bound uniform and storage ranges, the
//   texture and image handles (RsList; compared only when a bind op ran since the last draw, bind_gen);
// - storage buffer addresses read from user uniform blocks (RsList.p, ubo_ptr): compared on every draw, since the
//   block's contents change without a bind op.
// The side effects of a build repeat as no-ops in the same command buffer and submission: c0 and support buffers kept
// in B, note_written's ranges, vk_mem_gpu_wrote's write-backs, the per-submission mirror sync and dirty census note,
// the views cached per submission. The census counts are added again. A build that copied guest bytes into transient
// memory (an unaligned host range) is never skipped after: the copy may differ. B.res_valid says the sets bound hold
// the last build; vk_exec_draw_new_cb's memset clears it, and every build clears it until it ends.
// NX2NAVI_BIND_SKIP=0 builds every draw; =check builds every draw and stops when a draw with equal inputs gets other
// writes, census counts or descriptor commands.
static int bind_skip_on(void) {
    if (rs_on < 0) {
        const char *e = cfg_value("NX2NAVI_BIND_SKIP");
        rs_on = !strcmp(e, "check") ? 2 : strcmp(e, "0") != 0;
        if (rs_on != 1) rt_log("vk_exec: descriptor build skip %s", rs_on ? "check" : "off");
    }
    return rs_on;
}

static void rs_add(RsRange *r, uint32_t *n, const VkExec *ex, const void *at, size_t len) {
    uint32_t off = (uint32_t)((const uint8_t *)at - (const uint8_t *)ex);
    if (*n && r[*n - 1].off + r[*n - 1].len == off) r[*n - 1].len += (uint32_t)len;
    else r[(*n)++] = (RsRange){off, (uint32_t)len};
}

static const RsList *rs_list(const VkExec *ex, const VkPipeInfo *info) {
    DrawCtx *const cx = ex->dc;
    if (info == cx->rs_last) return cx->rs_last_l;
    int lk = vk_exec_shared();
    if (lk) plat_mutex_lock(&rs_lock);
    if (!rs_lists.klen) nvn_hm_init(&rs_lists, sizeof info);
    RsList *l = nvn_hm_get(&rs_lists, &info);
    if (!l) {
        static RsRange tmp[MAX_DESC];
        RsPtr ptr[RS_PTRS];
        uint32_t n = 0, nd = 0, np = 0;
        int sup = 0, c0 = 0, ok = 1;
        for (uint32_t i = 0; i < info->n_bindings && ok; i++) {
            const VkPipeBinding *b = &info->bindings[i];
            const GfxShaderRes *r = b->res;
            uint32_t cnt = b->count ? b->count : 1;
            if ((nd += cnt) > MAX_DESC) { ok = 0; break; }   // the build stops on it
            int st = nvn_stage_of(b->stage);
            if (b->kind == VK_PIPE_SUPPORT) {
                sup = 1;
            } else if (b->kind == GFX_RES_UBO) {
                for (uint32_t k = 0; k < cnt; k++) {
                    int slot = r->slot + (int)k;
                    if (slot == 0 && c0_on()) c0 = 1, rs_add(tmp, &n, ex, ex->ssbo[st], sizeof ex->ssbo[st]);
                    else if (slot >= 3 && slot - 3 < 18) rs_add(tmp, &n, ex, &ex->ubo[st][slot - 3], sizeof(p_bind_buf));
                }   // slot 1: the program (bind_sig); others: the zero buffer
            } else if (b->kind == GFX_RES_SSBO) {   // every descriptor of the binding is the same range
                int ubo, slot = ssbo_slot(r, st, &ubo), direct = slot >= 0 && slot < 16;
                if (direct) rs_add(tmp, &n, ex, ubo ? &ex->ubo[st][slot] : &ex->ssbo[st][slot], sizeof(p_bind_buf));
                else if (ubo_ptr_res(r)) rs_add(tmp, &n, ex, &ex->ubo[st][r->cbuf_slot - 3], sizeof(p_bind_buf));
                if (r->ptr || (!direct && ubo_ptr_res(r))) {   // an address read from memory: bind_sig reads it again
                    if (np == RS_PTRS) { ok = 0; break; }
                    ptr[np++] = (RsPtr){st, r};
                }
            } else if ((b->kind == GFX_RES_TEX || b->kind == GFX_RES_IMG) && b->type != VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER &&
                       b->type != VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
                int img = b->kind == GFX_RES_IMG, cap = img ? 32 : 128;
                for (uint32_t k = 0; k < cnt; k++) {
                    int slot = r->slot + (int)k;
                    if (slot >= 0 && slot < cap) rs_add(tmp, &n, ex, img ? &ex->img[st][slot] : &ex->tex[st][slot], 8);
                }
            }
        }
        uint64_t bytes = 0;
        for (uint32_t i = 0; i < n; i++) bytes += tmp[i].len;
        if (bytes > RS_BYTES) ok = 0;
        l = malloc(sizeof *l + sizeof *tmp * n);
        if (!l) rt_fatal("vk: out of memory");
        l->n = n, l->bytes = (uint32_t)bytes, l->sup = (uint8_t)sup, l->c0 = (uint8_t)c0, l->ok = (uint8_t)ok;
        l->np = (uint8_t)np;
        memcpy(l->p, ptr, sizeof *ptr * np);
        memcpy(l->r, tmp, sizeof *tmp * n);
        nvn_hm_put(&rs_lists, &info, l);
    }
    if (lk) plat_mutex_unlock(&rs_lock);
    cx->rs_last = info, cx->rs_last_l = l;
    return l;
}

// The signature of a graphics draw's descriptor inputs into RS; 1 when it equals the stored one. The bound-slot bytes
// are compared only when a bind op ran since they were stored or the pipeline changed: otherwise they are the same.
// Check mode compares them anyway and stops when the bind op generation said they could not differ but they do.
static int bind_sig(const VkExec *ex, const VkPipeInfo *info) {
    DrawCtx *const cx = ex->dc;
    const RsList *l = rs_list(ex, info);
    if (!l->ok) return cx->RS.hn = 0, cx->RS.info = NULL, 0;
    uint64_t *h = cx->RS.h, diff = 0;
    uint32_t n = 0;
#define PUT(v) do { uint64_t v_ = (uint64_t)(v); diff |= h[n] ^ v_; h[n++] = v_; } while (0)
    PUT((uintptr_t)info);
    PUT((uintptr_t)ex->prog);
    PUT(ex->prog->serial);
    PUT((uint64_t)vk_texture_slots_gen() << 32 | vk_texture_epoch());
    PUT((uint64_t)vk_sampler_gen() << 32 | (uint32_t)ex->nfbl);
    PUT(vk_mem_gen() + vk_usnap_gen());   // both only grow
    uint64_t authority = rc_registry_authority_epoch(rc_registry_runtime());
    PUT(authority);
    if (!authority) diff = 1;
    for (int i = 0; i < ex->nfbl && i < 9; i++) PUT((uintptr_t)ex->fbl_img[i]);
    if (l->sup) {
        float in[3];
        support_in(ex, in);
        uint64_t a;
        uint32_t ps;
        memcpy(&a, in, 8), memcpy(&ps, &in[2], 4);
        PUT(a);
        PUT(ps);
    }
    if (l->c0) PUT(cx->c0_binst);
    for (int i = 0; i < l->np; i++)
        PUT(original_buffer_pointer(ex, l->p[i].st, l->p[i].res).value);
#undef PUT
    diff |= n != cx->RS.hn;
    cx->RS.hn = n;
    int fast = cx->RS.info == info && cx->RS.gen == cx->bind_gen;
    if (fast && rs_on != 2) return !diff;
    const uint8_t *e = (const uint8_t *)ex;
    uint8_t *d = cx->RS.body;
    int bd = 0;
    for (uint32_t i = 0; i < l->n; i++) {
        const RsRange *r = &l->r[i];
        if (!bd && memcmp(d, e + r->off, r->len)) bd = 1;
        if (bd) memcpy(d, e + r->off, r->len);
        d += r->len;
    }
    if (fast && bd) rt_fatal("vk_exec: descriptor build skip check: bound slots changed without a bind op");
    cx->RS.info = info, cx->RS.gen = cx->bind_gen;
    return !diff && !bd;
}

// The binding profile in the NX2NAVI_TRACE=gfx frame line reads the clock around every descriptor; without the trace
// those reads would cost more than some of what they time, so they read 0.
static inline uint64_t bt_now(void) { return rt_trace & RT_TRACE_GFX ? plat_now_ns() : 0; }

// ---- per-binding descriptor reuse
// A graphics draw whose inputs differ from the previous draw's in one binding (the whole-draw skip, bind_sig, misses it)
// used to resolve every one of its descriptors again: each uniform and storage range through vk_mem_resolve and its
// mirror, each texture through the descriptor memo and the slot table, hundreds of thousands a frame in Kokiri Forest.
// PB keeps, per pipeline info (the PB_N most recent, direct-mapped), each descriptor's last result together with the
// bound-slot values it came from, and a descriptor whose values are unchanged takes that result instead of resolving.
// Results stay valid while nothing else a resolution reads changes (pb_globals): the command buffer, the program, the
// texture slot, epoch and sampler generations, the memory generation, the feedback-layout images and DLSS's stand-in
// image. vk_mem_gen moves with every submission, so a result never outlives the submission whose mirror sync and
// write-back notes it relied on; within one, repeating vk_mem_use for the same pool is a no-op, which is why it can be
// left out. Only descriptors that read nothing but their bound slot are kept (pb_key): uniform slots 1 and 3-20,
// storage buffers the shader only reads that a stage slot names, and sampled textures; written storage, c0, pointer
// tables, storage images and the support buffer resolve every time. A reuse counts its census bytes again, and a
// resolution that copied guest bytes into transient memory is never kept. Off while per-object motion replaces uniform
// bindings (mo_ovr_on). NX2NAVI_BIND_REUSE=0 resolves every descriptor; =check resolves every descriptor and stops on
// one that resolves differently from its kept result with the same inputs.
// The entries (PbEntry, DrawCtx.PB) and the build running (DrawCtx.pb_e) belong to the recording context.
static int pb_mode = -1;

static int pb_on(void) {
    if (pb_mode < 0) {
        const char *e = cfg_value("NX2NAVI_BIND_REUSE");
        pb_mode = !strcmp(e, "check") ? 2 : strcmp(e, "0") != 0;
        if (pb_mode != 1) rt_log("vk_exec: per-binding descriptor reuse %s", pb_mode ? "check" : "off");
    }
    return pb_mode;
}

// Everything besides its own bound slot that a kept descriptor's resolution read.
static void pb_globals(const VkExec *ex, uint64_t g[PB_G]) {
    int swap = vk_dlaa_swap_img && vk_dlaa_swap_active(ex);
    memset(g, 0, sizeof(uint64_t) * PB_G);
    g[0] = (uintptr_t)ex->cb;
    g[1] = (uintptr_t)ex->prog;
    g[2] = ex->prog ? ex->prog->serial : 0;
    g[3] = (uint64_t)vk_texture_slots_gen() << 32 | vk_texture_epoch();
    g[4] = (uint64_t)vk_sampler_gen() << 32 | (uint32_t)ex->nfbl;
    g[5] = vk_mem_gen() + vk_usnap_gen();
    g[6] = swap ? (uintptr_t)vk_dlaa_swap_img : 0;
    g[7] = swap ? (uint64_t)(uintptr_t)vk_dlaa_swap_view : 0;
    for (int i = 0; i < ex->nfbl && i < 9; i++) g[8 + i] = (uint64_t)(uintptr_t)ex->fbl_img[i];
    g[17] = rc_registry_authority_epoch(rc_registry_runtime());
    g[18] = ex->dc->prep_incarnation;
}

// info's entry, emptied when it held another pipeline's results or the globals moved.
static PbEntry *pb_entry(DrawCtx *cx, const VkPipeInfo *info, const uint64_t g[PB_G]) {
    uintptr_t p = (uintptr_t)info;
    PbEntry *e = &cx->PB[(p >> 6 ^ p >> 13) % PB_N];
    if (!g[17] || e->info != info || memcmp(e->g, g, sizeof e->g)) {
        e->info = info;
        memcpy(e->g, g, sizeof e->g);
        memset(e->ok, 0, sizeof e->ok);
    }
    return e;
}

// The bound-slot values descriptor k of binding b resolves from, when they are all it reads besides pb_globals.
static int pb_key(const VkExec *ex, const VkPipeBinding *b, uint32_t k, uint64_t key[4]) {
    const GfxShaderRes *r = b->res;
    int st = nvn_stage_of(b->stage);
    key[0] = key[1] = 0, key[2] = (uintptr_t)r, key[3] = (uint64_t)(uint32_t)b->kind << 32 | k;
    if (b->kind == GFX_RES_UBO) {
        int slot = r->slot + (int)k;
        if (slot == 0 && c0_on()) return 0;
        if (slot >= 3 && slot - 3 < 18) key[0] = ex->ubo[st][slot - 3].addr, key[1] = ex->ubo[st][slot - 3].size;
        return 1;   // slot 1: the program's constants (pb_globals); others: the zero buffer
    }
    if (b->kind == GFX_RES_SSBO) {
        if ((r->flags & 1) || r->ptr || r->cbuf_slot >= VK_GPA_CB_SLOT) return 0;   // the table, the mesh fallback's buffers
        int ubo, slot = ssbo_slot(r, st, &ubo);
        if (slot < 0 || slot >= 16) return 0;
        const p_bind_buf *p = ubo ? &ex->ubo[st][slot] : &ex->ssbo[st][slot];
        key[0] = p->addr, key[1] = p->size;
        return 1;
    }
    if (b->kind == GFX_RES_TEX && b->type != VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER &&
        b->type != VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
        int slot = r->slot + (int)k;
        key[0] = slot >= 0 && slot < 128 ? ex->tex[st][slot] : 0;
        key[1] = (uint64_t)r->separate;
        return 1;
    }
    return 0;
}

// Before descriptor j (descriptor k of binding b) resolves: 1 when its kept result serves, *o filled and its census
// counted again. 0: resolve it, then pb_keep.
// A whole descriptor packet still represents particular sampled associations, even when several share an image.
// Revalidate those associations at this draw's logical position before skipping their individual consumers.
static int binding_images_current(const VkExec *ex, const VkPipeInfo *info) {
    uint32_t descriptor = 0;
    int current = 1;
    vk_texture_lock();
    for (uint32_t i = 0; current && i < info->n_bindings; i++) {
        const VkPipeBinding *b = &info->bindings[i];
        uint32_t count = b->count ? b->count : 1;
        if (count > MAX_DESC - descriptor) { current = 0; break; }
        if (b->kind == GFX_RES_TEX && b->type != VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER &&
            b->type != VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
            int stage = nvn_stage_of(b->stage);
            for (uint32_t k = 0; k < count; k++) {
                int64_t slot = (int64_t)b->res->slot + k;
                uint64_t handle = slot >= 0 && slot < 128 ? ex->tex[stage][slot] : 0;
                VkImage image = ex->dc->bind_images[descriptor + k];
                if (handle ? !vk_texture_binding_current_locked(NVN_HANDLE_TEX(handle), image) : !!image) {
                    current = 0;
                    break;
                }
                if (ex->dc->depth_audit_active)
                    depth_audit_note_locked(ex, b, k, handle, image, &ex->dc->bind_d[descriptor + k].image);
            }
        }
        descriptor += count;
    }
    vk_texture_unlock();
    return current;
}

static int pb_take(const VkExec *ex, const VkPipeBinding *b, uint32_t j, uint32_t k, VkDescSlot *o) {
    DrawCtx *const cx = ex->dc;
    cx->pb_key_ok = 0;
    if (!cx->pb_e || j >= PB_DESC || !pb_key(ex, b, k, cx->pb_key_cur)) return 0;
    cx->pb_key_ok = 1;
    if (cx->pb_e->ok[j] && b->kind == GFX_RES_TEX &&
        !direct_native_memo_current(ex, cx->pb_key_cur[0], cx->pb_e->images[j], cx->pb_e->d[j].image.imageView)) cx->pb_e->ok[j] = 0;
    if (pb_mode != 2 && cx->pb_e->ok[j] && !memcmp(cx->pb_e->in[j], cx->pb_key_cur, sizeof cx->pb_key_cur)) {
        const PbCount *c = &cx->pb_e->cnt[j];
        *o = cx->pb_e->d[j];
        cx->bind_images[j] = cx->pb_e->images[j];
        if (c->has) count_use(cx, c->cls, c->use, c->n);
        vk_exec_frame.bind_reused++;
        return 1;
    }
    cx->pb_cnt_cur = (PbCount){0};
    cx->pb_cap = &cx->pb_cnt_cur, cx->pb_spoiled = 0;
    return 0;
}

// After descriptor j resolved to *o.
static void pb_keep(DrawCtx *cx, uint32_t j, const VkDescSlot *o) {
    cx->pb_cap = NULL;
    if (!cx->pb_e || j >= PB_DESC) return;
    vk_exec_frame.bind_resolved++;
    if (!cx->pb_key_ok) {
        cx->pb_e->ok[j] = 0;
        return;
    }
    if (pb_mode == 2 && cx->pb_e->ok[j] && !cx->pb_spoiled &&
        !memcmp(cx->pb_e->in[j], cx->pb_key_cur, sizeof cx->pb_key_cur) &&
        memcmp(&cx->pb_e->d[j], o, sizeof *o))
        rt_fatal("vk_exec: per-binding descriptor reuse check: descriptor %u resolves differently from its kept result "
                 "with the same inputs", j);
    cx->pb_e->ok[j] = (uint8_t)!cx->pb_spoiled;
    memcpy(cx->pb_e->in[j], cx->pb_key_cur, sizeof cx->pb_key_cur);
    cx->pb_e->d[j] = *o;
    cx->pb_e->images[j] = cx->bind_images[j];
    cx->pb_e->cnt[j] = cx->pb_cnt_cur;
}

#include "vk_bind_prepared.h"

static int descriptor_packet_equal(const DescriptorPacket *p, const VkDescSlot *data, uint32_t bytes) {
    RWD_STAGE(work_packet_compare, RWT_STAGE_PACKET_COMPARE);
    return p && p->bytes == bytes && (!bytes || !memcmp(p->data, data, bytes));
}

// The caller keeps one result for each immutable operand pair for this set's bind. A newly allocated packet does
// not change those operands, so a failed comparison during packet selection need not be repeated during binding.
static int descriptor_packet_match(const DescriptorPacket *p, const VkDescSlot *data, uint32_t bytes, int *known) {
    if (*known < 0) *known = descriptor_packet_equal(p, data, bytes);
    return *known;
}

// Writes allocated set s from its packed descriptors d: through the layout's update template, or with the write
// structs w[i0..i1) when it has none.
static void write_set(const VkPipeInfo *info, uint32_t s, VkDescriptorSet set, const VkDescSlot *d, VkWriteDescriptorSet *w,
                      uint32_t i0, uint32_t i1) {
    RWD_STAGE(work_descriptor_update, RWT_STAGE_DESC_UPDATE);
    ROUTE_STAGE(route_desc, ROUTE_DESC);
    if (i1 == i0) return;
    if (info->tpl[s]) {
        vk_pipeline_update_tpl_fn()(vk_ctx()->device, set, info->tpl[s], d);
        return;
    }
    for (uint32_t k = i0; k < i1; k++) w[k].dstSet = set;
    vkUpdateDescriptorSets(vk_ctx()->device, i1 - i0, w + i0, 0, NULL);
}

// A sampled descriptor and a storage descriptor can name the same logical texture. Establish writable ownership
// first so neither a prepared packet nor a newly resolved sampled view can retain its former shared image while
// the storage binding writes the detached image. Only actual image bindings resolve; ordinary sampled-only
// pipelines do not acquire the texture lock or visit texture records here.
static int prepare_storage_images(VkExec *ex, const VkPipeInfo *info, const VkBindRecipe *recipe) {
    int locked = 0;
    DrawCtx *cx = ex->dc;
    cx->n_storage_writes = 0;
    uint64_t pending[2];
    if (recipe) memcpy(pending, recipe->writable_images, sizeof pending);
    for (uint32_t i = recipe ? vk_bind_recipe_next_op(pending) : 0; i < info->n_bindings;
         i = recipe ? vk_bind_recipe_next_op(pending) : i + 1) {
        const VkPipeBinding *b = &info->bindings[i];
        if (b->kind != GFX_RES_IMG || b->type != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) continue;
        const GfxShaderRes *r = b->res;
        // Reflection's ImageStore flag covers both stores and image atomics. Read-only storage bindings do not
        // acquire writable authority or detach immutable material merely because they use a storage descriptor.
        if (!(r->flags & 4)) continue;
        uint32_t count = b->count ? b->count : 1;
        if (count > MAX_DESC) rt_fatal("vk: %u storage descriptors exceed the replay's %d", count, MAX_DESC);
        int st = nvn_stage_of(b->stage);
        for (uint32_t k = 0; k < count; k++) {
            int64_t slot = (int64_t)r->slot + k;
            uint64_t h = slot >= 0 && slot < 32 ? ex->img[st][slot] : 0;
            if (!h) continue;
            EffectImageCapture *captured=effect_image_capture(r,h);
            if(captured) {
                if(!captured->image.image || !captured->descriptor.imageView)continue;
                resource_image_prepare((uint64_t)(uintptr_t)captured->image.image,captured->image.addr,captured->size);
                uint32_t j=0;for(;j<cx->n_storage_writes && cx->storage_writes[j].image!=captured->image.image;j++){}
                if(j==cx->n_storage_writes) {
                    if(j==MAX_DESC)rt_fatal("vk: too many captured storage images");
                    cx->storage_writes[j].image=captured->image.image;cx->storage_writes[j].addr=captured->image.addr;
                    cx->n_storage_writes++;
                }
                continue;
            }
            if (!locked) ROUTE_CALL(ROUTE_LOCK, vk_texture_lock()), locked = 1;
            view_t v;
            int hv;
            const VkTexImage *img = vk_texture_by_id_locked(NVN_HANDLE_TEX(h), &v, &hv);
            if (img && img->skip && r->exact)
                img = vk_texture_exact_by_id_locked(NVN_HANDLE_TEX(h), &v, &hv);
            if (img) img = vk_texture_writable_locked(img);
            if (vk_texture_deferred()) goto done;
            if (!img || !get_view(ex, img, &v, hv, r->type, 1)) continue;
            uint32_t j = 0;
            for (; j < cx->n_storage_writes && cx->storage_writes[j].image != img->image; j++) {}
            if (j != cx->n_storage_writes) continue;
            if (j == MAX_DESC) rt_fatal("vk: too many writable storage images in one command");
            cx->storage_writes[j].image = img->image;
            cx->storage_writes[j].addr = img->addr;
            cx->n_storage_writes++;
        }
    }
done:
    if (locked) vk_texture_unlock();
    if (vk_texture_deferred()) cx->n_storage_writes = 0;
    return !vk_texture_deferred();
}

// Run immediately after the Vulkan draw/dispatch is recorded. Preparation can fail or be retried, so it must not
// claim GPU writes. Value tickets cannot accidentally mark a replacement texture after a pool was retired.
static void plane_sample_issued(VkExec *ex);
static void compute_storage_read_issued(VkExec *ex);
static int compute_storage_output_issued(VkExec *ex, VkImage image);
static uint32_t plane_targets_issued(VkExec *ex);
uint64_t vk_texture_marked_effect_part(uint64_t fence);

void vk_exec_graphics_effect_emitted(VkExec *ex) {
    ROUTE_STAGE(route_issue, ROUTE_ISSUE);
    EffectDeclaration *d = effect_current;
    if (!d) {
        resource_effects_emitted();
        return;
    }
    const uint64_t command = vk_exec_recording_command();
    const RcRegistryPosition at = vk_exec_resource_position();
    if (command && command == (uint64_t)(uintptr_t)ex->cb && at.scene == d->position.scene &&
        at.ordinal < UINT64_MAX && at.ordinal + 1 == d->position.ordinal &&
        (resource_effects_is_opaque(d->commands) || d->gpa || d->opcode == OP_CLEAR_BUF)) {
        const uint64_t part = vk_texture_marked_effect_part(ex->fence);
        resource_effects_graphics_emitted((RcRegistryNativeRecording){part, command}, vk_sync_graphics_queue_epoch());
    } else resource_effects_emitted();
}

void vk_exec_graphics_buffer_effect_emitted(VkExec *ex, uint64_t address, const VkMemSpan *span, uint64_t bytes) {
    vk_exec_graphics_effect_emitted(ex);
    EffectDeclaration *d = effect_current;
    // This opcode emits a single native destination buffer. Mirrored or unproved destinations retain the broad guard.
    if (!d || d->opcode != OP_COPY_T2B || !resource_effects_is_opaque(d->commands) ||
        !vk_mem_physical_buffer_write(span, bytes, &d->explicit_buffer)) return;
    d->explicit_buffer_address = address;
}

static void finish_storage_writes(VkExec *ex, int ordinary_native, int original_graphics) {
    if (original_graphics && (!effect_current || !effect_current->fallback) && !ex->tonemap_extent.width &&
        !ex->dc->mo_ovr_on && !vk_dlaa_swap_img) vk_exec_graphics_effect_emitted(ex);
    else resource_effects_emitted();
    commit_recorded_writes(ex);
    resolved_inputs_issued(ex);
    DrawCtx *const draw = ex->dc;
    uint32_t target_writes;
    if (original_graphics && effect_current && draw->ordered_targets.effect == effect_current && ex->in_pass &&
        draw->ordered_targets.command == ex->cb && draw->ordered_targets.pass == ex->pass_serial &&
        draw->B.st_valid && draw->ordered_targets.pipeline == draw->B.pipe[0] &&
        !rc_registry_position_compare(draw->ordered_targets.at, vk_exec_resource_position())) {
        target_writes = draw->ordered_targets.mask;
        if (route_cadence_work_capture) {
            draw->prep_residency.ordered_targets_reused++;
            draw->prep_residency.ordered_feedback_reused += !!draw->ordered_feedback.reused;
        }
        if (draw->ordered_targets.evidence.pipeline)
            vk_exec_ordered_draw_issued(ex, draw->ordered_targets.at, &draw->ordered_targets.evidence);
    } else target_writes = feedback_writes(ex, &draw->B.st);
    draw->ordered_targets.effect = NULL;
    vk_exec_targets_written(ex, plane_targets_issued(ex), target_writes);
    if (original_graphics) depth_audit_draw_issued(ex, target_writes);
    plane_sample_issued(ex);
    direct_native_issued(ex);
    volume_observer_issued(ex);
    DrawCtx *cx = ex->dc;
    compute_storage_read_issued(ex);
    uint32_t n = cx->n_storage_writes;
    cx->n_storage_writes = 0;
    for (uint32_t i = 0; i < n; i++)
    {
        VkImage image = cx->storage_writes[i].image;
        const VkImagePlaneWrite *plane = &cx->native_output.plane;
        int published = image == plane->plane.recipe.image && vk_texture_plane_issued(plane, OP_DISPATCH);
        if (!published) published = compute_storage_output_issued(ex, image);
        for (uint32_t j = 0; !published && j < cx->plane_storage_count; ++j) {
            const VkImagePlaneWrite *storage = &cx->plane_storage[j];
            if (storage->plane.recipe.image == image)
                published = vk_texture_plane_issued(storage, effect_current ? effect_current->opcode : OP_COUNT_);
        }
        if (!published) {
            vk_native_plane_revoke(image);
            resource_image_written((uint64_t)(uintptr_t)image, cx->storage_writes[i].addr);
        }
        if (nvn_gpu_only(cx->storage_writes[i].addr)) {
            const RcRegistryPosition at = vk_exec_resource_position();
            vk_native_image_effect(cx->storage_writes[i].image, at);
            vk_native_image_output_effect(cx->storage_writes[i].image, at, VK_NATIVE_OUTPUT_STORAGE);
        }
        if (published) vk_texture_attachment_storage_written(image, cx->storage_writes[i].addr);
        else vk_texture_storage_written(image, cx->storage_writes[i].addr);
    }
    cx->plane_storage_count = cx->compute_write_count = 0;
}

static void storage_images_written(VkExec *ex, int ordinary_native) {
    finish_storage_writes(ex, ordinary_native, ordinary_native);
}

// The packed descriptor bytes contain a view, not its image identity. Keep that identity alongside every
// prepared or memoized descriptor so lifetime capture does not repeat guest handle/resource resolution.
static void binding_images_prepared(VkExec *ex, const PreparedBindings *prepared) {
    DrawCtx *cx = ex->dc;
    const VkBindRecipe *recipe = prepared->recipe;
    uint64_t pending[2] = {recipe->image_ops[0], recipe->image_ops[1]};
    for (uint32_t i; (i = vk_bind_recipe_next_op(pending)) < recipe->n_ops;) {
        const VkBindRecipeOp *op = &recipe->op[i];
        for (uint32_t k = 0; k < op->count; k++) {
            const uint32_t j = op->first + k;
            cx->bind_images[j] = prepared->slot[j].texture.image;
            if (cx->depth_audit_active && op->kind == VK_BR_TEXTURE)
                depth_audit_note(ex, op->binding, k, prepared_handle(ex, &recipe->input[j]),
                    cx->bind_images[j], &prepared->desc[j].image);
        }
    }
}

// Both a fresh packet and a reused packet already contain the actual emitted image and view.
// Use that descriptor identity and the active pass attachment without resolving the handle again.
static void direct_depth_descriptors(VkExec *ex, const VkPipeInfo *info, const VkDescSlot *descriptors) {
    DrawCtx *draw = ex->dc;
    if (!draw->regular_graphics || vk_dlaa_swap_img || draw->mo_ovr_on ||
        ex->tonemap_extent.width || !readonly_depth_attachment(ex)) return;
    uint32_t descriptor = 0;
    int locked = 0;
    for (uint32_t i = 0; i < info->n_bindings; i++) {
        const VkPipeBinding *binding = &info->bindings[i];
        const uint32_t count = binding->count ? binding->count : 1;
        const uint32_t start = descriptor;
        descriptor += count;
        if (binding->kind != GFX_RES_TEX || !binding->res || binding->res->pool ||
            (binding->type != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE &&
             binding->type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) ||
            res_view_type(binding->res->type) != VK_IMAGE_VIEW_TYPE_2D || (binding->res->type & 0x200)) continue;
        const int stage = nvn_stage_of(binding->stage);
        for (uint32_t k = 0; k < count; k++) {
            const int64_t slot = (int64_t)binding->res->slot + k;
            if (slot < 0 || slot >= 128) continue;
            const uint64_t handle = ex->tex[stage][slot];
            const VkImage image = draw->bind_images[start + k];
            const VkDescriptorImageInfo *actual = &descriptors[start + k].image;
            if (!handle || !image || !actual->imageView || actual->imageLayout != VK_IMAGE_LAYOUT_GENERAL) continue;
            if (!locked) ROUTE_CALL(ROUTE_LOCK, vk_texture_lock()), locked = 1;
            const ViewNode *view = views_by_image.klen ? nvn_hm_get(&views_by_image, &image) : NULL;
            while (view && view->view != actual->imageView) view = view->next;
            if (!view || view->k.format != VK_FORMAT_D32_SFLOAT || view->k.aspect != VK_IMAGE_ASPECT_DEPTH_BIT ||
                view->k.level0 || view->k.levels != 1 || view->k.layer0 || view->k.layers != 1) continue;
            uint64_t *owners = draw->depth_audit_active && draw->depth_audit.sample.image == image &&
                draw->depth_audit.sample.view == actual->imageView ? draw->depth_audit.held_owners : NULL;
            CbRes *owner = cb_res(ex);
            vk_texture_direct_depth_pair_locked(&owner->images, NVN_HANDLE_TEX(handle), image,
                                                ex->depth.img, ex->depth.tex, owners);
        }
    }
    if (locked) vk_texture_unlock();
}

static void binding_images_publish(VkExec *ex, uint32_t count) {
    CbRes *owner = cb_res(ex);
    if (!owner->images) owner->images = vk_texture_publication_create(NULL, 0, NULL);
    vk_texture_publication_add_and_use(owner->images, ex->dc->bind_images, count);
}

static void plane_targets_before_draw(const VkExec *ex);
#include "vk_cpu_sample_draw.inc"
#include "vk_native_custody_draw.inc"
typedef struct NativeOutputDispatch NativeOutputDispatch;
#include "vk_native_output_draw.inc"
#include "vk_native_output_read.inc"
#include "vk_image_plane_draw.inc"
#include "vk_gpu_output_observer_draw.inc"

// Writes the pipeline's sets from the bound state: set 0, and set 1 with independent layouts. Each is pushed into the
// command buffer, or allocated, written and bound. Prepared packets can retain allocated sets through interleaved
// pipelines and command buffers in one submission. Graphics and compute track bound sets independently; unchanged
// pushes and set binds are omitted only while their pipeline layout and bind-point state remain valid.
// The descriptors go into one packed array d, a VkDescSlot per descriptor in binding order, which a set's update
// template reads directly (VkPipeInfo.tpl); write structs are filled only when a set has no template.
// The actual shader can read more GPA addresses than it writes. The retained table manifest owns
// every reachable mapping; the effect capture only certifies this direct dispatch's finite writes.
static void bind_finite_gpa(VkExec *ex, const VkPipeInfo *info, const GfxShader *shader, VkDescSlot *descriptors) {
    EffectDeclaration *d = effect_current;
    if (!d || !d->gpa || d->gpa_unknown || !d->gpa_count || !d->gpa_prepared || d->gpa_recorded ||
        d->opcode != OP_DISPATCH || info->bind_point != VK_PIPELINE_BIND_POINT_COMPUTE)
        return;
    EffectInputCapture *capture = effect_active_capture(ex, NVN_STAGE_CS);
    const RcRegistryPosition at = vk_exec_resource_position();
    if (!capture || !capture->narrowed || capture->shader != shader ||
        d->gpa_effect_topology != vk_native_effect_topology() ||
        rc_registry_position_compare(capture->read_position, at)) return;
    d->gpa_binding = NULL;
    VkDescSlot *slot = NULL;
    uint32_t offset = 0;
    for (uint32_t i = 0; i < info->n_bindings; ++i) {
        const VkPipeBinding *b = &info->bindings[i];
        if (b->kind == GFX_RES_SSBO && b->res->cbuf_slot == VK_GPA_CB_SLOT) {
            if (slot || b->stage != GFX_STAGE_CS || b->count != 1 || b->type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                !(b->res->flags & 1)) return;
            slot = &descriptors[offset];
        }
        offset += b->count ? b->count : 1;
    }
    if (!slot || slot->buffer.buffer != vk_gpa_info().buffer) return;
    VkDescriptorBufferInfo stable;
    uint64_t generation;
    VkGpaBinding *binding = vk_mem_gpa_binding(d->gpa, at, d->gpa_effect_topology, &stable, &generation);
    if (!binding) return;
    const uint64_t part = vk_regular_buffer_execute_use(binding, REGULAR_STORAGE_GPA_TABLE, stable.buffer);
    vk_gpa_binding_release(binding); // The exact native part now owns the table and its mapped carriers.
    d->gpa_binding = binding;
    d->gpa_binding_generation = generation;
    d->gpa_binding_part = part;
    d->gpa_binding_descriptor = stable;
    slot->buffer = stable;
}

typedef struct {
    PreparedResidencyStats *stats;
    uint64_t began, ubo_ns, lookup_ns[4], lookups[4];
} MixedBindingTiming;

static unsigned mixed_binding_config(void) {
    static unsigned value;
    unsigned mode = __atomic_load_n(&value, __ATOMIC_RELAXED);
    if (!mode) {
        mode = 1u | (rt_knob("MIXED_UNIFORM_GROUP", "1") ? 2u : 0u) |
            (rt_knob("MIXED_BINDING_TIMING", "0") ? 4u : 0u) |
            (rt_knob("MIXED_LAYOUT", "0") ? 8u : 0u);
        __atomic_store_n(&value, mode, __ATOMIC_RELAXED);
    }
    return mode;
}

static void mixed_binding_timing_finish(MixedBindingTiming *sample, int completed) {
    if (!sample->began) return;
    PreparedResidencyStats *stats = sample->stats;
    if (!completed) ++stats->mixed_refused;
    else {
        ++stats->mixed_complete;
        stats->mixed_loop_ns += kern_now_ns() - sample->began;
        stats->mixed_ubo_ns += sample->ubo_ns;
        stats->mixed_group_hits += sample->lookups[3];
        stats->mixed_fresh_lookups += sample->lookups[2];
        stats->mixed_no_snapshot += sample->lookups[1];
        stats->mixed_group_ns += sample->lookup_ns[3];
        stats->mixed_fresh_ns += sample->lookup_ns[2];
        stats->mixed_no_snapshot_ns += sample->lookup_ns[1];
    }
    sample->began = 0;
}

static void mixed_binding_timing_abort(MixedBindingTiming *sample) {
    mixed_binding_timing_finish(sample, 0);
}

static unsigned live_binding_kind(const VkPipeBinding *binding) {
    switch (binding->kind) {
    case VK_PIPE_SUPPORT: return VK_BR_SUPPORT;
    case GFX_RES_UBO: return VK_BR_UBO;
    case GFX_RES_SSBO: return VK_BR_SSBO;
    case GFX_RES_TEX: case GFX_RES_IMG:
        if (binding->type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||
            binding->type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) return VK_BR_TEXEL;
        return binding->kind == GFX_RES_TEX ? VK_BR_TEXTURE : VK_BR_IMAGE;
    default: return VK_BR_KINDS;
    }
}

static void live_write_shape(VkWriteDescriptorSet *write, const VkPipeBinding *binding, uint32_t count,
                             unsigned kind, VkDescSlot *slot, VkBufferView *texel) {
    *write = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstBinding = binding->binding, .descriptorCount = count, .descriptorType = binding->type};
    switch (vk_bind_recipe_write_kind(kind)) {
    case 0: write->pBufferInfo = &slot->buffer; break;
    case 1: write->pImageInfo = &slot->image; break;
    default: write->pTexelBufferView = texel; break;
    }
}

static int mixed_layout_write_shapes(DrawCtx *cx, const VkBindRecipe *plan) {
    if (cx->mixed_layout_writes == plan) return 0;
    for (uint32_t s = 0; s < plan->n_sets; s++) {
        if (plan->info->tpl[s]) continue;
        const VkBindRecipeSet *set = &plan->sets[s];
        for (uint32_t i = set->lo; i < set->hi; i++) {
            const VkBindRecipeOp *op = &plan->op[i];
            live_write_shape(&cx->mixed_w[i], op->binding, op->count, op->kind,
                             cx->bind_d + op->first, cx->bind_bv + op->first);
        }
    }
    cx->mixed_layout_writes = plan;
    return 1;
}

static int mixed_layout_has_snapshot(const DrawCtx *cx) {
    for (unsigned i = 0; i < cx->regular_count; i++)
        if (cx->regular_reads[i].provider == REGULAR_BUFFER_SUBMIT_SNAPSHOT) return 1;
    return 0;
}

// Both walkers use the same ordered resolvers. The indexed entry uses compiled member coordinates and shape;
// the scalar entry derives them from the pipeline and remains the compatibility and A/B route.
static __attribute__((always_inline)) inline uint32_t resolve_live_bindings(
        VkExec *ex, const VkPipeInfo *info, const VkBindRecipe *compiled, int indexed, int need_w,
        uint32_t set_split, uint32_t *second_set, int mixed_uniforms, VkMixedUniformGroup *mixed_group,
        MixedBindingTiming *mixed_timing, int plane_sample, int native_output_read, int native_content,
        int cpu_sample, int observe_output, unsigned *observe_route) {
    DrawCtx *cx = ex->dc;
    VkDescSlot *d = cx->bind_d;
    VkBufferView *bv = cx->bind_bv;
    uint32_t nd = 0;
    const uint32_t n_ops = indexed ? compiled->n_ops : info->n_bindings;
    for (uint32_t i = 0; i < n_ops; i++) {
        const VkPipeBinding *b = &info->bindings[i];
        const GfxShaderRes *r = b->res;
        const VkBindRecipeOp *op = indexed ? &compiled->op[i] : NULL;
        const unsigned kind = indexed ? op->kind : live_binding_kind(b);
        const uint32_t first = indexed ? op->first : nd;
        const uint32_t cnt = indexed ? op->count : (b->count ? b->count : 1);
        const int st = indexed ? op->stage : nvn_stage_of(b->stage);
        if (!indexed) {
            if (nd + cnt > MAX_DESC) rt_fatal("vk: %u descriptors exceed the replay's %d", nd + cnt, MAX_DESC);
            memset(cx->bind_images + nd, 0, cnt * sizeof cx->bind_images[0]);
            if (i == set_split) *second_set = nd;
        }
        VkDescSlot *o = &d[first];
        cx->resolved_descriptor_set = b->set;
        switch (kind) {
        case VK_BR_SUPPORT: {
            float in[3];
            support_in(ex, in);
            if (!cx->B.sup_valid || memcmp(in, cx->B.sup_in, sizeof in)) {   // support_fill reads only these
                uint8_t tmp[SUPPORT_BYTES];
                support_fill(tmp, in[0], in[1], in[2]);
                memcpy(cx->B.sup_in, in, sizeof in);
                // a new buffer only when the contents changed
                if (!cx->B.sup_valid || memcmp(tmp, cx->B.support, SUPPORT_BYTES)) {
                    VkBuffer sb;
                    VkDeviceSize so;
                    memcpy(scratch(ex, SUPPORT_BYTES, &sb, &so), tmp, SUPPORT_BYTES);
                    memcpy(cx->B.support, tmp, SUPPORT_BYTES);
                    cx->B.sup_buf = sb, cx->B.sup_off = so, cx->B.sup_valid = 1;
                }
            }
            o->buffer = (VkDescriptorBufferInfo){cx->B.sup_buf, cx->B.sup_off, SUPPORT_BYTES};
            break;
        }
        case VK_BR_UBO: {
            uint64_t bt = bt_now();
            for (uint32_t k = 0; k < cnt; k++) {
                if (pb_take(ex, b, first + k, k, &o[k])) continue;
                cx->inline_uniform_binding = 1;
                int slot = indexed ? compiled->input[first + k].slot : r->slot + (int)k;
                uint32_t *hint = mixed_uniforms && (unsigned)slot - 3u < 18u
                    ? &cx->mixed_uniform_region[st][slot - 3] : NULL;
                MixedLookupTiming lookup = {0};
                const uint64_t uniform_started = mixed_timing->began ? kern_now_ns() : 0;
                o[k].buffer = ubo_info_with_hint(ex, st, slot, hint,
                    hint && (unsigned)st <= NVN_STAGE_FS ? mixed_group : NULL, uniform_started ? &lookup : NULL);
                if (uniform_started) {
                    mixed_timing->ubo_ns += kern_now_ns() - uniform_started;
                    ++mixed_timing->lookups[lookup.outcome];
                    mixed_timing->lookup_ns[lookup.outcome] += lookup.ns;
                }
                cx->inline_uniform_binding = 0;
                pb_keep(cx, first + k, &o[k]);
            }
            vk_exec_frame.bind_buf_ns += (uint64_t)(bt_now() - bt);
            break;
        }
        case VK_BR_SSBO: {
            uint64_t bt = bt_now();
            for (uint32_t k = 0; k < cnt; k++) {
                if (pb_take(ex, b, first + k, k, &o[k])) continue;
                o[k].buffer = r->flags & 1 ? cx->storage_buffers[i] : ssbo_info(ex, st, r, 0);
                pb_keep(cx, first + k, &o[k]);
            }
            vk_exec_frame.bind_buf_ns += (uint64_t)(bt_now() - bt);
            break;
        }
        case VK_BR_TEXEL:
            for (uint32_t k = 0; k < cnt; k++) {
                o[k] = (VkDescSlot){0};
                o[k].view = Z.zview;
                if (need_w) bv[first + k] = Z.zview;
            }
            break;
        case VK_BR_TEXTURE:
        case VK_BR_IMAGE: {
            const int img = kind == VK_BR_IMAGE;
            const int cpu_member = cpu_sample && (indexed
                ? (compiled->cpu_sample_ops[i / 64] >> (i % 64)) & 1u : cpu_sample_binding(b));
            const int output_member = (observe_output || native_output_read) &&
                native_output_read_matches(info, compiled, b);
            const int plane_member = plane_sample && plane_sample_binding(b);
            int locked = 0;   // tex_info looks up with the texture lock held; kept descriptors (pb_take) need none
            // the context's memo (TexMemo) for sampled textures while other threads record (the lock is free
            // otherwise), outside a dispatch's depth twins and DLSS's stand-in image, with the generations read
            // before any lookup below
            int tm = !img && !r->exact && td_mode() == 1 && !vk_dlaa_swap_img && !twin_dispatch && vk_exec_shared();
            uint32_t tg = tm ? vk_texture_slots_gen() : 0, te = tm ? vk_texture_epoch() : 0;
            uint32_t ts = tm ? vk_sampler_gen() : 0;
            for (uint32_t k = 0; k < cnt; k++) {
                int slot = indexed ? compiled->input[first + k].slot : r->slot + (int)k;
                uint64_t h = 0;
                if (indexed) h = prepared_handle(ex, &compiled->input[first + k]);
                else if (img) h = slot >= 0 && slot < 32 ? ex->img[st][slot] : 0;
                else h = slot >= 0 && slot < 128 ? ex->tex[st][slot] : 0;
                const int observe_read = observe_output && h && output_member;
                if (plane_member && h) {
                    if (!locked) ROUTE_CALL(ROUTE_LOCK, vk_texture_lock()), locked = 1;
                    if (plane_sample_bind(ex, b, h, first + k, &o[k].image)) {
                        depth_audit_note_locked(ex, b, k, h, cx->bind_images[first + k], &o[k].image);
                        o[k].w[2] = (uint32_t)o[k].image.imageLayout;
                        if (observe_read) *observe_route = VN_BIND_RETAINED;
                        continue;
                    }
                }
                if (native_output_read && h && output_member) {
                    if (!locked) ROUTE_CALL(ROUTE_LOCK, vk_texture_lock()), locked = 1;
                    if (native_output_read_bind(ex, b, h, first + k, &o[k].image)) {
                        o[k].w[2] = (uint32_t)o[k].image.imageLayout;
                        if (observe_read) *observe_route = VN_BIND_RETAINED;
                        continue;
                    }
                }
                if (native_content && h && native_dispatch_binding(b, OP_DISPATCH)) {
                    if (!locked) ROUTE_CALL(ROUTE_LOCK, vk_texture_lock()), locked = 1;
                    if (native_content_bind(ex, b, h, first + k, &o[k].image)) {
                        o[k].w[2] = (uint32_t)o[k].image.imageLayout;
                        continue;
                    }
                }
                if (cpu_member && h) {
                    if (!locked) ROUTE_CALL(ROUTE_LOCK, vk_texture_lock()), locked = 1;
                    int status = cpu_sample_bind_locked(ex, b, h, slot, first + k, &o[k]);
                    if (status == VK_TEXTURE_SAMPLE_READY) {
                        if (cx->pb_e && first + k < PB_DESC) cx->pb_e->ok[first + k] = 0;
                        continue;
                    }
                    if (status == VK_TEXTURE_SAMPLE_DEFERRED) {
                        vk_texture_unlock();
                        cx->pb_e = NULL;
                        return UINT32_MAX;
                    }
                    if (status == VK_CPU_SAMPLE_CANCELED) {
                        vk_texture_unlock();
                        cpu_sample_draw_release(cx);
                        cancel_unrecorded_writes(ex);
                        cx->pb_e = NULL;
                        cx->cpu_sample_canceled = 1;
                        return UINT32_MAX;
                    }
                    if (status == VK_TEXTURE_SAMPLE_UNAVAILABLE)
                        rt_fatal("vk: original CPU sample unavailable at slot %d", NVN_HANDLE_TEX(h));
                }
                if (cpu_sample && locked && cx->pb_e) vk_texture_unlock(), locked = 0;
                if (pb_take(ex, b, first + k, k, &o[k])) {
                    if (locked) depth_audit_note_locked(ex, b, k, h, cx->bind_images[first + k], &o[k].image);
                    else depth_audit_note(ex, b, k, h, cx->bind_images[first + k], &o[k].image);
                    if (observe_read) *observe_route = VN_BIND_DESCRIPTOR_MEMO;
                    continue;
                }
                uint64_t tt = bt_now();
                TexMemo *m = tm && h ? &cx->TM[(h * 0x9E3779B97F4A7C15ull ^ (uint64_t)r->type << 9 ^
                                                (uint64_t)r->separate) >> 55 & (TM_N - 1)] : NULL;
                uint64_t authority = rc_registry_authority_epoch(rc_registry_runtime());
                if (authority && m && m->authority == authority && m->valid && m->h == h && m->type == r->type && m->separate == (uint8_t)r->separate &&
                    m->ep == te && m->sg == ts && slot_still(&m->gen, m->tok, h, tg) &&
                    direct_native_memo_current(ex, h, m->image, m->out.imageView)) {
                    o[k].image = m->out;
                    cx->bind_images[first + k] = m->image;
                    if (observe_read) *observe_route = VN_BIND_TEXTURE_MEMO;
                    o[k].image.imageLayout = m->image && ex->nfbl && in_fbl(ex, m->image)
                                                 ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT
                                                 : VK_IMAGE_LAYOUT_GENERAL;
                } else {
                    if (!locked) ROUTE_CALL(ROUTE_LOCK, vk_texture_lock()), locked = 1;
                    VkImage ti = VK_NULL_HANDLE;
                    uint64_t tok = m ? token_of(h) : 0;   // before the lookup
                    tex_info(ex, r, h, img, r->separate, &o[k].image, &ti);
                    cx->bind_images[first + k] = ti;
                    if (m) *m = (TexMemo){.h = h, .tok = tok, .authority = authority, .gen = tg, .ep = te, .sg = ts, .type = r->type,
                                          .separate = (uint8_t)r->separate, .valid = 1, .image = ti,
                                          .out = o[k].image};
                }
                if (locked) depth_audit_note_locked(ex, b, k, h, cx->bind_images[first + k], &o[k].image);
                else depth_audit_note(ex, b, k, h, cx->bind_images[first + k], &o[k].image);
                vk_exec_frame.bind_tex_ns += (uint64_t)(bt_now() - tt);
                o[k].w[2] = (uint32_t)o[k].image.imageLayout;   // zero the tail padding
                pb_keep(cx, first + k, &o[k]);
            }
            if (locked) vk_texture_unlock();
            break;
        }
        default:
            rt_fatal("vk: binding %u has an unknown kind %d", (unsigned)b->binding, (int)b->kind);
        }
        if (!indexed) {
            if (need_w) live_write_shape(&cx->bind_w[i], b, cnt, kind, o, bv + nd);
            nd += cnt;
        }
    }
    return indexed ? compiled->n_desc : nd;
}

static void bind_resources(VkExec *ex, const VkPipeInfo *info, uint32_t native_opcode, const GfxShader *compute_shader) {
    RWT_STAGE(work_descriptors, RWT_STAGE_DESCRIPTORS);
    ROUTE_STAGE(route_bind, ROUTE_BIND);
    DrawCtx *const cx = ex->dc;
    MixedBindingTiming mixed_timing __attribute__((cleanup(mixed_binding_timing_abort))) = {0};
    cx->ordered_bound_info = NULL;
    cx->ordered_bound_desc = NULL;
    pool_domain_begin(ex, info);
    if (effect_current) {
        effect_current->reused_resolved_packet = 0;
        effect_current->reused_buffer_sets = 0;
    }
    regular_begin(ex);
    cx->inline_uniform_count = cx->inline_uniform_binding = 0;
    cx->regular_graphics = info->bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS;
    cx->direct_native_count = 0;
    cx->direct_native_issue.owner = 0;
    cx->depth_audit_active = cx->regular_graphics && depth_audit_possible(ex);
    cx->depth_audit.cut = (RcRegistryPosition){0};
    cpu_sample_draw_begin(ex);
    cx->cpu_sample_canceled = 0;
    cx->n_custody = 0;
    cx->plane_storage_count = 0;
    cx->compute_write_count = 0;
    cx->compute_decline_count = 0;
    cx->compute_read_count = 0;
    cx->original_direct_compute = native_opcode == OP_DISPATCH && compute_shader && effect_current &&
        effect_current->opcode == OP_DISPATCH && effect_current->shader[NVN_STAGE_CS] == compute_shader &&
        gfx_shader_write_inventory_complete(compute_shader);
    if (native_opcode) cx->native_output = (NativeOutputDispatch){0};
    cx->native_output_read.view = VK_NULL_HANDLE;
    cx->plane_sample.view = VK_NULL_HANDLE;
    const int observe_output = vk_gpu_output_observer_on();
    unsigned observe_route = VN_BIND_LIVE;
    if (observe_output) {
        gpu_output_draw.exec = NULL;
        native_output_bind_outcome = 0;
    }
    if (native_opcode == OP_DISPATCH) memset(cx->native_selected, 0, sizeof cx->native_selected);

    uint64_t prep_bind_start = PC_BEGIN(cx);
    VkWriteDescriptorSet *w = cx->bind_w;
    VkDescSlot *d = cx->bind_d;
    if (info->n_bindings > MAX_BINDINGS) rt_fatal("vk: %u descriptor bindings exceed the replay's %d", info->n_bindings, MAX_BINDINGS);
    const int gfx = info->bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS;
    const int mode = resource_prep_mode();
    uint64_t prep_lookup_start = PC_NOW(cx);
    const VkBindRecipe *compiled = mode && !ex->tonemap_extent.width
        ? RWT_CALL(RWT_STAGE_RECIPE, binding_recipe(ex, info)) : NULL;
    PC_TIME(cx, PCT_LOOKUP, prep_lookup_start);
    uint32_t cpu_generation = 0;
    int cpu_sample;
    {
        RWD_STAGE(work_bind_gate, RWT_STAGE_BIND_GATES);
        if (mode == 1 && gfx && !cpu_sample_retry_active(ex))
            cpu_generation = prepared_cpu_sample_generation(ex, compiled);
        if (cpu_generation) {
            cpu_sample = 0;
            if (route_cadence_on || (rt_trace & RT_TRACE_PERF)) cx->prep_residency.cpu_gate_hits++;
            RWT_COUNT(RWT_COUNT_CPU_GATE_SKIP, 1);
        } else cpu_sample = cpu_sample_draw_candidate(ex, info, compiled, &cpu_generation);
    }
    RWD_STAGE(work_bind_writes, RWT_STAGE_BIND_WRITES);
    // Writable storage ranges participate even when descriptor packets or whole bindings are reused. Resolve them
    // first so no sampled binding can certify an overlapping CPU source during this command's preparation.
    cancel_unrecorded_writes(ex);
    uint64_t pending[2];
    if (compiled) memcpy(pending, compiled->writable_buffers, sizeof pending);
    for (uint32_t i = compiled ? vk_bind_recipe_next_op(pending) : 0; i < info->n_bindings;
         i = compiled ? vk_bind_recipe_next_op(pending) : i + 1) {
        const VkPipeBinding *b = &info->bindings[i];
        if (b->kind == GFX_RES_SSBO && (b->res->flags & 1)) {
            const int stage = nvn_stage_of(b->stage);
            cx->resolved_descriptor_set = b->set;
            cx->storage_buffers[i] = ssbo_info(ex, stage, b->res, 1);
            shader_buffer_trace_packed(ex, stage, b->res, cx->storage_buffers[i]);
        }
    }
    if (!prepare_storage_images(ex, info, compiled)) {
        cx->B.res_valid = 0;
        PC_END(cx, prep_bind_start);
        return;
    }
#if NX2NAVI_REPLAY_WORK && NX2NAVI_REPLAY_WORK_DESCRIPTORS
    RWT_STAGE_END(work_bind_writes);
#endif
    bind_stats(info);
    int native_content = 0;
    if (native_opcode == OP_DISPATCH && !info->pool && !ex->nfbl && !ex->tonemap_extent.width && !vk_dlaa_swap_img) {
        ROUTE_CALL(ROUTE_LOCK, vk_texture_lock());
        native_content = vk_texture_native_content_active_locked(ex->fence);
        vk_texture_unlock();
    }
    // This fullscreen draw binds the reconstructed scene view chosen during replay.
    // Resolve its descriptors here even if a packet was prepared against the guest view.
    int other_exact_inputs=effect_current && (effect_current->image_count || (effect_capture_enabled() && effect_current->gpa));
    const EffectDeclaration *captured = other_exact_inputs ? NULL : effect_for_program(ex);
    if (captured) {
        for (unsigned st = 0; st < 8; ++st) {
            if (captured->capture[st] && captured->capture[st]->narrowed) {
                other_exact_inputs = 1;
                break;
            }
        }
    }
    const unsigned read_gate = native_output_read_path(ex, info, compiled);
    int native_output_read = read_gate == VN_READ_READY;
    PlaneSampleGate plane_gate = plane_sample_gate(ex, info);
choose_binding_route:
    cx->depth_audit.cut = (RcRegistryPosition){0};
    observe_route = VN_BIND_LIVE;
    cx->inline_uniform_count = 0;
    const int plane_sample = plane_gate.possible;
    const int exact_inputs = other_exact_inputs || native_content || native_output_read || plane_sample ||
        (info->bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS && inline_uniform_bind_needed(ex, info));
    int prep_mode = ex->tonemap_extent.width || exact_inputs || cpu_sample ? 0 : mode;
    const int mixed_uniforms = mode == 1 && gfx && !ex->tonemap_extent.width && (exact_inputs || cpu_sample);
    const unsigned mixed_mode = mixed_uniforms ? mixed_binding_config() : 0;
    VkMixedUniformGroup *mixed_group = (mixed_mode & 2) && !cx->mo_ovr_on && !cx->sf_mvprev && !cx->mfb_stage
        ? &cx->mixed_uniform_group : NULL;
    if(exact_inputs) cx->B.res_valid=0;
    if (ex->tonemap_extent.width) cx->B.res_valid = 0;
    // Establish the completion owner before resolving or inspecting pointers retained from a previous submission.
    if (prep_mode) cb_res(ex);
    const VkBindRecipe *recipe = prep_mode ? compiled : NULL;
    uint64_t prep_instance_start = PC_NOW(cx);
    PreparedBindings *prepared = recipe ? RWT_CALL(RWT_STAGE_INSTANCE, prepared_instance(ex, recipe)) : NULL;
    // prepared_instance rejects the old owner before any retained resource or packet is consumed. Check mode
    // independently verifies that contract without adding duplicate owner checks to every ordinary draw.
    if (prep_mode == 2 && prepared && (prepared->owner != cx->res || prepared->fence != ex->fence ||
                                     prepared->capture != vk_usnap_capture()))
        rt_fatal("vk_exec: prepared descriptor owner differs from current submission");
    PC_TIME(cx, PCT_INSTANCE, prep_instance_start);
    if (recipe && !prepared) recipe = NULL;
    if (prepared) {
        prepared->cpu_sample_ineligible = cpu_generation != 0;
        prepared->cpu_sample_generation = cpu_generation;
    }
    if (plane_sample_gate_changed(ex, info, &plane_gate)) goto choose_binding_route;
    if (gfx && (rt_trace & RT_TRACE_PERF)) {
        cx->prep_residency.graphics_attempts++;
        cx->prep_residency.graphics_prepared += prepared != NULL;
        cx->prep_residency.graphics_exact += exact_inputs;
    }
    DescriptorState *state = &cx->B.descriptors[!gfx];
    DsSig *sig = &cx->DS[!gfx];
    int skip = gfx && !recipe && !ex->tonemap_extent.width && !exact_inputs && !cpu_sample ? bind_skip_on() : 0;
    int same = 0, was_valid = cx->B.res_valid;
    if (cpu_sample) cx->B.res_valid = 0;
    if (recipe) cx->B.res_valid = 0, cx->RS.rec = 0;
    if (skip) {
        uint64_t sig_t0 = bt_now();
        same = bind_sig(ex, info);
        if (same && !binding_images_current(ex, info)) same = 0;
        vk_exec_frame.bind_sig_ns += (uint64_t)(bt_now() - sig_t0);
        if (same && was_valid && skip == 1 && prep_mode != 2 && cx->res &&
            cx->res_fence == ex->fence && cx->res->images) {
            if (plane_sample_gate_changed(ex, info, &plane_gate)) goto choose_binding_route;
            for (int i = 0; i < cx->RS.ncnt; i++) vk_mem_count(cx->RS.cnt[i].cls, cx->RS.cnt[i].use, cx->RS.cnt[i].bytes);
            direct_depth_descriptors(ex, info, cx->bind_d);
            vk_texture_publication_use(cx->res->images);
            BS.bind_skip++;
            if (effect_current) effect_current->reused_resolved_packet = 1;
            if (observe_output) gpu_output_capture(ex, info, NULL, native_opcode, VN_BIND_BIND_MEMO, read_gate);
            cx->ordered_bound_info = info;
            ex->recorded++;
            PC_END(cx, prep_bind_start);
            return;
        }
        cx->B.res_valid = 0;   // until the build below ends
        if (skip == 2) memcpy(cx->RS.pcnt, cx->RS.cnt, sizeof cx->RS.cnt), cx->RS.pncnt = cx->RS.ncnt;
        cx->RS.rec = 1, cx->RS.ncnt = 0, cx->RS.cnt_over = 0, cx->RS.volatile_ = 0, cx->RS.cmds = 0;
    }
    // The fast check above observed a tentative old packet. A new resolution owns the final descriptors.
    cx->depth_audit.cut = (RcRegistryPosition){0};
    cx->pb_e = NULL;
    if (!recipe && gfx && !cx->mo_ovr_on && !exact_inputs && pb_on()) {
        uint64_t g[PB_G];
        pb_globals(ex, g);
        cx->pb_e = pb_entry(cx, info, g);
    }
    const int measure_layout = route_cadence_work_capture;
    const int layout_eligible = ((mixed_mode & 8) || measure_layout) && !recipe && mixed_uniforms && cpu_sample &&
        compiled && compiled->mixed_layout && effect_current &&
        (effect_current->opcode == OP_DRAW || effect_current->opcode == OP_DRAW_IDX) &&
        !cx->mo_ovr_on && !cx->sf_mvprev && !vk_dlaa_swap_img && !vk_exec_in_chunk() &&
        (!info->pool || !nvn_texture_pool_publication_token(ex->tex_pool)) && vk_usnap_capture();
    const int live_layout = layout_eligible && (mixed_mode & 8);
    uint64_t layout_started = 0;
    int layout_templates = 0;
    if (layout_eligible && measure_layout) {
        static _Thread_local uint32_t layout_sample;
        cx->prep_residency.layout_attempts++;
        cx->prep_residency.layout_indexed += live_layout;
        if (!(++layout_sample & 127u)) layout_started = kern_now_ns();
    }
    w = cx->bind_w; // route retries may select the ordinary writer
    uint32_t n_sets = info->n_sets ? info->n_sets : 1;
    uint32_t lo[2] = {0, 0}, hi[2] = {0, 0}, d0[2] = {0, 0};   // bindings [lo, hi) and first descriptor per set
    int need_w = 0;                                             // a set without a template: fill the write structs
    int stable_draw = 0;
    if (recipe) {
        n_sets = recipe->n_sets, need_w = recipe->need_w;
        for (uint32_t s = 0; s < n_sets; s++) {
            lo[s] = recipe->sets[s].lo, hi[s] = recipe->sets[s].hi, d0[s] = recipe->sets[s].first;
        }
        d = recipe->n_desc ? prepared->desc : cx->bind_d;
        RWT_CALL(RWT_STAGE_RESOLVE, ROUTE_CALL(ROUTE_RESOURCE, ({
            if (prep_mode == 1 && gfx && recipe->only_reads && !recipe->need_w) {
                stable_draw = prepared_resolve_read_only(ex, prepared);
                if (route_cadence_on || (rt_trace & RT_TRACE_PERF)) {
                    cx->prep_residency.stable_attempts++;
                    cx->prep_residency.stable_hits += stable_draw;
                }
            }
            if (!stable_draw)
                prepared_resolve(ex, prepared, prep_mode == 2, gfx);
        })));
        observe_route = VN_BIND_PREPARED;
    } else if (live_layout) {
        n_sets = compiled->n_sets;
        need_w = compiled->need_w;
        for (uint32_t s = 0; s < n_sets; s++) {
            lo[s] = compiled->sets[s].lo;
            hi[s] = compiled->sets[s].hi;
            d0[s] = compiled->sets[s].first;
        }
        memset(cx->bind_images, 0, compiled->n_desc * sizeof cx->bind_images[0]);
        if (need_w) {
            layout_templates = mixed_layout_write_shapes(cx, compiled);
            w = cx->mixed_w;
        }
    } else for (uint32_t s = 0, i0 = 0; s < n_sets; s++) {
        uint32_t i1 = i0;
        while (i1 < info->n_bindings && (n_sets == 1 || info->bindings[i1].set == s)) i1++;
        lo[s] = i0, hi[s] = i1, i0 = i1;
        if (i1 > lo[s] && !info->tpl[s]) need_w = 1;
    }
    uint32_t nd = recipe ? recipe->n_desc : 0;
    if (prepared) {
        memset(cx->bind_images, 0, nd * sizeof cx->bind_images[0]);
        binding_images_prepared(ex, prepared);
    }
    if ((mixed_mode & 4) && route_cadence_work_capture) {
        static _Thread_local uint32_t selection;
        ++cx->prep_residency.mixed_attempts;
        if (!(++selection & 255u))
            mixed_timing = (MixedBindingTiming){.stats = &cx->prep_residency, .began = kern_now_ns()};
    }
    if (!recipe) {
        nd = live_layout
            ? resolve_live_bindings(ex, info, compiled, 1, need_w, UINT32_MAX, &d0[1], mixed_uniforms,
                mixed_group, &mixed_timing, plane_sample, native_output_read, native_content,
                cpu_sample, observe_output, &observe_route)
            : resolve_live_bindings(ex, info, compiled, 0, need_w, n_sets == 2 ? lo[1] : UINT32_MAX,
                &d0[1], mixed_uniforms, mixed_group, &mixed_timing, plane_sample, native_output_read, native_content,
                cpu_sample, observe_output, &observe_route);
        if (nd == UINT32_MAX) {
            PC_END(cx, prep_bind_start);
            return;
        }
    }
    cx->pb_e = NULL;
    if (plane_sample_gate_changed(ex, info, &plane_gate)) {
        mixed_binding_timing_finish(&mixed_timing, 0);
        cx->RS.rec = 0;
        cx->native_output_read.view = VK_NULL_HANDLE;
        if (observe_output) native_output_bind_outcome = 0;
        cpu_sample_draw_begin(ex);
        goto choose_binding_route;
    }
    if (layout_eligible && measure_layout) {
        PreparedResidencyStats *layout_stats = &cx->prep_residency;
        layout_stats->layout_complete++;
        layout_stats->layout_ops += compiled->n_ops;
        layout_stats->layout_members += nd;
        layout_stats->layout_templates += layout_templates;
        if (layout_started) {
            layout_stats->layout_ns += kern_now_ns() - layout_started;
            layout_stats->layout_samples++;
            layout_stats->layout_mixed_samples += cx->cpu_sample_count && mixed_layout_has_snapshot(cx);
        }
    }
    mixed_binding_timing_finish(&mixed_timing, 1);
    if (prepared && prepared->regular_snapshot_desc) {
        uint32_t j = prepared->regular_snapshot_desc - 1, member = prepared->regular_snapshot_member;
        regular_submit_snapshot(ex, (int)(member / 32), (int)(member % 32), &prepared->slot[j].lease, d[j].buffer, 0);
    }
    // Descriptor memo hits still carry exact image identity. Keep their lifetime with the existing immutable
    // packet/pool completion owner, then capture this actual recording segment, including split submissions.
    {
        RWD_STAGE(work_bind_lifetime, RWT_STAGE_BIND_LIFETIME);
        direct_depth_descriptors(ex, info, d);
        binding_images_publish(ex, nd);
        direct_native_bound(ex, d, nd);
    }
    if (native_opcode == OP_DISPATCH) bind_finite_gpa(ex, info, compute_shader, d);
    if (native_opcode) native_dispatch_capture(ex, info, d, native_opcode);
    if (native_opcode == OP_DISPATCH) native_output_capture(ex, info, d);
    if (native_opcode == OP_DISPATCH) compute_storage_prepare_outputs(ex, info, d);
    if (native_opcode == OP_DISPATCH || native_opcode == OP_DISPATCH_IND)
        plane_storage_before_dispatch(ex, info, d);
    if (native_opcode == OP_DISPATCH) compute_storage_retain_reads(ex, info, d, nd);
    if (observe_output) gpu_output_capture(ex, info, d, native_opcode, observe_route, read_gate);
    cx->prepared_last = prepared;
    uint64_t prep_packet_start = PC_NOW(cx);
    uint64_t push_t0 = bt_now();
    // An empty set 1 (a fragment stage without resources: depth and shadow draws) starts past the last binding, which
    // the loop never reaches: d0[1] stayed 0 and set 0 was pushed with 0 bytes, so the driver read stale descriptors
    if (n_sets == 2 && lo[1] == hi[1]) d0[1] = nd;
    // Under the validation layer, a new graphics layout binds set 1 before set 0 is pushed or bound. The layer (SDK
    // 1.4.363, PipelineLayoutCompatDef::operator==) takes any two INDEPENDENT_SETS layouts as compatible, so
    // vkCmdPushDescriptorSetKHR keeps the push set it made for an earlier layout and drops writes to bindings that
    // layout lacks (false VUID-vkCmdDrawIndexed-None-08114, then an access violation inside the layer). A bind at set 1
    // disturbs set 0 by its canonical id, which drops the layer's push set: the push after it gets a new one.
    int set1_first = 0;
    unsigned bound_sets = stable_draw ? prepared_bound_sets(info, prepared, state, push_skip_on()) : 0;
    if (bound_sets) {
        if (route_cadence_on || (rt_trace & RT_TRACE_PERF)) cx->prep_residency.stable_set_hits += __builtin_popcount(bound_sets);
        if (bound_sets & 1) {
            if (info->push) BS.push_skip++;
            else BS.set_reuse++;
        }
        if (bound_sets & 2) {
            if (info->push1) BS.push_skip++;
            else BS.set_reuse++;
        }
        if (effect_current) effect_current->reused_buffer_sets |= (uint8_t)bound_sets;
    }
    if (info->layout != state->layout) {
        state->layout = info->layout;
        state->bound[0] = state->bound[1] = VK_NULL_HANDLE;
        state->pushed[0] = state->pushed[1] = 0;
        set1_first = gfx && n_sets == 2 && vk_ctx()->validation;
    }
    for (uint32_t k = 0; !bound_sets && k < n_sets; k++) {
        uint32_t s = set1_first ? 1 - k : k, i0 = lo[s], i1 = hi[s];
        const VkDescSlot *ds = &d[d0[s]];
        uint32_t dbytes = (uint32_t)(((s + 1 < n_sets ? d0[s + 1] : nd) - d0[s]) * sizeof *d);
        if (s && i1 == i0) {
            if (set1_first) {
                VkDescriptorSet set = alloc_set(ex, info->set_layout1);
                vkCmdBindDescriptorSets(ex->cb, info->bind_point, info->layout, 1, 1, &set, 0, NULL);
                state->bound[1] = set, state->pushed[1] = 0;
                cx->RS.cmds++;
            }
            continue;
        }
        const DescriptorPacket *packet = NULL;
        int push_equal = -1, last_equal = -1;
        if (prepared) {
            packet = prepared->set[s].packet;
            if (!packet) {
                // Switching recipes need not duplicate identical immutable bytes. Vulkan set reuse below also
                // checks the set layout; push suppression requires the complete pipeline layout to stay bound.
                if (descriptor_packet_match(state->push_packet[s], ds, dbytes, &push_equal)) packet = state->push_packet[s];
                else if (descriptor_packet_match(state->last_packet[s], ds, dbytes, &last_equal)) packet = state->last_packet[s];
                else packet = descriptor_packet(ex, ds, dbytes);
                prepared->set[s].packet = packet;
            }
            if (prep_mode == 2 && packet && !descriptor_packet_equal(packet, ds, dbytes))
                rt_fatal("vk_exec: immutable descriptor packet differs from resolved set %u", s);
        }
        if (s ? info->push1 : info->push) {
            uint32_t n = (gfx || prepared) && push_skip_on() ? dbytes : 0;
            // Bytes cannot suppress a push after its binding state was disturbed. Avoid the comparison entirely
            // in that case, or when suppression is disabled; n is then otherwise exactly dbytes.
            int equal = n && state->pushed[s] && (state->push_packet[s]
                ? (packet == state->push_packet[s] || descriptor_packet_match(state->push_packet[s], ds, n, &push_equal))
                : sig->pn[s] == n && !memcmp(sig->psig[s], ds, n));
            if (equal) {
                BS.push_skip++;
                if (effect_current) effect_current->reused_buffer_sets |= (uint8_t)(1u << s);
                continue;
            }
            if (info->tpl[s]) {
                if (packet) rec_push_tpl_retained(vk_pipeline_push_tpl_fn(), ex->cb, info->tpl[s], info->layout,
                                                   s, packet->data, packet->bytes);
                else rec_push_tpl(vk_pipeline_push_tpl_fn(), ex->cb, info->tpl[s], info->layout, s, ds, dbytes);
            } else rec_push(vk_pipeline_push_fn(), ex->cb, info->bind_point, info->layout, s, i1 - i0, w + i0);
            BS.push++;
            cx->RS.cmds++;
            state->bound[s] = VK_NULL_HANDLE, state->pushed[s] = n != 0;
            state->push_packet[s] = n ? packet : NULL;
            if (n) {
                sig->pn[s] = n;
                if (!packet) memcpy(sig->psig[s], ds, n);
            }
        } else {
            VkDescriptorSetLayout sl = s ? info->set_layout1 : info->set_layout;
            VkDescriptorSet set = packet ? prepared->set[s].allocated : VK_NULL_HANDLE;
            int reuse = gfx || prepared;
            if (!set && reuse && state->last[s] && state->last_layout[s] == sl) {
                int equal = state->last_packet[s]
                    ? (packet == state->last_packet[s] || descriptor_packet_match(state->last_packet[s], ds, dbytes, &last_equal))
                    : sig->n[s] == dbytes && !memcmp(sig->sig[s], ds, dbytes);
                if (equal) set = state->last[s];
            }
            if (!set) {
                set = alloc_set(ex, sl);
                write_set(info, s, set, ds, w, i0, i1);
                BS.set_new++;
                cx->RS.cmds++;
            } else {
                BS.set_reuse++;
                if (effect_current) effect_current->reused_buffer_sets |= (uint8_t)(1u << s);
            }
            if (packet) prepared->set[s].allocated = set;
            state->last[s] = set, state->last_layout[s] = sl, state->last_packet[s] = packet;
            sig->n[s] = dbytes;
            if (!packet) memcpy(sig->sig[s], ds, dbytes);
            if (!reuse || state->bound[s] != set) {
                vkCmdBindDescriptorSets(ex->cb, info->bind_point, info->layout, s, 1, &set, 0, NULL);
                state->bound[s] = set, state->pushed[s] = 0;
                cx->RS.cmds++;
            }
        }
    }
    PC_TIME(cx, PCT_PACKET_PUSH, prep_packet_start);
    if (info->pool) {   // set 2: the texture and sampler pools
        PC_COUNT(cx, PC_POOL);
        uint64_t prep_pool_start = PC_NOW(cx);
        int saved_flat3d = flat3d_pool_consuming;
        flat3d_pool_consuming = cx->flat3d_pool_ready;
        sampler_pool_observer_prepare_draw(ex, info);
        pool_domain_prepare(ex, info, d, nd);
        VkDescriptorSet pool = pool_sync_draw(ex, info);
        flat3d_pool_consuming = saved_flat3d;
        if (!pool) {
            if (cx->cpu_sample_canceled) { cpu_sample_draw_release(cx); cancel_unrecorded_writes(ex); }
            PC_END(cx, prep_bind_start);
            return;
        }
        if (!rc_registry_position_valid(cx->indirect_issue_at))
            vkCmdBindDescriptorSets(ex->cb, info->bind_point, info->layout, 2, 1, &pool, 0, NULL);
        cx->RS.volatile_ = 1;   // the pools may change under an equal draw: build the next one again
        PC_TIME(cx, PCT_POOL, prep_pool_start);
    }
    volume_observer_bound(ex, d, nd, info->pool);
    if (skip) {
        cx->RS.rec = 0;
        // An equal next draw records nothing when every push set holds its push (NX2NAVI_PUSH_SKIP on) and nothing made
        // the build unrepeatable; allocated sets are always bound to the one written last.
        int valid = !cx->RS.volatile_ && !cx->RS.cnt_over && cx->RS.hn;
        for (uint32_t s = 0; s < n_sets; s++)
            if (hi[s] > lo[s] && (s ? info->push1 : info->push) && !state->pushed[s]) valid = 0;
        if (skip == 2) {   // with the pipeline info equal (bind_sig), the packed descriptors determine every write
            uint32_t n = (uint32_t)(nd * sizeof *d);
            int wr = n != cx->RS.ckn || memcmp(cx->RS.ck, d, n);
            int cn = cx->RS.ncnt != cx->RS.pncnt ||
                     memcmp(cx->RS.cnt, cx->RS.pcnt, sizeof cx->RS.cnt[0] * (size_t)cx->RS.ncnt);
            if (same && was_valid && (wr || cn || cx->RS.cmds))
                rt_fatal("vk_exec: descriptor build skip check: a draw of program %llu with the inputs of the previous one "
                         "gets %s", (unsigned long long)ex->prog->serial,
                         cx->RS.cmds ? "descriptor commands" : wr ? "other writes" : "other census counts");
            if (same && was_valid) BS.bind_skip++;   // the draws a skip would have spared, compared instead
            cx->RS.ckn = n;
            memcpy(cx->RS.ck, d, n);
        }
        cx->B.res_valid = valid;
        if (valid) resolved_trace_store(ex);
    }
    cx->ordered_bound_info = info;
    cx->ordered_bound_desc = d;
    vk_exec_frame.bind_push_ns += (uint64_t)(bt_now() - push_t0);
    ex->recorded++;
    PC_END(cx, prep_bind_start);
}

// ---- draws

static void bind_pipeline(VkExec *ex, VkPipelineBindPoint bp, VkPipeline p) {
    DrawCtx *const cx = ex->dc;
    int k = bp == VK_PIPELINE_BIND_POINT_COMPUTE;
    if (cx->B.pipe[k] == p) return;
    vkCmdBindPipeline(ex->cb, bp, p);
    ex->recorded++;
    cx->B.pipe[k] = p;
    if (!k) cx->B.st_valid = 0;
}

static VkViewport draw_viewport(VkExec *ex) {
    float x = 0, y = 0, w = (float)ex->pass_w, h = (float)ex->pass_h;
    if (ex->has_vp) {
        float k = ex->pass_scale > 1 ? (float)ex->pass_scale : 1.0f;
        x = ex->vp[0][0] * k, y = ex->vp[0][1] * k, w = ex->vp[0][2] * k, h = ex->vp[0][3] * k;
    }
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (ex->tonemap_extent.width) {
        float sx = (float)ex->tonemap_extent.width / ex->pass_w, sy = (float)ex->tonemap_extent.height / ex->pass_h;
        x *= sx, w *= sx, y *= sy, h *= sy;
    }
    VkViewport v = {x, y + h, w, -h, ex->depth_range[0], ex->depth_range[1]};   // the y flip: negative height
    vk_dlaa_viewport(ex, &v);   // the scene's draws move by the DLAA jitter
    return v;
}

static void record_fixed(VkExec *ex) {
    VkCommandBuffer cb = ex->cb;
    if (ex->dirty & VK_EXEC_DIRTY_VIEWPORT) {
        VkViewport v = draw_viewport(ex);
        vkCmdSetViewportWithCount(cb, 1, &v);
        ex->recorded++;
    }
    if (ex->dirty & VK_EXEC_DIRTY_SCISSOR) {
        VkRect2D r = vk_exec_scissor(ex);
        vkCmdSetScissorWithCount(cb, 1, &r);
        ex->recorded++;
    }
    if (ex->dirty & VK_EXEC_DIRTY_DEPTH_BIAS) {
        // NX2NAVI_DEPTH_BIAS_X scales the constant term (diagnostic): NVN's units are tuned for the Switch's
        // fixed-point depth buffer, and this back end draws into a 32-bit float one, where the same constant means a
        // far smaller offset. If decals z-fight here, this multiplier says whether the offset is the reason.
        static float bx = -1.0f;
        if (bx < 0.0f) {
            const char *e = getenv("NX2NAVI_DEPTH_BIAS_X");
            bx = e && *e ? (float)atof(e) : 1.0f;
            if (bx != 1.0f) rt_log("vk: NX2NAVI_DEPTH_BIAS_X: constant depth bias multiplied by %.1f", bx);
        }
        vkCmdSetDepthBias(cb, ex->poly_offset.units * bx, ex->poly_offset.clamp, ex->poly_offset.factor);
        ex->recorded++;
    }
    if (ex->dirty & VK_EXEC_DIRTY_BLEND_CONST) {
        vkCmdSetBlendConstants(cb, ex->blend_color);
        ex->recorded++;
    }
    if (ex->dirty & VK_EXEC_DIRTY_STENCIL) {
        for (int f = 0; f < 2; f++) {
            VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
            vkCmdSetStencilCompareMask(cb, face, ex->st_vmask[f]);
            vkCmdSetStencilWriteMask(cb, face, ex->st_wmask[f]);
            vkCmdSetStencilReference(cb, face, ex->st_ref[f]);
            ex->recorded += 3;
        }
    }
    ex->dirty = 0;
}

static void bind_vertex_buffers(VkExec *ex) {
    CbState *held = &ex->dc->B;
    VkBuffer vb[17];
    VkDeviceSize vo[17], vsz[17], vstr[17];
    int vcls[17] = {0};
    void *vpool[17] = {0};
    VkRegularDeviceRead leases[16] = {0};
    int dyn = vk_pipeline_vertex_input_dynamic();
    // A stream whose range is the one its bound buffer was resolved from, with no pool or mirror change since
    // (vk_mem_gen, read before any resolve), resolves to that buffer again: most draws change one stream or none.
    uint64_t gen = vk_mem_gen();
    int same_gen = held->vb_valid && held->vgen == gen;
    // Most draws change no stream at all: with every range as it was bound and no pool or mirror change, the loop
    // below would take each buffer from B again and return at the compare after it.
    if (same_gen && !memcmp(held->vin, ex->vbuf, sizeof held->vin)) {
        int same = 1;
        for (int b = 0; !dyn && b < 16 && same; b++) same = held->vstr[b] == ex->pipe.vstream[b].stride;
        if (same) return;
    }
    for (int b = 0; b < 17; b++) {
        vb[b] = Z.zbuf, vo[b] = 0, vsz[b] = ZERO_BYTES, vstr[b] = b < 16 ? ex->pipe.vstream[b].stride : 0;
        if (b == VK_PIPE_ZERO_BINDING) continue;
        const NVNbufferRange *r = &ex->vbuf[b];
        if (same_gen && held->vin[b].address == r->address && held->vin[b].size == r->size) {
            vb[b] = held->vb[b], vo[b] = held->vo[b], vsz[b] = held->vsz[b];
            vcls[b] = held->vcls[b], vpool[b] = held->vpool[b];
            continue;
        }
        VkMemSpan sp;
        if (!r->address || !vk_mem_resolve(r->address, 1, &sp)) continue;
        VK_MEM_USE(sp);
        uint64_t n = r->size && r->size < sp.avail ? r->size : sp.avail;
        vb[b] = sp.buffer, vo[b] = sp.offset, vsz[b] = n, vcls[b] = sp.cls, vpool[b] = sp.pool;
        if (r->size && r->size <= sp.avail &&
            regular_device_prepare_binding(r->address, n, &sp, vk_exec_resource_position(), 0, &leases[b])) {
            vb[b] = leases[b].descriptor.buffer;
            vo[b] = leases[b].descriptor.offset;
            vsz[b] = leases[b].descriptor.range;
        }
    }
    memcpy(held->vcls, vcls, sizeof vcls), memcpy(held->vpool, vpool, sizeof vpool);
    memcpy(held->vin, ex->vbuf, sizeof held->vin);
    held->vgen = gen;
    int same_bind = held->vb_valid && !memcmp(held->vb, vb, sizeof vb) && !memcmp(held->vo, vo, sizeof vo) &&
        !memcmp(held->vsz, vsz, sizeof vsz) && (dyn || !memcmp(held->vstr, vstr, sizeof vstr));
    if (!same_bind) vkCmdBindVertexBuffers2(ex->cb, 0, 17, vb, vo, vsz, dyn ? NULL : vstr);
    for (unsigned b = 0; b < 16; ++b) regular_device_bound(&leases[b], REGULAR_DEVICE_VERTEX, b);
    if (same_bind) return;
    ex->recorded++;
    for (int b = 0; b < 17; b++)
        if (vcls[b]) vk_mem_count(vcls[b], VK_MUSE_VB, vsz[b]);
    if (rt_trace & RT_TRACE_PERF)
        for (int b = 0; b < 17; b++)
            if (vpool[b]) vk_mem_bound_note(vpool[b]);
    memcpy(held->vb, vb, sizeof vb), memcpy(held->vo, vo, sizeof vo), memcpy(held->vsz, vsz, sizeof vsz);
    memcpy(held->vstr, vstr, sizeof vstr);
    held->vb_valid = 1;
}

// NX2NAVI_FOLIAGE_SHADOW_CULL=<layer>[f] (0 to 3, default 1; 3 turns it off): the foliage's mesh draws into the sun's shadow cascades
// from this layer on drop one side of their cards ("f": the front faces, else the back faces). The game draws them
// double-sided, and stacks of alpha-tested cards seen from the sun reached about 1,000 million fragments in one draw of
// the 2.5 million texel far cascade, where half the cards still cover the same texels. Cull mode is dynamic state, so
// this needs no other pipeline.
static void foliage_shadow_cull(const VkExec *ex, VkPipeState *s) {
    static int from = -1, face;
    if (from < 0) {
        const char *e = cfg_get("NX2NAVI_FOLIAGE_SHADOW_CULL");
        from = e && *e ? atoi(e) : 1;
        face = e && strchr(e, 'f') ? NVN_FACE_FRONT : NVN_FACE_BACK;
    }
    if (!ex->color[0].image && ex->depth.image && (int)ex->depth.base_layer >= from && s->poly.cull == NVN_FACE_NONE)
        s->poly.cull = (unsigned)face;
}

// NX2NAVI_PIPE_SKIP: which draws are skipped, rather than waited for, while their shaders or pipeline build.
// strict (0): only draws whose pass targets were all rendered in the previous presented frame; a pass with a target
//   that was not counts as one-shot and waits.
// any (1): also draws in a pass with at least one target rendered in the previous frame (a per-frame depth
//   buffer or g-buffer with a colour target the frame before did not use: half-resolution effect buffers in fights).
//   Passes with none (volumes, LUTs, shadow layers seen for the first time) still wait, and so do passes whose only
//   recent target is the depth buffer while a colour target is rendered for the first time (item icon captures).
//   Full-screen draws into such passes wait from their budget of 50 ms a presented frame. The default: a skipped
//   full-screen draw is a lighting, fog or tone mapping pass that leaves its target as it was, which shows as a black
//   or unlit frame with the interface intact, and with the stage libraries in the driver's cache the wait is a
//   millisecond (vk_pipeline.c lw_start keeps them there). One that is skipped once its budget is spent leaves a frame
//   that is not shown (vk_backend.c frame_hold); where that cannot hold the picture any longer, the draw waits on
//   (FULLSCREEN_LAST_MS).
// fullscreen (2): as any, and full-screen draws into such passes are skipped instead of waiting from their
//   budget. A full-screen pass whose stage libraries are cold in the driver cache took 86 ms on average (up to 194 ms)
//   in a fight on an RX 9070: three frames in a row each spent the 50 ms budget, and some of the draws were skipped
//   after all. Skipping costs the pass for the frames until the pipeline is ready. It was the default until the
//   libraries were kept warm.
// Any other draw whose pipeline is missing waits for its fast link from a small budget per presented frame
// (link_budget) before it is skipped.
static int pipe_skip_mode(void) {
    static int mode = -1;
    if (mode < 0) {
        const char *e = cfg_value("NX2NAVI_PIPE_SKIP");
        mode = !strcmp(e, "strict") || !strcmp(e, "0") ? 0 : !strcmp(e, "fullscreen") || !strcmp(e, "2") ? 2 : 1;
        static const char *const what[3] = {"only draws into per-frame passes (NX2NAVI_PIPE_SKIP=strict)",
                                            "draws into passes with a target the previous frame rendered; full-screen "
                                            "draws wait (NX2NAVI_PIPE_SKIP=any)",
                                            "those and full-screen draws (NX2NAVI_PIPE_SKIP=fullscreen)"};
        rt_log("vk_exec: draws skipped while their pipeline builds: %s", what[mode]);
    }
    return mode;
}

// NX2NAVI_PIPE_LINK_MS (default 6; 0 = off): how long the draws of one presented frame may wait, in all, for the fast
// link of a pipeline that is missing, LINK_DRAW_MS at most each. A draw into a per-frame pass used to be skipped at
// once and for as long as its pipeline built, also when its stage libraries were in the driver's cache and the link
// took under a millisecond: geometry seen for the first time (ground, a wall, a character) was missing for a frame or
// more and then appeared. With the libraries warm the wait ends within the budget and nothing is skipped; with them
// cold it runs out after a few draws and the rest are skipped as before, so a burst of cold pipelines costs a frame
// this much and no more. Measured on an RX 7900 XT, first walk through a village with no pipeline recorded: 2,349
// draws skipped without the budget, with the libraries warm in both runs.
// NX2NAVI_PIPE_LINK_DRAW_MS (default 3): the wait for one pipeline, counted from its first miss and shared by all its
// draws (prepare_draw_ex), so a pipeline whose libraries the driver has to compile costs its first frame this much and
// the frames after it nothing; it was 3 ms for each draw, in every frame. A frame that has left a draw out already
// waits for no fast link either (pending_draws): it is held back or shown without that draw whatever its other
// pipelines do.
// The 3 ms are just under what a pipeline takes with its two shader libraries in the driver's cache: on a new
// install's first visits (RTX 5090, the libraries prepared, 67 pipelines the install's list did not hold) 44 were
// usable under 4 ms after their miss, 17 after 4 to 8 ms and 6 later, and of 87 draws that waited 66 were skipped at
// the end of the wait, their frame then held back. 8 ms a pipeline and 16 ms a frame were tried for that. A scripted
// walk through a village with no pipeline recorded (610 missed) had the picture stand still 15 times against 50 and
// 15 frames over 25 ms against 17, but in play it felt worse to the player than the 3 ms it replaced, in two sessions
// on the same install: a frame that takes 10 to 14 ms longer showed more than one that is left out. The waits stay
// short; the settings take longer ones.
// NX2NAVI_PIPE_FRAME_WAIT_MS (default 50; 0 to 500): the wait pool of one presented frame. Its full-screen draws and
// its one-shot draws (NX2NAVI_ONESHOT_BUDGET) wait for their shaders and pipelines from it, each for what the ones
// before left, and are skipped once it is spent, so the pipelines of one frame hold the replay thread this long in
// all and no longer (beside the fast links' own small budget, link_budget, and FULLSCREEN_LAST_MS).
static uint64_t *frame_wait(void) {
    static uint64_t frame = ~0ull, left, per_frame = ~0ull;
    if (per_frame == ~0ull) {
        long long ms = cfg_int("NX2NAVI_PIPE_FRAME_WAIT_MS");
        per_frame = (uint64_t)(ms < 0 ? 0 : ms > 500 ? 500 : ms) * 1000000ull;
        rt_log("vk_exec: the full-screen and one-shot draws of a frame wait up to %llu ms in all for their shaders and "
               "pipelines (NX2NAVI_PIPE_FRAME_WAIT_MS), then are skipped while a worker builds them",
               (unsigned long long)(per_frame / 1000000));
    }
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (f != frame) frame = f, left = per_frame;
    return &left;
}

// The milliseconds of pool not used up since t0, when the caller began to draw on it; UINT32_MAX without a pool.
static uint32_t pool_ms(const uint64_t *pool, uint64_t t0) {
    if (!pool) return UINT32_MAX;
    uint64_t spent = kern_now_ns() - t0;
    return spent < *pool ? (uint32_t)((*pool - spent) / 1000000) : 0;
}

static void pool_charge(uint64_t *pool, uint64_t t0) {
    if (!pool) return;
    uint64_t spent = kern_now_ns() - t0;
    *pool = spent < *pool ? *pool - spent : 0;
}

// What a one-shot draw with the state s may wait for its pipeline from pool.
static uint32_t oneshot_ms(const uint64_t *pool, int mesh, const VkPipeState *s) {
    uint32_t ms = (uint32_t)(*pool / 1000000);
    if (!mesh || !ms) return ms;
    if (vk_pipeline_building_ms(s) > MESH_WAIT_MS) return 0;   // a compile (MESH_WAIT_MS)
    return ms > MESH_WAIT_MS ? MESH_WAIT_MS : ms;
}

// ---- wait accounting: what the replay thread spent on draws that found their pipeline or a shader missing
// Counted from the miss to the draw's bind or skip, the look-ahead scan included, by the kind of wait the draw was
// allowed; left: the draws skipped at the end of it. draw_stats_tick logs the sums with the skipped draws, so a
// session's log says how much time the pipelines cost on this thread and which rule spent it.
enum { WK_LINK, WK_FULL, WK_LAST, WK_ONESHOT, WK_ONESHOT_MESH, WK_SHADER, WK_N };
static const char *const wk_names[WK_N] = {"a fast link", "full-screen", "full-screen with no picture to hold",
                                           "one-shot", "one-shot mesh", "one-shot, for a shader"};
static struct { uint64_t n[WK_N], ns[WK_N], max_ns[WK_N], left[WK_N], frame_ns, frame_max_ns, frame; } WS;

static void wait_note(int kind, uint64_t t0, int left) {
    uint64_t ns = kern_now_ns() - t0, f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    WS.n[kind]++, WS.ns[kind] += ns, WS.left[kind] += left != 0;
    if (ns > WS.max_ns[kind]) WS.max_ns[kind] = ns;
    if (f != WS.frame) WS.frame = f, WS.frame_ns = 0;
    WS.frame_ns += ns;
    if (WS.frame_ns > WS.frame_max_ns) WS.frame_max_ns = WS.frame_ns;
}

static uint32_t link_draw_ms(void) {
    static int ms = -1;
    if (ms < 0) {
        long long v = cfg_int("NX2NAVI_PIPE_LINK_DRAW_MS");
        ms = v < 1 ? 1 : v > 50 ? 50 : (int)v;
    }
    return (uint32_t)ms;
}
#define LINK_DRAW_MS link_draw_ms()
// How long the full-screen draws of a frame wait on for their pipelines, in all, once the frame's wait pool is spent
// and the previous picture cannot be held any longer (prepare_draw_ex, last_wait). Every such pipeline has a fast link
// (vk_pipeline.c gpl_feedback), so the wait is for stage libraries: a few milliseconds from the driver's cache, and
// in the one case a player's session shows the draw had its pipeline 18 ms into this wait. It was 500 ms for each
// draw while a pipeline with a feedback loop waited for its whole optimised build; with the pool before it, a frame
// now waits under 100 ms for pipelines in all.
#define FULLSCREEN_LAST_MS 40u
static uint64_t *last_wait(void) {
    static uint64_t frame = ~0ull, left;
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (f != frame) frame = f, left = FULLSCREEN_LAST_MS * 1000000ull;
    return &left;
}
static uint64_t *link_budget(void) {
    static uint64_t frame = ~0ull, left, per_frame = ~0ull;
    if (per_frame == ~0ull) {
        long long ms = cfg_int("NX2NAVI_PIPE_LINK_MS");
        per_frame = (uint64_t)(ms < 0 ? 0 : ms > 100 ? 100 : ms) * 1000000ull;
        rt_log("vk_exec: draws wait up to %llu ms a frame in all for the fast link of a missing pipeline "
               "(NX2NAVI_PIPE_LINK_MS), %u ms at most each (NX2NAVI_PIPE_LINK_DRAW_MS)",
               (unsigned long long)(per_frame / 1000000), LINK_DRAW_MS);
    }
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (f != frame) frame = f, left = per_frame;
    return &left;
}

// The previous draw's shaders, kept while its program, bound pipeline state, the vertex and fragment stages' first 32
// texture and image handles and every slot's resolution (vk_texture_slots_gen, read unlocked: a registration racing
// with it is ordered after this draw, as answers_for's own check would order it) stay the same: answers_for reads
// nothing else, so shader_for would return the same shaders. About 65% of field draws repeat them
// (NX2NAVI_BIND_STATS). NX2NAVI_SHADER_MEMO=0 turns it off; =check looks the shaders up on every hit too, and every slot's
// texture type in answers_for, and stops on a difference.
// tex_serial (bumped by every texture and image bind) equal to the key's means the handles were not rebound since
// they were compared, so the 1 KiB compare is skipped; a rebind to the same handles still matches by the compare.
// The memo and its key (MemoKey) are DrawCtx.SM.
static int sm_on = -1;

static void memo_key(const VkExec *ex, uint32_t gen, MemoKey *k) {
    k->prog = ex->prog, k->serial = ex->prog->serial, k->gen = gen, k->tex_serial = ex->tex_serial;
    memcpy(k->tex[0], ex->tex[NVN_STAGE_VS], sizeof k->tex[0]), memcpy(k->tex[1], ex->tex[NVN_STAGE_FS], sizeof k->tex[1]);
    memcpy(k->img[0], ex->img[NVN_STAGE_VS], sizeof k->img[0]), memcpy(k->img[1], ex->img[NVN_STAGE_FS], sizeof k->img[1]);
    memcpy(&k->pipe, &ex->pipe, sizeof k->pipe);
}

static int memo_match(const VkExec *ex, uint32_t gen, MemoKey *k) {
    if (k->prog != ex->prog || k->serial != ex->prog->serial || k->gen != gen || memcmp(&k->pipe, &ex->pipe, sizeof k->pipe))
        return 0;
    if (k->tex_serial == ex->tex_serial) return 1;
    if (memcmp(k->tex[0], ex->tex[NVN_STAGE_VS], sizeof k->tex[0]) || memcmp(k->tex[1], ex->tex[NVN_STAGE_FS], sizeof k->tex[1]) ||
        memcmp(k->img[0], ex->img[NVN_STAGE_VS], sizeof k->img[0]) || memcmp(k->img[1], ex->img[NVN_STAGE_FS], sizeof k->img[1]))
        return 0;
    k->tex_serial = ex->tex_serial;
    return 1;
}

static int shader_memo_on(void) {
    if (sm_on < 0) {
        const char *e = cfg_value("NX2NAVI_SHADER_MEMO");
        sm_on = !strcmp(e, "check") ? 2 : strcmp(e, "0") != 0;
    }
    return sm_on;
}

static int pm_on = -1;   // the memo is DrawCtx.PM

static int pipe_memo_on(void) {
    if (pm_on < 0) pm_on = cfg_bool("NX2NAVI_PIPE_MEMO");
    return pm_on;
}

// Pass, shaders, pipeline, fixed state and resources for a draw. 0: the draw is skipped.
// ---- draw accounting: why draws were not drawn
// Every draw prepare_draw_ex turns away is counted by reason, vertex and mesh draws apart. The first draw of each kind
// skipped for each reason is logged with its program, and every DRAW_STATS_FRAMES presented frames one line sums up
// the draws issued and skipped since the last line (only when something was skipped). A black screen with draws
// skipped for "shader failed" or "pipeline failed" points at the translator or the pipeline; draws issued and still
// nothing on screen point at the shaders' results (NX2NAVI_DUMP).
enum { SK_DISABLED, SK_SCISSOR, SK_NO_PROGRAM, SK_NO_VERTEX_STAGE, SK_SHADER_PENDING, SK_SHADER_FAILED, SK_DLAA,
       SK_PIPE_PENDING, SK_PIPE_FAILED, SK_POOL_OFF, SK_COUNT };
static const char *const sk_names[SK_COUNT] = {
    "rendering disabled (render condition)", "empty scissor", "no program bound",
    "no vertex (or mesh) stage in the program", "shader still translating",
    "shader failed to translate (see gfx_shader: translation failed)", "replaced by the upscaler",
    "pipeline still building", "pipeline could not be created", "uses the texture pools (NX2NAVI_POOL=0)"};
#define DRAW_STATS_FRAMES 600
static struct { uint64_t issued[2], skipped[2][SK_COUNT], frame; uint32_t first[2]; } DRS;

static void draw_stats_tick(void) {
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (!DRS.frame) DRS.frame = f;
    if (f - DRS.frame < DRAW_STATS_FRAMES) return;
    uint64_t waits = 0, wait_ns = 0;
    for (int k = 0; k < WK_N; k++) waits += WS.n[k], wait_ns += WS.ns[k];
    static uint64_t steady_logged;
    if (waits || vk_exec_steady_passes != steady_logged) {
        char line[900];
        int o = snprintf(line, sizeof line, "vk_exec: over %llu frames %llu draws found a shader or pipeline missing and "
                         "held the replay thread %.1f ms in all, %.1f ms in the worst frame; by the wait they were allowed:",
                         (unsigned long long)(f - DRS.frame), (unsigned long long)waits, wait_ns / 1e6, WS.frame_max_ns / 1e6);
        for (int k = 0; k < WK_N && o < (int)sizeof line - 160; k++)
            if (WS.n[k])
                o += snprintf(line + o, sizeof line - o, " %s %llu (%.1f ms, longest %.1f ms, %llu skipped at its end);",
                              wk_names[k], (unsigned long long)WS.n[k], WS.ns[k] / 1e6, WS.max_ns[k] / 1e6,
                              (unsigned long long)WS.left[k]);
        snprintf(line + o, sizeof line - o, " %llu lookups found only steady targets and skipped a draw that would have "
                 "waited as one-shot", (unsigned long long)(vk_exec_steady_passes - steady_logged));
        rt_log("%s", line);
        steady_logged = vk_exec_steady_passes;
        memset(&WS, 0, sizeof WS);
    }
    for (int m = 0; m < 2; m++) {
        uint64_t any = 0;
        for (int k = 0; k < SK_COUNT; k++) any += DRS.skipped[m][k];
        if (!any) continue;
        char line[512];
        int o = snprintf(line, sizeof line, "vk: %s draws over %llu frames: %llu issued, skipped:", m ? "mesh" : "vertex",
                         (unsigned long long)(f - DRS.frame), (unsigned long long)DRS.issued[m]);
        for (int k = 0; k < SK_COUNT && o < (int)sizeof line - 60; k++)
            if (DRS.skipped[m][k]) o += snprintf(line + o, sizeof line - o, " %s %llu;", sk_names[k], (unsigned long long)DRS.skipped[m][k]);
        rt_log("%s", line);
    }
    memset(&DRS, 0, sizeof DRS.issued + sizeof DRS.skipped);
    DRS.frame = f;
}

// The draws skipped since the last present because their shader or pipeline was still building: the picture of that
// frame lacks them (a light, a wall, a whole lighting pass). vk_backend.c frame_hold reads it at the present and keeps
// the previous picture on screen instead. Written and read on the replay thread.
static uint32_t pending_draws;
uint32_t vk_exec_pending_draws_take(void) {
    uint32_t n = pending_draws;
    pending_draws = 0;
    return n;
}

static int draw_skipped(const VkExec *ex, int mesh, int why) {
    DRS.skipped[mesh][why]++;
    if (why == SK_SHADER_PENDING || why == SK_PIPE_PENDING) pending_draws++;
    if (why == SK_PIPE_PENDING) perf_count(PERF_CNT_PIPE_SKIP);   // skipped draws only: a lookup that then waited is none
    if (!(DRS.first[mesh] >> why & 1)) {
        DRS.first[mesh] |= 1u << why;
        rt_log("vk: first %s draw skipped because: %s (program %llu)", mesh ? "mesh" : "vertex", sk_names[why],
               ex->prog ? (unsigned long long)ex->prog->serial : 0ull);
    }
    draw_stats_tick();
    return 0;
}

// NX2NAVI_SKIP_PROG=<serial>[,<serial>...]: diagnostics. Drops every draw whose program serial is listed, so something
// on screen can be attributed to one program by elimination: pass the programs of the pass it appears in, then half of
// them, and so on. Environment only, and nothing is skipped without it. Read once: a getenv on every draw scanned the
// whole environment block and was a sixth of the replay thread's samples in a play profile.
static int skip_prog_list[32], n_skip_prog = -1;
static int skip_prog_wanted(uint64_t serial) {
    if (n_skip_prog < 0) {
        const char *e = getenv("NX2NAVI_SKIP_PROG");
        n_skip_prog = 0;
        while (e && *e && n_skip_prog < 32) {
            char *end;
            long v = strtol(e, &end, 10);
            if (end == e) break;
            skip_prog_list[n_skip_prog++] = (int)v;
            e = *end == ',' ? end + 1 : end;
        }
        if (n_skip_prog) rt_log("vk: NX2NAVI_SKIP_PROG: dropping draws of %d program(s)", n_skip_prog);
    }
    for (int i = 0; i < n_skip_prog; i++)
        if ((uint64_t)skip_prog_list[i] == serial) return 1;
    return 0;
}

// NX2NAVI_PROG_LEAD=1 (diagnostics): how long before its first draw the game made each program
// (nvnProgramSetShaders, nvn_api_obj.c nvn_prog_made_ns): the head start a build begun at that moment would have over
// one begun at the draw, which is where shaders are looked up and pipelines built today. A line for vertex, mesh and
// compute programs (their first dispatch) each, after every 200 programs first used.
#define PROG_LEAD_N 16384
static struct { int on; uint64_t seen[PROG_LEAD_N]; uint64_t n[3][6], logged; } PLD = {-1};

static int prog_lead_on(void) {
    if (PLD.on < 0) PLD.on = cfg_get("NX2NAVI_PROG_LEAD") != NULL && strcmp(cfg_get("NX2NAVI_PROG_LEAD"), "0") != 0;
    return PLD.on;
}

// mesh: 0 a vertex program's draw, 1 a mesh program's, 2 a compute program's dispatch.
static void prog_lead(const prog_t *p, int mesh) {
    uint32_t i = (uint32_t)p->serial & (PROG_LEAD_N - 1);
    if (PLD.seen[i] == p->serial) return;
    PLD.seen[i] = p->serial;
    uint64_t made = nvn_prog_made_ns(p->serial);
    if (!made) return;
    double ms = (double)(plat_now_ns() - made) / 1e6;
    PLD.n[mesh][ms < 17 ? 0 : ms < 100 ? 1 : ms < 1000 ? 2 : ms < 5000 ? 3 : ms < 30000 ? 4 : 5]++;
    uint64_t tot = 0;
    for (int m = 0; m < 3; m++)
        for (int k = 0; k < 6; k++) tot += PLD.n[m][k];
    if (tot - PLD.logged < 200) return;
    PLD.logged = tot;
    static const char *const kind[3] = {"vertex", "mesh", "compute"};
    for (int m = 0; m < 3; m++)
        rt_log("vk: %s programs were made before their first use by: under 17 ms %llu, 17-100 ms %llu, 0.1-1 s %llu, 1-5 s "
               "%llu, 5-30 s %llu, longer %llu (NX2NAVI_PROG_LEAD)", kind[m], (unsigned long long)PLD.n[m][0],
               (unsigned long long)PLD.n[m][1], (unsigned long long)PLD.n[m][2], (unsigned long long)PLD.n[m][3],
               (unsigned long long)PLD.n[m][4], (unsigned long long)PLD.n[m][5]);
}

// mesh: a mesh draw (op_draw_mesh): the program's mesh and task stages stand in for the vertex stage, and nothing
// vertex-related (vertex buffers, motion vector bookkeeping of vertex shaders) is bound or noted. 2: a mesh draw of
// the mesh fallback (mfb_draw): the vertex stage is DrawCtx.mfb_cur_vs, in an ordinary pipeline without vertex input.

// A flat 2D source sampled as 3D needs a derived image copied AFTER earlier scene producers. Only this
// specialty path visits candidate slots; normal shaders return before acquiring a texture lock. Probe first so
// an already current CPU source does not break rendering. Pool descriptors can reach every registered slot.
static int flat3d_stage(VkExec *ex, const GfxShader *shader, int stage, int prepare, int *needed) {
    if (!shader) return 1;
    const GfxShaderRes *resources;
    int nr = gfx_shader_resources(shader, GFX_RES_TEX, &resources), locked = 0, pooled = 0;
    for (int i = 0; i < nr; i++) {
        const GfxShaderRes *r = &resources[i];
        if ((r->type & 0xff) != 4 || (r->type & 0x200) || r->pool == 2) continue;
        if (r->pool) ex->dc->flat3d_pool_ready = 1;
        if (r->pool) {
            int bit = r->exact ? 2 : 1;
            if ((pooled & 2) || (pooled & bit)) continue;
            pooled |= bit;
        }
        if (!locked) ROUTE_CALL(ROUTE_LOCK, vk_texture_lock()), locked = 1;
        int count = r->pool ? vk_texture_slot_count_locked() : r->count ? r->count : 1;
        if (r->pool && count > VK_POOL_TEX) count = VK_POOL_TEX;
        for (int k = 0; k < count; k++) {
            int slot = r->slot + k;
            uint64_t handle = r->pool ? (uint64_t)k : slot >= 0 && slot < 128 ? ex->tex[stage][slot] : 0;
            if (!r->pool && !handle) continue;
            int id = r->pool ? k : NVN_HANDLE_TEX(handle);
            VkTexImage metadata; view_t view; int has_view;
            int known = vk_texture_metadata_locked(id, &metadata, &view, &has_view);
            if (!known || (known > 0 && metadata.type != VK_IMAGE_TYPE_2D)) continue;
            const VkTexImage *source = vk_texture_by_id_locked(id, &view, &has_view);
            if (source && source->skip && r->exact) source = vk_texture_exact_by_id_locked(id, &view, &has_view);
            if (vk_texture_deferred()) goto deferred;
            if (!source || source->type != VK_IMAGE_TYPE_2D) continue;
            uint32_t layer = has_view && view.set_layers ? view.min_layer : 0;
            // Strict preflight sees writes between internal dispatches sharing a logical game operation. Final
            // binding instead consumes this operation's prepared snapshot, even when opening the pass marks targets.
            const VkTexImage *copy = vk_texture_flat3d_locked(source, layer, prepare ? ex->cb : VK_NULL_HANDLE, prepare ? 1 : 2);
            if (!copy && vk_texture_deferred()) {
                if (!prepare) { vk_texture_deferred_take(); *needed = 1; }
                else goto deferred;
            }
        }
    }
    if (locked) vk_texture_unlock();
    return 1;
deferred:
    if (locked) vk_texture_unlock();
    return 0;
}

static int flat3d_preflight(VkExec *ex, const GfxShader *const *shaders, const int *stages, int count) {
    ex->dc->flat3d_pool_ready = 0;
    int needed = 0;
    for (int i = 0; i < count; i++) if (!flat3d_stage(ex, shaders[i], stages[i], 0, &needed)) return 0;
    if (!needed) return 1;
    // Never wait while holding the texture lock. Specialty preparation is serialized behind earlier chunks;
    // immutable operation-scoped GPU copies do not mistake later workers' recorded revisions for GPU order.
    vk_exec_turn();
    vk_exec_barrier(ex);
    // The helpers can emit partial copy work before a later source defers. Keep that work submit-visible and
    // prevent the following barrier from collapsing with the one preceding these copies.
    ex->recorded++;
    for (int i = 0; i < count; i++) if (!flat3d_stage(ex, shaders[i], stages[i], 1, &needed)) return 0;
    return !vk_texture_deferred();
}

static int ordered_local_bindings_disjoint(const VkExec *ex, const VkPipeInfo *info, const VkPipeState *state,
                                           const EffectDeclaration *effect) {
    const DrawCtx *draw = ex->dc;
    if (effect->opcode != OP_DRAW || info->pool || !draw->ordered_bound_desc) return 0;
    GfxShaderIo inputs[32];
    if (gfx_shader_inputs(state->vs, inputs)) return 0;
    // The slice uses only independently allocated actual render images and snapshot-backed buffers.
    // Placed surfaces or a substituted attachment need a physical peer proof.
    for (unsigned i = 0; i <= 8; ++i) {
        const VkExecTarget *target = i == 8 ? &ex->depth : &ex->color[i];
        if (!target->image) continue;
        if (!(ex->target_binding_mask & (1u << i)) || !target->tex || !target->img ||
            target->img->bound || target->image != target->img->image ||
            !nvn_gpu_only((uintptr_t)target->tex->mem)) return 0;
    }
    for (uint32_t i = 0, j = 0; i < info->n_bindings; ++i) {
        const VkPipeBinding *binding = &info->bindings[i];
        const uint32_t count = binding->count ? binding->count : 1;
        const int stage = nvn_stage_of(binding->stage);
        for (uint32_t k = 0; k < count; ++k, ++j) {
            const VkDescSlot *slot = &draw->ordered_bound_desc[j];
            if (binding->kind == VK_PIPE_SUPPORT) {
                if (slot->buffer.buffer != draw->B.sup_buf || !draw->B.sup_buf) return 0;
                continue;
            }
            if (binding->kind == GFX_RES_UBO && binding->res->slot + k == 0 &&
                (stage == NVN_STAGE_VS || stage == NVN_STAGE_FS)) {
                if (slot->buffer.buffer != draw->B.c0_buf[stage == NVN_STAGE_FS] || !slot->buffer.buffer) return 0;
                continue;
            }
            int retained = 0;
            if (binding->kind == GFX_RES_UBO && draw->regular_scope == ex &&
                !rc_registry_position_compare(draw->regular_position, draw->ordered_targets.at)) {
                const uint32_t member = (uint32_t)stage * 32 + (uint32_t)binding->res->slot + k;
                for (uint32_t n = 0; n < draw->regular_count && !retained; ++n) {
                    const VkRegularBufferRead *read = &draw->regular_reads[n];
                    retained = read->role == REGULAR_BUFFER_UBO && read->slot == member &&
                        read->provider == REGULAR_BUFFER_SUBMIT_SNAPSHOT &&
                        read->descriptor.buffer == slot->buffer.buffer && read->descriptor.offset == slot->buffer.offset &&
                        read->descriptor.range == slot->buffer.range;
                }
            } else if (cpu_sample_binding(binding)) {
                for (uint32_t n = 0; n < draw->cpu_sample_count && !retained; ++n) {
                    const CpuDrawSample *read = &draw->cpu_samples[n];
                    retained = read->bound && read->descriptor == j && read->read.view == slot->image.imageView &&
                        !rc_registry_position_compare(read->read.position, draw->ordered_targets.at);
                }
            }
            if (!retained) return 0;
        }
    }
    return 1;
}

static int prepare_draw_ex(VkExec *ex, int prim, int32_t count, int restart, int mesh, int direct_mesh) {
    ex->dc->ordered_feedback.members_seen = 0;
    ex->dc->ordered_feedback.effect = NULL;
    ex->dc->ordered_feedback.reused = 0;
    ex->dc->ordered_targets.effect = NULL;
    ex->dc->ordered_bound_info = NULL;
    ex->dc->ordered_bound_desc = NULL;
    CADENCE_SCOPE(cadence_draw, CAD_DRAW_PREP_NS);
    RWT_STAGE(work_target, RWT_STAGE_TARGET);
    ROUTE_STAGE(route_target, ROUTE_TARGET);
    DrawCtx *const cx = ex->dc;
    VkExecPoolRequirement *requirement = vk_exec_pool_requirement_begin();
    if (requirement && (nvn_texture_pool_publication_identity(ex->tex_pool).incarnation ||
                        (mesh && (!direct_mesh || !pool_mesh_leader)) ||
                        !resource_prep_mode() || !pool_early_on())) requirement = NULL;
    int fb = mesh == 2;   // from here on mesh says what the draw is, and !fb that its pipeline is a mesh pipeline
    mesh = mesh != 0;
    if (ex->render_disabled) return vk_cond_draws_skip += ex->has_render_cond, draw_skipped(ex, mesh, SK_DISABLED);
    cb_res(ex);
    dummies_init();
    if (ex->pass_noatt) {   // no attachment: the pass covers this draw's viewport or scissor, reopened when it needs more
        uint32_t w, h;
        vk_exec_noatt_dims(ex, &w, &h);
        if (ex->in_pass && (w > ex->pass_w || h > ex->pass_h)) vk_exec_pass_end(ex);
        if (!ex->in_pass) ex->rt_resolved = 0;
    }
    if (!ex->in_pass) ex->dirty |= VK_EXEC_DIRTY_VIEWPORT | VK_EXEC_DIRTY_SCISSOR;
    vk_exec_pass_begin(ex);
    VkRect2D sc = vk_exec_scissor(ex);
    if (!sc.extent.width || !sc.extent.height) return draw_skipped(ex, mesh, SK_SCISSOR);
    if (!ex->prog) return draw_skipped(ex, mesh, SK_NO_PROGRAM);
    RWT_STAGE_END(work_target);
    ROUTE_END(route_target);
    RWT_STAGE(work_shader, RWT_STAGE_SHADER);
    ROUTE_STAGE(route_shader, ROUTE_SHADER);
    if (prog_lead_on()) prog_lead(ex->prog, mesh);
    if (n_skip_prog && skip_prog_wanted(ex->prog->serial)) return draw_skipped(ex, mesh, SK_DISABLED);   // -1 until read
    int has_vs, has_fs, vs_wait = 0, fs_wait = 0, memo = mesh || resource_prep_mode() ? 0 : shader_memo_on();
    int has_ts = 0, ts_wait = 0, vst = mesh ? NVN_STAGE_MESH : NVN_STAGE_VS;
    const GfxShader *vs, *fs, *ts = NULL;
    uint32_t gen = memo ? vk_texture_slots_gen() : 0;   // before shader_for, whose lookups may bump it
    if (memo && cx->SM.valid && memo_match(ex, gen, &cx->SM.k)) {
        vs = cx->SM.vs, fs = cx->SM.fs, has_vs = 1, has_fs = cx->SM.has_fs;
        if (memo == 2) {
            int hv, hf, wv, wf;
            const GfxShader *v2 = shader_for(ex, NVN_STAGE_VS, &hv, &wv, 0), *f2 = shader_for(ex, NVN_STAGE_FS, &hf, &wf, 0);
            if (!vk_texture_deferred() && (v2 != vs || f2 != fs || hf != has_fs || wv || wf))
                rt_fatal("vk_exec: shader memo of program %llu differs from the lookup", (unsigned long long)ex->prog->serial);
        }
    } else {
        cx->SM.valid = 0;
        if (fb) vs = cx->mfb_cur_vs, has_vs = 1;
        else vs = shader_for(ex, vst, &has_vs, &vs_wait, 0);
        if (mesh && !fb) ts = shader_for(ex, NVN_STAGE_TASK, &has_ts, &ts_wait, 0);
        fs = shader_for(ex, NVN_STAGE_FS, &has_fs, &fs_wait, 0);
        if (memo && vs && !vs_wait && !fs_wait && (!has_fs || fs) && !vk_texture_deferred())
            memo_key(ex, gen, &cx->SM.k), cx->SM.vs = vs, cx->SM.fs = fs, cx->SM.has_fs = has_fs, cx->SM.valid = 1;
    }
    if (vk_texture_deferred()) { cx->SM.valid = 0; return 0; }
    if (!has_vs) return draw_skipped(ex, mesh, SK_NO_VERTEX_STAGE);
    // A draw into a target the previous frame did not render (or into none) waits for a pending shader or pipeline:
    // one-shot draws (volumes and LUTs generated once, later only sampled) would leave their target empty for the
    // session. A draw into per-frame targets is skipped until they are ready and comes back next frame.
    int oneshot = -1, skip = pipe_skip_mode();   // -1: not looked up
    const int shader_wait = vs_wait || fs_wait || ts_wait;
    if (shader_wait) {
        vk_exec_ahead(ex);   // the later draws' shaders and stage libraries are queued while this one waits or is skipped
        if (!(oneshot = !vk_exec_targets_recent(ex, skip >= 1)))   // skipped until ready
            return perf_count(PERF_CNT_SHADER_SKIP), draw_skipped(ex, mesh, SK_SHADER_PENDING);
        perf_count(PERF_CNT_ONESHOT_WAIT);
        // from the frame's wait pool (NX2NAVI_ONESHOT_BUDGET=0: until each is translated); a shader the pool does not
        // reach stays at the front of the translators' queue, and the draw is skipped like a per-frame one
        uint64_t *pool = oneshot_budget_on() ? frame_wait() : NULL, x0 = kern_now_ns();
        uint32_t ms;
        if (vs_wait && (ms = pool_ms(pool, x0))) vs = shader_for(ex, vst, &has_vs, &vs_wait, ms);
        if (ts_wait && (ms = pool_ms(pool, x0))) ts = shader_for(ex, NVN_STAGE_TASK, &has_ts, &ts_wait, ms);
        if (fs_wait && (ms = pool_ms(pool, x0))) fs = shader_for(ex, NVN_STAGE_FS, &has_fs, &fs_wait, ms);
        pool_charge(pool, x0);
        wait_note(WK_SHADER, x0, vs_wait || ts_wait || fs_wait);
        if (vk_texture_deferred()) { cx->SM.valid = 0; return 0; }
        if (vs_wait || ts_wait || fs_wait)
            return perf_count(PERF_CNT_SHADER_SKIP), draw_skipped(ex, mesh, SK_SHADER_PENDING);
    }
    if (!vs || (has_fs && !fs) || (has_ts && !ts)) return draw_skipped(ex, mesh, SK_SHADER_FAILED);
    if (shader_skipped(vs) || shader_skipped(fs)) return draw_skipped(ex, mesh, SK_POOL_OFF);   // NX2NAVI_SKIP_SHADERS
    if (vk_dlaa_skip_draw(ex, fs)) return draw_skipped(ex, mesh, SK_DLAA);   // the game's FXAA off, or its scaling replaced by DLSS (vk_dlaa.c)
    const GfxShader *flat_shaders[] = {vs, fs, ts};
    const int flat_stages[] = {vst, NVN_STAGE_FS, NVN_STAGE_TASK};
    if (!flat3d_preflight(ex, flat_shaders, flat_stages, 3)) return 0;
    if (!ex->in_pass) vk_exec_pass_begin(ex);
    if (vk_texture_deferred()) return 0;
    RWT_STAGE_END(work_shader);
    ROUTE_END(route_shader);
    RWT_STAGE(work_pipeline, RWT_STAGE_PIPELINE);
    ROUTE_STAGE(route_pipeline, ROUTE_PIPELINE);
    uint32_t fbl = RWT_CALL(RWT_STAGE_TARGET, ROUTE_CALL(ROUTE_TARGET, feedback_prepare(ex, fs)));
    if (vk_texture_deferred()) return 0;
    VkPipeState s = ex->pipe;
    s.vs = vs, s.fs = fs, s.ts = ts;
    if (ex->hud_alpha_attachment && !vk_hud_alpha_pipeline(&s)) vk_dlaa_hud_incomplete();
    if (mesh) foliage_shadow_cull(ex, &s);
    if (fb) memset(s.vattr, 0, sizeof s.vattr), memset(s.vstream, 0, sizeof s.vstream);   // whatever the last vertex draw left
    s.feedback = (uint8_t)((fbl & 0xff ? 1 : 0) | (fbl & 0x100 ? 2 : 0));
    s.prim = (uint8_t)prim;
    s.depth_minus_w = (uint8_t)(nvn_depth_minus_w() != 0);
    s.y_flip = 1;
    s.prim_restart = (uint8_t)(restart != 0);
    const VkPipeInfo *info = NULL;
    int pending;
    // A draw of at most 6 vertices over half the render area or more (a full-screen triangle or quad, a tile) waits for
    // its pipeline: skipping it can leave a black tile. Those waits and the one-shot draws' come from the frame's wait
    // pool (frame_wait; NX2NAVI_PIPE_SKIP=fullscreen skips the full-screen draws instead, and with
    // NX2NAVI_ONESHOT_BUDGET=0 a one-shot draw waits up to ONESHOT_WAIT_MS outside the pool). Everything else waits
    // for its fast link from the small budget of link_budget and is skipped while its pipeline is built.
    uint32_t wait_ms = 0;
    uint64_t t0 = 0;
    uint64_t *budget = NULL;   // the per-frame budget a timed wait is charged to
    int linking = 0;           // the wait is the short one for a fast link (link_budget)
    int fullscreen = 0;        // the wait is a full-screen draw's
    // The previous draw's pipeline while its state repeats (PM, NX2NAVI_PIPE_MEMO=0 turns it off): the cache key is made
    // from the state alone, and a pipeline once found only changes from its fast link to its optimised build, read
    // from the info the cache entry keeps.
    VkPipeline p;
    VkPipelineUse *fast_use __attribute__((cleanup(vk_pipeline_use_release))) = NULL;
    const char *why = NULL;
    uint64_t w0 = 0, m0 = 0;   // m0: when the lookup missed (wait_note)
    int kind = WK_LINK;
    if (pipe_memo_on() && cx->PM.valid && !memcmp(&cx->PM.s, &s, sizeof s) &&
        (p = vk_pipeline_graphics_memo_acquire(cx->PM.info, &fast_use))) {
        info = cx->PM.info, pending = 0;
        RWT_COUNT(RWT_COUNT_PIPE_WARM, 1);
    } else {
        // Nearly every draw finds its pipeline, so the first lookup waits for nothing and the clock is read only for a
        // draw that missed. A miss first has the rest of the submission read ahead (vk_exec_ahead: the stage libraries
        // of the later draws' pipelines build on the workers from here on), inside this draw's wait budget.
        p = vk_pipeline_graphics_acquire(&s, &info, &pending, 0, &fast_use);
        if (pending) {
            m0 = kern_now_ns();
            // Warm lookups do not touch frame budgets. The timed window begins when a pipeline needs a wait.
            if (oneshot > 0 && oneshot_budget_on()) {
                budget = frame_wait();
                wait_ms = oneshot_ms(budget, mesh && !fb, &s);
                if (wait_ms) t0 = m0;
            } else if (oneshot > 0) {
                wait_ms = ONESHOT_WAIT_MS;
            } else if (skip < 2 && count <= 6 &&
                (uint64_t)sc.extent.width * sc.extent.height * 2 >= (uint64_t)ex->pass_w * ex->pass_h) {
                budget = frame_wait(), fullscreen = 1;
                wait_ms = (uint32_t)(*budget / 1000000);
                if (wait_ms) t0 = m0;
            } else {
                budget = link_budget();
                // A wait cannot recover a frame that already skipped a draw.
                wait_ms = pending_draws ? 0 : (uint32_t)(*budget / 1000000);
                if (wait_ms > LINK_DRAW_MS) wait_ms = LINK_DRAW_MS;
                linking = wait_ms != 0;
                if (!wait_ms) budget = NULL;
            }
            kind = oneshot > 0 ? (mesh ? WK_ONESHOT_MESH : WK_ONESHOT) : fullscreen ? WK_FULL : WK_LINK;
            if (linking) t0 = kern_now_ns();
            else w0 = t0 ? t0 : wait_ms ? kern_now_ns() : 0;
            vk_exec_ahead(ex);
            // The fast link's wait is one for each pipeline, counted from its first miss (link_budget): what that left
            // unbuilt is a compile, and its later draws, in this frame and the next ones, wait for nothing.
            double building = wait_ms && linking ? vk_pipeline_building_ms(&s) : 0;
            if (wait_ms && linking) {
                uint32_t left = building >= LINK_DRAW_MS ? 0 : LINK_DRAW_MS - (uint32_t)building;
                if (wait_ms > left) wait_ms = left;
            }
            // A mesh pipeline that is known to be compiling gets no fast link, so the few milliseconds a draw waits
            // for one are lost in every frame that meets it until the compile ends, 0.2 to 1.1 s later (MESH_WAIT_MS).
            if (wait_ms && linking && mesh && !fb && building > MESH_WAIT_MS) wait_ms = 0;
            if (wait_ms) p = vk_pipeline_graphics_acquire(&s, &info, &pending, wait_ms, &fast_use);
        } else if (p) RWT_COUNT(RWT_COUNT_PIPE_WARM, 1);
        if (t0 && budget) {
            uint64_t spent = kern_now_ns() - t0;
            *budget = spent < *budget ? *budget - spent : 0;
        }
        why = oneshot > 0 ? "one-shot, shader" : linking ? NULL : wait_ms ? "full-screen" : NULL;
        if (pending && oneshot < 0 && !vk_exec_targets_recent(ex, skip >= 1)) {
            perf_count(PERF_CNT_ONESHOT_WAIT);
            why = "one-shot";
            kind = mesh ? WK_ONESHOT_MESH : WK_ONESHOT;
            if (!w0) w0 = kern_now_ns();
            if (oneshot_budget_on()) {
                uint64_t *pool = frame_wait(), b0 = kern_now_ns();
                p = vk_pipeline_graphics_acquire(&s, &info, &pending, oneshot_ms(pool, mesh && !fb, &s), &fast_use);
                pool_charge(pool, b0);
            } else {
                p = vk_pipeline_graphics_acquire(&s, &info, &pending, ONESHOT_WAIT_MS, &fast_use);
            }
        }
        // A full-screen draw still pending after its budget: skipped, it leaves the frame black or unlit. While the
        // previous picture can stay on screen in its place (vk_frame_hold_left) that is what happens; once that time
        // is used up the draw waits on, from the FULLSCREEN_LAST_MS of its frame, before such a frame is shown.
        uint64_t *last = pending && fullscreen && !vk_frame_hold_left() ? last_wait() : NULL;
        if (last && *last >= 1000000) {
            why = "full-screen, nothing left to hold the picture";
            kind = WK_LAST;
            if (!w0) w0 = kern_now_ns();
            uint64_t b0 = kern_now_ns();
            p = vk_pipeline_graphics_acquire(&s, &info, &pending, (uint32_t)(*last / 1000000), &fast_use);
            pool_charge(last, b0);
        }
        if (m0) wait_note(kind, m0, pending), draw_stats_tick();
        cx->PM.valid = !pending && p && info;
        if (cx->PM.valid) cx->PM.s = s, cx->PM.info = info;
    }
    uint64_t waited = w0 ? kern_now_ns() - w0 : 0;
    static int wait_logs;
    // also a one-shot draw skipped at the end of its wait, however short: its target may not be drawn again
    if (why && (waited >= 2000000 || (pending && kind == WK_ONESHOT)) && wait_logs < 200) {
        char tg[512];
        wait_logs++;
        vk_exec_targets_describe(ex, tg, sizeof tg);
        rt_log("vk_exec: frame %llu: a draw waited %.1f ms for its pipeline (%s%s%s): %u vertices, pass %ux%u, %s",
               (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) + 1, waited / 1e6, why,
               s.feedback ? ", feedback loop" : "", pending ? ", skipped after all" : "", count, ex->pass_w, ex->pass_h,
               tg);
    }
    if (pending) return draw_skipped(ex, mesh, SK_PIPE_PENDING);   // a background worker is building it: skipped until it is ready
    if (!p || !info) return draw_skipped(ex, mesh, SK_PIPE_FAILED);
    if (info->pool && !pool_on()) return draw_skipped(ex, mesh, SK_POOL_OFF);
    RWT_STAGE_END(work_pipeline);
    ROUTE_END(route_pipeline);
    RWT_STAGE(work_state, RWT_STAGE_STATE);
    ROUTE_STAGE(route_state, ROUTE_STATE);
    pipeline_recording_use(ex, fast_use);
    bind_pipeline(ex, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    if (!cx->B.st_valid || memcmp(&cx->B.st, &s, sizeof s)) {
        // Only the dynamic states whose values changed (vk_pipeline_set_dynamic_delta); NX2NAVI_DYN_DELTA=0 records
        // them all after every pipeline bind, as before.
        static int delta = -1;
        if (delta < 0) {
            delta = cfg_bool("NX2NAVI_DYN_DELTA");
            if (!delta) rt_log("vk_exec: every dynamic state recorded after each pipeline bind (NX2NAVI_DYN_DELTA=0)");
        }
        if (delta) vk_exec_frame.dyn_calls += (uint64_t)vk_pipeline_set_dynamic_delta(ex->cb, &s, &cx->B.dyn, mesh && !fb,
                                                                                       &vk_exec_frame.dyn_left);
        else vk_pipeline_set_dynamic(ex->cb, &s);
        ex->recorded++;
        cx->B.st = s, cx->B.st_valid = 1;
        if (ex->mark && vk_exec_frame.draws == ex->mark_draws0) ex->mark->first[0] = vs, ex->mark->first[1] = fs;
    }
    if (!mesh) {
        vk_dlaa_draw(ex);
        vk_mvsurvey_draw(ex);
        vk_mvprev_draw(ex);
    }
    vk_dlaa_jitter_check(ex);   // a draw with another jitter than the viewport recorded last records it again
    record_fixed(ex);
    repeat_stats(ex, info);
    {   // the replay's binding path is the CPU cost the frame profile needs to separate from recording
        VkPipelineUse *indirect_use __attribute__((cleanup(vk_pipeline_use_release))) = NULL;
        const uint32_t image_kinds = (uint32_t)info->pool & ((1u << VK_POOL_KINDS) - 1u);
        if (route_cadence_on && image_kinds) route_cadence_add(CAD_INDIRECT_SUBJECT, 1);
        if (image_kinds && !(image_kinds & ~INDIRECT_IMAGE_KINDS) && indirect_option() &&
            !mesh && !fb && !fbl && !vk_dump_armed && !vk_hdr_track && !vk_exec_in_chunk() &&
            vk_exec_resource_position().scene && nvn_texture_pool_publication_identity(ex->tex_pool).incarnation) {
            if (route_cadence_on) route_cadence_add(CAD_INDIRECT_ELIGIBLE, 1);
            cx->indirect_pipeline = vk_pipeline_graphics_indirect_acquire(&s, &cx->indirect_pipe_info, &indirect_use);
            if (route_cadence_on && cx->indirect_pipe_info) route_cadence_add(CAD_INDIRECT_READY, 1);
        }
        cx->indirect_pipe_use = indirect_use;
        uint64_t bt = bt_now();
        cx->plane_feedback_sampled = fbl;
        cx->plane_feedback_at = vk_exec_resource_position();
        bind_resources(ex, info, 0, NULL);
        cx->indirect_pipeline = VK_NULL_HANDLE;
        cx->indirect_pipe_info = NULL;
        cx->indirect_pipe_use = NULL;
        vk_exec_frame.bind_ns += (uint64_t)(bt_now() - bt);
        vk_exec_frame.bind_calls++;
    }
    if (cx->cpu_sample_canceled || vk_exec_draw_prefix_requested(ex)) return 0;
    if (vk_texture_deferred()) return 0;   // a chunk's lookup waits for its turn: the op is replayed again
    if (fbl & ex->fb_dirty) feedback_barrier(ex);
    const EffectDeclaration *effect = effect_current;
    const int original_draw = !mesh && effect && (effect->opcode == OP_DRAW || effect->opcode == OP_DRAW_IDX) &&
        ex->in_pass && !ex->tonemap_extent.width && !cx->mo_ovr_on && !cx->sf_mvprev && !vk_dlaa_swap_img;
    if (original_draw || vk_ctx()->feedback != VK_FEEDBACK_OFF) {
        uint32_t writes = feedback_writes(ex, &s);
        if (original_draw) {
            RcRegistryPosition at = vk_exec_resource_position();
            if (rc_registry_position_valid(at) && at.scene == effect->position.scene &&
                at.ordinal + 1 == effect->position.ordinal) {
                cx->ordered_targets = (typeof(cx->ordered_targets)){.effect = effect, .at = at, .command = ex->cb,
                    .pipeline = cx->B.pipe[0], .pass = ex->pass_serial, .mask = writes};
            }
        }
        feedback_written(ex, writes, fbl);
    }
    if (!mesh) RWT_CALL(RWT_STAGE_VERTEX, ROUTE_CALL(ROUTE_RESOURCE, bind_vertex_buffers(ex)));
    if (vk_dump_armed) vk_dump_draw(ex, &s, p, info, mesh && !fb);
    if (vk_hdr_track) vk_hdr_draw(ex, info);
    if (vk_texture_deferred()) return 0;
    if (cx->ordered_targets.effect && vk_exec_ordered_draw_observing(ex)) {
        const EffectDeclaration *declared = cx->ordered_targets.effect;
        VkOrderedDrawEvidence evidence = {.pipeline = (uint64_t)(uintptr_t)cx->B.pipe[0],
            .program = ex->prog->serial, .primitive = (uint32_t)vk_pipeline_topology(prim)};
        if (!declared->opaque_reasons) evidence.flags |= ORDERED_DRAW_DECLARE;
        if (cx->ordered_bound_info == info && cx->B.pipe[0] == p) evidence.flags |= ORDERED_DRAW_BINDINGS;
        if (!declared->opaque_reasons && !declared->companion_writes && !declared->possible_linear_writes)
            evidence.flags |= ORDERED_DRAW_READONLY;
        if (ex->target_binding_mask && !(cx->ordered_targets.mask & ~ex->target_binding_mask))
            evidence.flags |= ORDERED_DRAW_TARGETS;
        if (vk_ctx()->feedback != VK_FEEDBACK_OFF && !fbl && !ex->fb_sampled)
            evidence.flags |= ORDERED_DRAW_NO_FEEDBACK;
        if (prim != NVN_DRAW_PRIMITIVE_QUADS && prim != NVN_DRAW_PRIMITIVE_LINE_LOOP &&
            !ex->hud_alpha_attachment && cx->B.pipe[0] == p)
            evidence.flags |= ORDERED_DRAW_NO_SUBSTITUTE;
        if (!shader_wait && !m0) evidence.flags |= ORDERED_DRAW_NO_PIPELINE_WAIT;
        if (!ex->has_render_cond && !vk_exec_xfer_counting()) evidence.flags |= ORDERED_DRAW_NO_QUERY;
        for (uint32_t i = 0; i < cx->cpu_sample_count; ++i)
            if (cx->cpu_samples[i].bound) { evidence.flags |= ORDERED_DRAW_CPU_SAMPLED; break; }
        if (cx->direct_native_count) evidence.flags |= ORDERED_DRAW_NATIVE_SAMPLED;
        const unsigned alias_requires = ORDERED_DRAW_DECLARE | ORDERED_DRAW_BINDINGS | ORDERED_DRAW_TARGETS |
            ORDERED_DRAW_READONLY | ORDERED_DRAW_NO_SUBSTITUTE;
        if ((evidence.flags & alias_requires) == alias_requires &&
            ordered_local_bindings_disjoint(ex, info, &s, declared)) evidence.flags |= ORDERED_DRAW_NO_ALIAS;
        cx->ordered_targets.evidence = evidence;
    }
    vk_exec_oq_draw(ex);
    if (requirement && info->pool && vs && fs && !cx->sf_mvprev && !n_probe_sh)
        pool_requirement_capture(requirement, ex, direct_mesh);
    RWT_COUNT(RWT_COUNT_ISSUED, 1);
    DRS.issued[mesh]++;
    draw_stats_tick();
    return 1;
}

static int prepare_draw(VkExec *ex, int prim, int32_t count, int restart) {
    return prepare_draw_ex(ex, prim, count, restart, 0, 0);
}

// ---- looking ahead (vk_exec.c vk_exec_ahead): the binds and draws of ops the replay has not reached, applied to sx, a
// copy of the replay state. A draw looks its shaders up as prepare_draw_ex will (one not in memory is queued for its
// disk read or translation by that lookup) and names its state to vk_pipeline_hint. The last draw looked up is kept:
// one with the same program, texture binds and state repeats it, as most draws of a pass do.
uint64_t vk_exec_ahead_draws, vk_exec_ahead_lookups;
static struct { int valid; const prog_t *prog; uint64_t serial; uint32_t tex_serial; VkPipeState pipe; } AHL;

void vk_exec_ahead_begin(void) { AHL.valid = 0; }

static void ahead_draw(VkExec *sx) {
    vk_exec_ahead_draws++;
    if (!sx->prog) return;
    if (AHL.valid && AHL.prog == sx->prog && AHL.serial == sx->prog->serial && AHL.tex_serial == sx->tex_serial &&
        !memcmp(&AHL.pipe, &sx->pipe, sizeof AHL.pipe))
        return;
    AHL.valid = 1, AHL.prog = sx->prog, AHL.serial = sx->prog->serial, AHL.tex_serial = sx->tex_serial, AHL.pipe = sx->pipe;
    vk_exec_ahead_lookups++;
    int has_vs, has_fs, vs_wait = 0, fs_wait = 0;
    const GfxShader *vs = shader_for(sx, NVN_STAGE_VS, &has_vs, &vs_wait, 0);
    if (!has_vs) return;   // a mesh program, or none: no libraries
    const GfxShader *fs = shader_for(sx, NVN_STAGE_FS, &has_fs, &fs_wait, 0);
    if (!vs || vs_wait || fs_wait || (has_fs && !fs) || shader_skipped(vs) || shader_skipped(fs)) return;
    VkPipeState s = sx->pipe;
    s.vs = vs, s.fs = fs, s.ts = NULL;
    s.feedback = 0;
    s.prim = NVN_DRAW_PRIMITIVE_TRIANGLES;
    s.depth_minus_w = (uint8_t)(nvn_depth_minus_w() != 0);
    s.y_flip = 1;
    s.prim_restart = 0;
    vk_pipeline_hint(&s);
}

void vk_exec_ahead_op(VkExec *sx, uint32_t op, const void *payload) {
    if (!sx->dc) sx->dc = dc;
    switch (op) {
    case OP_BIND_PROGRAM: {
        const p_bind_program *b = payload;
        sx->prog = b->prog, sx->prog_stages = b->stages;
        break;
    }
    case OP_BIND_STATE: {
        const p_bind_state *b = payload;
        blend_st bs;
        switch (b->kind) {
        case 0:
            memcpy(&bs, b->bytes, sizeof bs);
            if (bs.target < 8) sx->pipe.blend[bs.target] = bs;
            break;
        case 1: memcpy(&sx->pipe.color, b->bytes, sizeof sx->pipe.color); break;
        case 2: memcpy(&sx->pipe.chmask, b->bytes, sizeof sx->pipe.chmask); break;
        case 3: memcpy(&sx->pipe.ms, b->bytes, sizeof sx->pipe.ms); break;
        case 4: memcpy(&sx->pipe.poly, b->bytes, sizeof sx->pipe.poly); break;
        case 5: memcpy(&sx->pipe.ds, b->bytes, sizeof sx->pipe.ds); break;
        }
        break;
    }
    case OP_BIND_VATTR: {
        const p_bind_vattr *b = payload;
        if (b->first < 0 || b->n < 0 || b->first + b->n > 16) break;
        memset(sx->pipe.vattr, 0, sizeof sx->pipe.vattr);
        memcpy(&sx->pipe.vattr[b->first], b->st, sizeof(uint32_t) * (size_t)b->n);
        break;
    }
    case OP_BIND_VSTREAM: {
        const p_bind_vstream *b = payload;
        if (b->first < 0 || b->n < 0 || b->first + b->n > 16) break;
        memset(sx->pipe.vstream, 0, sizeof sx->pipe.vstream);
        memcpy(&sx->pipe.vstream[b->first], b->st, sizeof(vs_st) * (size_t)b->n);
        break;
    }
    case OP_BIND_TEX: case OP_BIND_IMG: {
        const p_bind_handles *b = payload;
        int cap = op == OP_BIND_TEX ? 128 : 32;
        if (b->stage < 0 || b->stage >= 8 || b->first < 0 || b->n < 0 || b->n > 32 || b->first + b->n > cap) break;
        memcpy(op == OP_BIND_TEX ? &sx->tex[b->stage][b->first] : &sx->img[b->stage][b->first], b->h,
               sizeof(uint64_t) * (size_t)b->n);
        sx->tex_serial++;
        break;
    }
    case OP_DRAW: case OP_DRAW_IDX: case OP_DRAW_IDX_IND: ahead_draw(sx); break;
    default: break;
    }
}

// ---- per-object motion
// The camera pass (vk_dlaa.c mv_pass) gives everything the camera's motion, so a character that moves with the camera,
// or on its own, gets the wrong one and DLSS throws its history away there. Each solid scene draw whose position reads
// an object's own uniform blocks (bones c5, place c7, c6; mvobj_draw_ says which are left out and why) is therefore
// drawn a second time (listed during the replay, MQ, and recorded by mv_pass) with its vertex shader's last-frame
// variant (translator patch 0015: the position again from last frame's blocks, bound at slot bank + 15, and last
// frame's camera, written to a spare output) and the fragment shader of mvobj_fs_spv.h, which writes last frame's window
// position minus this frame's. The draw keeps everything else of the original: vertex and index buffers, the other
// uniform blocks, the jittered viewport and the scene depth, tested with the game's own test and its equal case
// (LEQUAL, GEQUAL) without writes, so only the visible surface writes its vector. Last frame's blocks:
// vk_mvprev_find and mo_prev_block; the camera: vk_dlaa_prev_camera. A draw whose variant or pipeline is still
// building, or whose last-frame blocks are not in the snapshot, keeps the camera's motion. NX2NAVI_DLAA_OBJMV=0 turns it
// off (vk_mvprev.c).
static struct {
    int failed;
    uint64_t cand, still, draws, nodata, building, ran, dropped;
    uint64_t ns_check, ns_rec, n_rec, ns_emit, ns_still;
    uint64_t ns_part[3], n_part[3], misses, cyc[3], ncyc, big;   // checks: filter, data and stillness (memo misses), variant and pipeline   // time spent: checks and lookups of every candidate; recording the draws again   // cand: draws whose vertex shader reads c5 or c7
    uint64_t why[5];             // nodata by cause: camera, bones, place, bones copy, place copy
    uint64_t no_out, storage, no_fs;   // variant without the extra output, with storage resources; no fs
    uint64_t other_cam;          // listed draws left out: their camera block is not the scene camera
    uint64_t lk[14][5];          // last-frame lookups per binding index: none, self, side, nearer, refused (another object)
    uint64_t e_draws, e_pipe, e_dyn, e_push, e_pushw, e_sets, e_vb, e_setw, e_setreuse;   // emitted commands (summary)
} MO;

// The motion draws of the frame, kept as a list while the scene replays and recorded into the replay's own command
// buffer by vk_mvobj_execute, through the recorder thread (vk_rec.h) like every other draw: recording them straight
// into a secondary command buffer made the driver's work for each one on the replay thread. What a draw shares with
// the one before it (pipeline, dynamic state, viewport, buffers, descriptors) is recorded once; a push descriptor set
// is pushed again only where a binding changed (pushes update the set in place while its layout stays bound).
typedef struct {
    VkPipeline pipe;
    const VkPipeInfo *info;
    uint32_t st, desc, vb;       // indices into MQ.st, MQ.desc (the draw's packed descriptors) and MQ.vb
    VkDescriptorSet set[2];      // allocated sets; VK_NULL_HANDLE for a pushed one
    VkViewport v;
    VkRect2D sc;
    float bias[3];
    VkBuffer ib;
    VkDeviceSize ib_off;
    VkIndexType it;
    uint32_t count, instances, base_instance;
    int32_t base_vertex;
    uint64_t cam;                // the draw's camera block (c4), this frame's
} MoDraw;
typedef struct { VkBuffer b[17]; VkDeviceSize o[17], sz[17], str[17]; } MoVb;
static struct {
    uint64_t frame, fence;       // the frame and submission the list belongs to
    VkFormat depth_fmt;
    MoDraw *d;
    VkPipeState *st;
    VkDescSlot *desc;
    MoVb *vb;
    int n, cap, nst, cst, nvb, cvb;
    uint32_t ndesc, cdesc;
    NVNbufferRange vin[17];      // the vertex ranges MQ.vb[nvb - 1] was resolved from, under vk_mem_gen vgen
    uint64_t vgen;
    float sup_in[3];             // the support buffer last filled for the list and its inputs
    VkDescriptorBufferInfo sup;
    float par_in[4];             // the fragment shader's parameters last written and their inputs
    VkDescriptorBufferInfo par;
    VkDescriptorSetLayout aset_layout[2];   // the last allocated set per set number, with its descriptors
    VkDescriptorSet aset[2];
    uint32_t aset_n[2];
    VkDescSlot aset_d[2][MAX_DESC];
} MQ;

static void *mo_grow(void *p, int *cap, int need, size_t elem) {
    if (need <= *cap) return p;
    int c = *cap ? *cap : 256;
    while (c < need) c *= 2;
    if (!(p = realloc(p, elem * (size_t)c))) rt_fatal("vk_exec: out of memory");
    *cap = c;
    return p;
}

// The position bank masks of the draws considered (gfx_shader_mvprev_banks), with counts, for the summary.
static struct { uint32_t mask; uint64_t n; int ubo, ssbo, tex; } MM[32];   // ubo, ssbo, tex: the first vertex shader's
static void mo_mask_note(uint32_t banks, const GfxShader *vs) {
    for (int i = 0; i < 32; i++)
        if (MM[i].mask == banks || !MM[i].n) {
            if (!MM[i].n) {
                const GfxShaderRes *r;
                MM[i].ubo = gfx_shader_resources(vs, GFX_RES_UBO, &r), MM[i].ssbo = gfx_shader_resources(vs, GFX_RES_SSBO, &r);
                MM[i].tex = gfx_shader_resources(vs, GFX_RES_TEX, &r);
            }
            MM[i].mask = banks, MM[i].n++;
            return;
        }
}

static void mo_drop(void) {
    if (MQ.n) MO.dropped++;
    MQ.n = MQ.nst = MQ.nvb = 0, MQ.ndesc = 0, MQ.frame = 0;
}

static uint64_t mo_gen = 1;   // the list's snapshot (mo_prev_cached), bumped by mo_begin
static struct { uint32_t mask, chg, n; } MF[16];   // this list's draws per position banks and changed banks
static char fm_last[400];                          // the last executed list's, formatted (vk_mvobj_frame_masks)

// Starts this frame's list (the old one, never executed, is dropped).
static void mo_begin(VkExec *ex, uint64_t frame) {
    mo_drop();
    mo_gen++;
    memset(MF, 0, sizeof MF);
    MQ.frame = frame, MQ.fence = ex->fence, MQ.depth_fmt = ex->depth.format;
    memset(MQ.vin, 0, sizeof MQ.vin);
    MQ.vgen = 0, MQ.sup.buffer = MQ.par.buffer = VK_NULL_HANDLE;
    memset(MQ.aset, 0, sizeof MQ.aset);
}

static const GfxShader *mo_fs(int loc) {
    if (loc < 0 || loc >= 16) return NULL;
    const GfxShader *s = gfx_shader_motion_fragment(loc);
    if (!s) {
        MO.failed = 1;
        rt_log("vk_exec: the per-object motion fragment shader is malformed: off");
    }
    return s;
}

// The write of binding b from its packed descriptors.
static VkWriteDescriptorSet mo_write(const VkPipeBinding *b, const VkDescSlot *d) {
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = b->binding,
                              .descriptorCount = b->count ? b->count : 1, .descriptorType = b->type};
    if (b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || b->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
        b->type == VK_DESCRIPTOR_TYPE_SAMPLER)
        w.pImageInfo = &d->image;
    else
        w.pBufferInfo = &d->buffer;   // VkDescSlot is 24 bytes, as VkDescriptorBufferInfo: arrays line up
    return w;
}

// The descriptors of a motion draw, packed into MQ.desc at q->desc without the binding caches of the command buffer
// being replayed (B, DS, RS), which then stay true for its next draw: uniform buffers (through ubo_info, so with
// mo_ovr), the support buffer and sampled textures. An allocated set is written here (or the last one reused when it
// would hold the same); a pushed set is pushed by mo_emit. 0 for a pipeline with storage buffers, images or texel
// buffers (not drawn again).
static int mo_desc(VkExec *ex, const VkPipeInfo *info, MoDraw *q) {
    if (info->n_bindings > MAX_BINDINGS || info->pool) return 0;
    uint32_t total = 0;
    for (uint32_t i = 0; i < info->n_bindings; i++) total += info->bindings[i].count ? info->bindings[i].count : 1;
    if (total > MAX_DESC) return 0;
    int cdesc = (int)MQ.cdesc;
    MQ.desc = mo_grow(MQ.desc, &cdesc, (int)(MQ.ndesc + total), sizeof *MQ.desc);
    MQ.cdesc = (uint32_t)cdesc;
    VkDescSlot *d = MQ.desc + MQ.ndesc;
    memset(d, 0, total * sizeof *d);   // unused bytes zero: equal descriptors compare equal
    for (uint32_t i = 0, nd = 0; i < info->n_bindings; i++) {
        const VkPipeBinding *b = &info->bindings[i];
        const GfxShaderRes *r = b->res;
        uint32_t cnt = b->count ? b->count : 1;
        VkDescSlot *o = &d[nd];
        int st = nvn_stage_of(b->stage);
        if (b->kind == VK_PIPE_SUPPORT) {
            float in[3];
            support_in(ex, in);
            if (!MQ.sup.buffer || memcmp(in, MQ.sup_in, sizeof in)) {
                VkBuffer sb;
                VkDeviceSize so;
                support_fill(scratch(ex, SUPPORT_BYTES, &sb, &so), in[0], in[1], in[2]);
                MQ.sup = (VkDescriptorBufferInfo){sb, so, SUPPORT_BYTES};
                memcpy(MQ.sup_in, in, sizeof in);
            }
            o->buffer = MQ.sup;
        } else if (b->kind == GFX_RES_UBO) {
            for (uint32_t k = 0; k < cnt; k++) o[k].buffer = ubo_info(ex, st, r->slot + (int)k);
        } else if (b->kind == GFX_RES_SSBO && !(r->flags & 1)) {   // read only: instance data of foliage and such
            for (uint32_t k = 0; k < cnt; k++) o[k].buffer = ssbo_info(ex, st, r, 0);
        } else if (b->kind == GFX_RES_TEX && b->type != VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER) {
            vk_texture_lock();
            for (uint32_t k = 0; k < cnt; k++) {
                int slot = r->slot + (int)k;
                tex_info(ex, r, slot >= 0 && slot < 128 ? ex->tex[st][slot] : 0, 0, r->separate, &o[k].image, NULL);
            }
            vk_texture_unlock();
        } else {
            return 0;
        }
        nd += cnt;
    }
    if (vk_texture_deferred()) return 0;   // incomplete motion descriptors cannot enter the frame's retained list
    uint32_t n_sets = info->n_sets ? info->n_sets : 1;
    q->set[0] = q->set[1] = VK_NULL_HANDLE;
    for (uint32_t s = 0, i0 = 0, k0 = 0; s < n_sets && s < 2; s++) {
        uint32_t i1 = i0, k1 = k0;
        while (i1 < info->n_bindings && (n_sets == 1 || info->bindings[i1].set == s))
            k1 += info->bindings[i1].count ? info->bindings[i1].count : 1, i1++;
        if (i1 > i0 && !(s ? info->push1 : info->push)) {
            VkDescriptorSetLayout sl = s ? info->set_layout1 : info->set_layout;
            if (MQ.aset[s] && MQ.aset_layout[s] == sl && MQ.aset_n[s] == k1 - k0 &&
                !memcmp(MQ.aset_d[s], d + k0, (k1 - k0) * sizeof *d)) {
                q->set[s] = MQ.aset[s];
                MO.e_setreuse++;
            } else {
                static VkWriteDescriptorSet w[MAX_BINDINGS];
                VkDescriptorSet set = alloc_set(ex, sl);
                for (uint32_t i = i0, k = k0; i < i1; k += info->bindings[i].count ? info->bindings[i].count : 1, i++)
                    w[i - i0] = mo_write(&info->bindings[i], d + k), w[i - i0].dstSet = set;
                vkUpdateDescriptorSets(vk_ctx()->device, i1 - i0, w, 0, NULL);
                q->set[s] = MQ.aset[s] = set, MQ.aset_layout[s] = sl, MQ.aset_n[s] = k1 - k0;
                memcpy(MQ.aset_d[s], d + k0, (k1 - k0) * sizeof *d);
                MO.e_setw++;
            }
        }
        i0 = i1, k0 = k1;
    }
    q->desc = MQ.ndesc;
    MQ.ndesc += total;
    return 1;
}

// The draw's vertex buffers as bind_vertex_buffers resolves them, into MQ.vb; the previous entry again while the
// ranges and vk_mem_gen are the same (most motion draws in a row are one model's parts).
static uint32_t mo_vertex_buffers(VkExec *ex) {
    uint64_t gen = vk_mem_gen();
    if (MQ.nvb && MQ.vgen == gen && !memcmp(MQ.vin, ex->vbuf, sizeof MQ.vin)) {
        const MoVb *l = &MQ.vb[MQ.nvb - 1];
        int same = 1;
        if (!vk_pipeline_vertex_input_dynamic())
            for (int b = 0; b < 16 && same; b++) same = l->str[b] == ex->pipe.vstream[b].stride;
        if (same) return (uint32_t)MQ.nvb - 1;
    }
    MQ.vb = mo_grow(MQ.vb, &MQ.cvb, MQ.nvb + 1, sizeof *MQ.vb);
    MoVb *v = &MQ.vb[MQ.nvb];
    for (int b = 0; b < 17; b++) {
        v->b[b] = Z.zbuf, v->o[b] = 0, v->sz[b] = ZERO_BYTES, v->str[b] = b < 16 ? ex->pipe.vstream[b].stride : 0;
        if (b == VK_PIPE_ZERO_BINDING) continue;
        const NVNbufferRange *r = &ex->vbuf[b];
        VkMemSpan sp;
        if (!r->address || !vk_mem_resolve(r->address, 1, &sp)) continue;
        VK_MEM_USE(sp);
        v->b[b] = sp.buffer, v->o[b] = sp.offset, v->sz[b] = r->size && r->size < sp.avail ? r->size : sp.avail;
    }
    memcpy(MQ.vin, ex->vbuf, sizeof MQ.vin);
    MQ.vgen = gen;
    return (uint32_t)MQ.nvb++;
}

// Records the list into cb (the replay's command buffer, inside the motion pass's rendering), skipping what the draw
// before already set.
static void mo_emit(VkCommandBuffer cb) {
    int dyn_vi = vk_pipeline_vertex_input_dynamic();
    VkPipeline pipe = VK_NULL_HANDLE;
    uint32_t st = UINT32_MAX, vb = UINT32_MAX;
    VkPipelineLayout lay[2] = {0};
    const VkPipeInfo *pinfo[2] = {0};
    int pdesc[2] = {-1, -1};      // the pushed set's descriptors (MQ.desc index) under lay/pinfo, -1 none
    VkDescriptorSet bound[2] = {0};
    const MoDraw *p = NULL;
    for (int n = 0; n < MQ.n; p = &MQ.d[n++]) {
        const MoDraw *q = &MQ.d[n];
        const VkPipeInfo *info = q->info;
        if (q->pipe != pipe) vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, q->pipe), pipe = q->pipe, MO.e_pipe++;
        if (q->st != st) vk_pipeline_set_dynamic(cb, &MQ.st[q->st]), st = q->st, MO.e_dyn++;
        if (!p || memcmp(&q->v, &p->v, sizeof q->v)) vkCmdSetViewportWithCount(cb, 1, &q->v);
        if (!p || memcmp(&q->sc, &p->sc, sizeof q->sc)) vkCmdSetScissorWithCount(cb, 1, &q->sc);
        if (!p || memcmp(q->bias, p->bias, sizeof q->bias)) vkCmdSetDepthBias(cb, q->bias[0], q->bias[1], q->bias[2]);
        uint32_t n_sets = info->n_sets ? info->n_sets : 1;
        const VkDescSlot *d = MQ.desc + q->desc;
        for (uint32_t s = 0, i0 = 0, k0 = 0; s < n_sets && s < 2; s++) {
            uint32_t i1 = i0, k1 = k0;
            while (i1 < info->n_bindings && (n_sets == 1 || info->bindings[i1].set == s))
                k1 += info->bindings[i1].count ? info->bindings[i1].count : 1, i1++;
            if (i1 > i0) {
                if (s ? info->push1 : info->push) {
                    // the bindings that differ from the last push of this layout and pipeline (all after another)
                    int same = lay[s] == info->layout && pinfo[s] == info && pdesc[s] >= 0;
                    const VkDescSlot *pd = same ? MQ.desc + pdesc[s] : NULL;
                    VkWriteDescriptorSet w[MAX_BINDINGS];
                    uint32_t nw = 0;
                    for (uint32_t i = i0, k = k0; i < i1; i++) {
                        uint32_t cnt = info->bindings[i].count ? info->bindings[i].count : 1;
                        if (!same || memcmp(d + k, pd + k, cnt * sizeof *d)) w[nw++] = mo_write(&info->bindings[i], d + k);
                        k += cnt;
                    }
                    if (nw) rec_push(vk_pipeline_push_fn(), cb, VK_PIPELINE_BIND_POINT_GRAPHICS, info->layout, s, nw, w);
                    MO.e_push += nw != 0, MO.e_pushw += nw;
                    lay[s] = info->layout, pinfo[s] = info, pdesc[s] = (int)q->desc, bound[s] = VK_NULL_HANDLE;
                } else if (q->set[s] != bound[s] || lay[s] != info->layout) {
                    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, info->layout, s, 1, &q->set[s], 0, NULL);
                    bound[s] = q->set[s], lay[s] = info->layout, pinfo[s] = info, pdesc[s] = -1, MO.e_sets++;
                }
            }
            i0 = i1, k0 = k1;
        }
        if (q->vb != vb) {
            const MoVb *v = &MQ.vb[q->vb];
            vkCmdBindVertexBuffers2(cb, 0, 17, v->b, v->o, v->sz, dyn_vi ? NULL : v->str);
            vb = q->vb, MO.e_vb++;
        }
        if (!p || q->ib != p->ib || q->ib_off != p->ib_off || q->it != p->it) vkCmdBindIndexBuffer(cb, q->ib, q->ib_off, q->it);
        vkCmdDrawIndexed(cb, q->count, q->instances, 0, q->base_vertex, q->base_instance);
        MO.e_draws++;
    }
}

static int mvobj_pick(VkExec *ex, const GfxShader **vs_out, uint32_t *banks_out, uint64_t t0);
static void mvobj_draw_(VkExec *ex, const p_draw_idx *d, VkBuffer ib, VkDeviceSize ib_off, uint64_t t0,
                        const GfxShader *vs, uint32_t banks);
// The chunks of a parallel group (vk_exec.c) add to the frame's list at once: whether a draw is listed at all is decided
// by its own draw context (mvobj_pick, its memo per context), and only the frame's list, its memos and statistics go
// under mo_lock there: under one lock for the whole check, the chunks' scene draws waited for each other. The order of
// the list does not change the picture: its draws write motion without blending, tested against the scene depth they
// do not write.
static PlatMutex mo_lock = PLAT_MUTEX_INIT;

static void mvobj_draw(VkExec *ex, const p_draw_idx *d, VkBuffer ib, VkDeviceSize ib_off) {
    if (MO.failed || !vk_mvprev_on() || !ex->dc->B.st_valid || vk_texture_deferred()) return;
    static int timed = -1;
    if (timed < 0) timed = rt_knob("MVOBJ_TIMES", "0");   // NX2NAVI_MVOBJ_TIMES=1: the summary's times (the clock reads cost)
    uint64_t t0 = timed ? kern_now_ns() : 0;
    for (unsigned attempt = 0; ; attempt++) {
        const GfxShader *vs;
        uint32_t banks;
        int listed = mvobj_pick(ex, &vs, &banks, t0);
        int lk = listed && !vk_texture_deferred() && vk_exec_shared();
        if (lk) plat_mutex_lock(&mo_lock);
        if (listed && !vk_texture_deferred()) mvobj_draw_(ex, d, ib, ib_off, t0, vs, banks);
        if (lk) plat_mutex_unlock(&mo_lock);
        if (!vk_texture_deferred()) break;
        // The primary draw is already recorded. Retry only motion preparation, after releasing the list lock;
        // replaying the whole opcode would duplicate the primary draw. Neither an incomplete pick nor mo_desc
        // has admitted a motion draw. The same command buffer and its primary binding state remain in use.
        if (attempt) rt_fatal("vk_exec: motion resources still deferred after their ordered retry");
        vk_texture_deferred_take();
        vk_exec_pass_end(ex);
        ex->rt_resolved = 0, ex->dirty = VK_EXEC_DIRTY_ALL;
        vk_exec_turn();
    }
    if (t0) __atomic_add_fetch(&MO.ns_check, kern_now_ns() - t0, __ATOMIC_RELAXED);
}

// NX2NAVI_MVOBJ_BANKS=1 (test): for scene draws, the words of each other uniform bank (c3, c6, c8-c16) that changed
// since the same shader's draw last frame, logged at frame 3000: where the time that moves wind and water lives
static void mvobj_banks(VkExec *ex) {
    DrawCtx *const cx = ex->dc;
    static int on = -1;
    if (on < 0) on = rt_knob("MVOBJ_BANKS", "0");
    if (!on || !cx->B.st_valid) return;
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (frame < 2999 || frame > 3000) return;
    static struct { const GfxShader *vs; int bank; uint64_t frame; float w[64]; int n; } tab[4096];
    static int logged;
    const GfxShaderRes *ur;
    int nu = gfx_shader_resources(cx->B.st.vs, GFX_RES_UBO, &ur);
    for (int i = 0; i < nu; i++) {
        int bank = ur[i].slot;
        if (bank < 3 || bank == 4 || bank == 5 || bank == 7 || bank > 16) continue;
        const p_bind_buf *u = &ex->ubo[NVN_STAGE_VS][bank - 3];
        uint32_t n = u->size < 256 ? (uint32_t)u->size / 4 : 64;
        const float *now = n ? (const float *)vk_usnap_bytes(u->addr, n * 4) : NULL;
        if (!now) continue;
        uint32_t k =
            (uint32_t)(((uintptr_t)cx->B.st.vs ^ (uint64_t)bank * 0x9E3779B97F4A7C15ull) * 0xff51afd7ed558ccdull >> 52);
        if (frame == 2999) {
            tab[k].vs = cx->B.st.vs, tab[k].bank = bank, tab[k].frame = frame, tab[k].n = (int)n;
            memcpy(tab[k].w, now, n * 4);
        } else if (tab[k].vs == cx->B.st.vs && tab[k].bank == bank && tab[k].frame == 2999 && logged < 80) {
            char line[700];
            int o = 0, nd = 0;
            for (int j = 0; j < tab[k].n && j < (int)n && o < 600; j++)
                if (memcmp(&tab[k].w[j], &now[j], 4)) nd++, o += snprintf(line + o, sizeof line - o, " [%d] %g>%g", j, tab[k].w[j], now[j]);
            if (nd) logged++, rt_log("mvbanks: vs %p c%d size %#llx: %d words%s", (const void *)cx->B.st.vs, bank,
                                     (unsigned long long)u->size, nd, line);
            tab[k].frame = 0;
        }
    }
}

// 1: old is cur a little changed or the same (every float within 10 %, at least 1.0 and at most 4.0); *changed: not
// the same. The cap: NX2navi's world positions are in the thousands, and 10 % of them let another object's block a few
// units away pass as this one moved; nothing moves 4 units in a frame.
static int mo_similar(const uint8_t *cur, const uint8_t *old, uint64_t n, int *changed) {
    *changed = 0;
    if (!memcmp(cur, old, n)) return 1;
    // word by word as integers; float arithmetic only on two normal floats (the blocks hold integers too, and
    // denormal arithmetic took this loop 1.9 million cycles a block)
    const uint32_t *x = (const uint32_t *)cur, *y = (const uint32_t *)old;
    for (uint64_t w = 0; w < n / 4; w++) {
        if (x[w] == y[w]) continue;
        uint32_t ex = x[w] >> 23 & 0xff, ey = y[w] >> 23 & 0xff;
        if (!ex || ex == 0xff || !ey || ey == 0xff) continue;   // not both normal floats: an integer or a tiny value
        float fx, fy;
        memcpy(&fx, &x[w], 4), memcpy(&fy, &y[w], 4);
        float dd = fabsf(fx - fy), tol = 0.1f * fabsf(fy);
        if (dd > (tol < 1.0f ? 1.0f : tol > 4.0f ? 4.0f : tol)) return 0;
    }
    *changed = 1;
    return 1;
}

// Last frame's copy of a block, accepted when it is this frame's block a little changed (mo_similar,
// which see): a block of another object the address rule found would make motion up. 1 and *out: found (the block itself
// when it is unchanged, *changed 0); 0: none, the draw keeps this frame's block there.
static int mo_prev_block(int index, const p_bind_buf *u, VkDescriptorBufferInfo *out, int *changed) {
    uint64_t max = LIM.ubo_max, n = u->size < max ? u->size : max, pa;
    int how;
    *changed = 0;
    // c9 and c11 keep this frame's block. With the copies the address rule finds for c11 and last frame's c9, the
    // c4 c7 c9 c11 draws (walls, cliffs, arches) got several pixels of motion under a still camera (NX2NAVI_MV_CHECK,
    // those draws alone: 34 % of the picture moving; with c11 kept, 0.8 %). With c11 kept, their c9 still changes every
    // frame while nothing moves (the check's per-draw line: about 120 such draws a frame changed in c9 alone), the
    // object scale the picture shows is 0.6-0.8 of theirs, and with Link stopped against a cliff 40-77 % of the picture
    // got 1-3 px of motion that flipped direction, three times the warp error of the camera's vectors. With c9 kept too,
    // the turning run is as good (object warp error 0.46 of the camera's). Why their copies are wrong is not known.
    // NX2NAVI_MVPREV_SKIP=<hex bank mask> (test) replaces the default a00 (bit n: cn).
    static long skip = -2;
    if (skip == -2) {
        const char *e = cfg_get("NX2NAVI_MVPREV_SKIP");
        skip = e && *e ? strtol(e, NULL, 16) : 1L << 9 | 1L << 11;
    }
    if (skip >> (index + 3) & 1) return 0;
    uint64_t c0 = __builtin_ia32_rdtsc();
    int found = vk_mvprev_find(index, u->addr, u->size, &pa, &how);
    uint64_t c1 = __builtin_ia32_rdtsc();
    MO.cyc[0] += c1 - c0, MO.ncyc++, MO.big += n;
    if (index >= 0 && index < 14) MO.lk[index][found ? how : MVPREV_NONE]++;
    if (!found || !vk_usnap_find(pa, n, LIM.ubo_align, out)) return 0;
    if (how == MVPREV_SELF) return 1;   // bound at the same address last frame: not written again
    const uint8_t *map = vk_usnap_map(), *cur = vk_usnap_bytes(u->addr, n);
    uint64_t c2 = __builtin_ia32_rdtsc();
    MO.cyc[1] += c2 - c1;
    if (!cur) return 0;
    const uint8_t *old = map + out->offset;
    static long trust = -2;   // NX2NAVI_MVPREV_TRUST=<hex bank mask> (test): the copy found is taken without the check
    if (trust == -2) {
        const char *e = cfg_get("NX2NAVI_MVPREV_TRUST");
        trust = e && *e ? strtol(e, NULL, 16) : 0;
    }
    if (trust >> (index + 3) & 1) {
        *changed = memcmp(cur, old, n) != 0;
        return 1;
    }
    int r = mo_similar(cur, old, n, changed);
    MO.cyc[2] += __builtin_ia32_rdtsc() - c2;
    if (!r && index >= 0 && index < 14) MO.lk[index][4]++;
    return r;
}

// mo_prev_block once per block and list: many draws share their blocks (the scene's c14, a model's c7 and c9 across
// its parts), and the lookup with its comparison was most of the checks' time.
static int mo_prev_cached(int index, const p_bind_buf *u, VkDescriptorBufferInfo *out, int *changed) {
    static struct { uint64_t gen, addr, size; int index, r, changed; VkDescriptorBufferInfo out; } bc[4096];
    uint32_t i = (uint32_t)((u->addr ^ (uint64_t)index << 56 ^ u->size << 40) * 0x9E3779B97F4A7C15ull >> 52);
    if (bc[i].gen == mo_gen && bc[i].addr == u->addr && bc[i].size == u->size && bc[i].index == index) {
        *out = bc[i].out, *changed = bc[i].changed;
        return bc[i].r;
    }
    int r = mo_prev_block(index, u, out, changed);
    bc[i].gen = mo_gen, bc[i].addr = u->addr, bc[i].size = u->size, bc[i].index = index;
    bc[i].r = r, bc[i].changed = *changed, bc[i].out = *out;
    return r;
}

// Whether the draw goes on to the frame's list (mvobj_draw_), with its motion variant and the banks its position reads;
// this draw context alone decides (no lock in a chunk): the draw's state, and the variant memo per context.
static int mvobj_pick(VkExec *ex, const GfxShader **vs_out, uint32_t *banks_out, uint64_t t0) {
    DrawCtx *const cx = ex->dc;
    if (!vk_exec_in_chunk()) mvobj_banks(ex);   // a test's log of every scene draw (its tables are not shared)
    const VkExecTarget *z = &ex->depth;
    if (!z->image || z->width < DLAA_SCENE_MIN_W || z->format != VK_FORMAT_D32_SFLOAT || cx->B.st.samples > 1 ||
        cx->B.st.raster_discard)
        return 0;
    // solid geometry only, which tests and writes the scene depth: effects, particles and screen quads write none, and
    // drawn again they would put their motion on the surfaces behind them (DLSS takes those from the surface)
    if (!cx->B.st.ds.dt || !cx->B.st.ds.dw) return 0;
    // a vertex shader that reads a user bank besides the camera's (c4) may move on its own
    const GfxShaderRes *ur;
    int nu = gfx_shader_resources(cx->B.st.vs, GFX_RES_UBO, &ur), reads = 0;
    for (int i = 0; i < nu; i++) reads |= ur[i].slot >= 3 && ur[i].slot <= 16 && ur[i].slot != 4;
    if (!reads) return 0;
    __atomic_add_fetch(&MO.cand, 1, __ATOMIC_RELAXED);
    if (t0) {
        __atomic_add_fetch(&MO.ns_part[0], kern_now_ns() - t0, __ATOMIC_RELAXED);
        __atomic_add_fetch(&MO.n_part[0], 1, __ATOMIC_RELAXED);
    }
    if (!__atomic_load_n(&LIM.ubo_max, __ATOMIC_ACQUIRE)) limits_init();
    // the variant: the translation of the same code and answers, kept per shader once found; it names the banks the
    // position depends on (0: none, the shader is skipped from then on)
    typedef struct { const GfxShader *of, *vs; uint32_t banks; } VMemo;
    VMemo *vmemo = cx->mo_vm;
    if (!vmemo && !(vmemo = cx->mo_vm = calloc(1024, sizeof *vmemo))) rt_fatal("vk: out of memory (motion memo)");
    uint32_t vi = (uint32_t)((uintptr_t)cx->B.st.vs * 0x9E3779B97F4A7C15ull >> 54);
    if (vmemo[vi].of != cx->B.st.vs) {
        int has, pending = 0;
        cx->sf_mvprev = 1;
        const GfxShader *v = shader_for(ex, NVN_STAGE_VS, &has, &pending, 0);
        cx->sf_mvprev = 0;
        if (vk_texture_deferred()) return 0;
        if (!v || pending) {
            __atomic_add_fetch(&MO.building, 1, __ATOMIC_RELAXED);
            return 0;
        }
        GfxShaderIo io[32];
        uint32_t extra = gfx_shader_outputs(v, io) & ~gfx_shader_outputs(cx->B.st.vs, io);
        uint32_t banks = extra ? gfx_shader_mvprev_banks(v) & 0x1fff8u : 0;
        vmemo[vi].of = cx->B.st.vs, vmemo[vi].vs = v, vmemo[vi].banks = banks;
        vk_mvprev_want((banks & ~(1u << 4)) >> 3);   // binding index = bank - 3
    }
    const GfxShader *vs = vmemo[vi].vs;
    uint32_t banks = vmemo[vi].banks;
    if (!banks || !(banks & ~(1u << 4))) {
        __atomic_add_fetch(&MO.no_out, 1, __ATOMIC_RELAXED);
        return 0;
    }
    // a position without the scene camera (c4) has a view of its own (c8 c9 c10 [c13]: its c8 is at a new address every
    // frame, last frame's is never found): drawn again it would get this frame's view and no camera motion
    // (NX2NAVI_MV_CHECK while turning: 6.2 px end-point error against the camera vectors' 1.7)
    static int noc4 = -1;
    if (noc4 < 0) noc4 = rt_knob("MVOBJ_NOC4", "0");   // NX2NAVI_MVOBJ_NOC4=1 (test): drawn again all the same
    if (!(banks >> 4 & 1) && !noc4) {
        __atomic_add_fetch(&MO.no_out, 1, __ATOMIC_RELAXED);
        return 0;
    }
    // only positions that read an object's own blocks: bones (c5), place (c7) or c6. The rest (terrain and grass: c14
    // c15 c16, with or without c9) measured no better than the camera's motion (NX2NAVI_MV_CHECK, turning, those draws
    // alone: object warp error 0.112 against the camera's 0.113, the object part 0.4 of what the picture shows) and
    // were half the draws checked and listed. NX2NAVI_MVOBJ_ALL=1 (test) takes them again.
    static int all = -1;
    if (all < 0) all = rt_knob("MVOBJ_ALL", "0");
    if (!all && !(banks & (1u << 5 | 1u << 6 | 1u << 7))) {
        __atomic_add_fetch(&MO.no_out, 1, __ATOMIC_RELAXED);
        return 0;
    }
    // NX2NAVI_MVOBJ_ONLY=<hex bank mask> (test): only draws whose position reads no bank outside the mask (bit n: cn)
    static long only = -2;
    if (only == -2) {
        const char *e = cfg_get("NX2NAVI_MVOBJ_ONLY");
        only = e && *e ? strtol(e, NULL, 16) : -1;
    }
    if (only >= 0 && banks & ~(uint32_t)only & ~(1u << 4)) return 0;
    static long exact = -2;   // NX2NAVI_MVOBJ_EXACT=<hex bank mask> (test): only draws with exactly these position banks
    if (exact == -2) {
        const char *e = cfg_get("NX2NAVI_MVOBJ_EXACT");
        exact = e && *e ? strtol(e, NULL, 16) : -1;
    }
    if (exact >= 0 && banks != (uint32_t)exact) return 0;
    *vs_out = vs, *banks_out = banks;
    return 1;
}

// A draw mvobj_pick took, onto the frame's list (in a chunk under mo_lock): the list begins at the first such draw of
// the frame's submission (mo_emit drops a list of another frame, submission or depth format).
static void mvobj_draw_(VkExec *ex, const p_draw_idx *d, VkBuffer ib, VkDeviceSize ib_off, uint64_t t0,
                        const GfxShader *vs, uint32_t banks) {
    DrawCtx *const cx = ex->dc;
    const VkExecTarget *z = &ex->depth;
    uint64_t tp = t0 ? kern_now_ns() : 0;
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (MQ.frame != frame || MQ.fence != ex->fence || MQ.depth_fmt != z->format) mo_begin(ex, frame);
    mo_mask_note(banks, cx->B.st.vs);
    // last frame's camera and blocks; held still when none of the position's blocks changed (most of the scenery)
    VkDescriptorBufferInfo cam, prevb[17];
    float jit[2];
    if (!vk_dlaa_prev_camera(&cam, jit)) {
        MO.nodata++, MO.why[0]++;
        return;
    }
    static struct { uint64_t frame, key; int moving; VkDescriptorBufferInfo b[17]; uint32_t have; } memo[8192];
    uint64_t key = banks;
    for (int b = 3; b <= 16; b++)
        if (banks >> b & 1 && b != 4) key = (key ^ ex->ubo[NVN_STAGE_VS][b - 3].addr) * 0x100000001b3ull;
    uint32_t mi = (uint32_t)(key * 0xff51afd7ed558ccdull >> 51);
    uint32_t have = 0;
    if (memo[mi].frame == frame && memo[mi].key == key) {
        if (!memo[mi].moving) {
            if (t0) MO.ns_still += kern_now_ns() - tp;
            return (void)MO.still++;
        }
        memcpy(prevb, memo[mi].b, sizeof prevb), have = memo[mi].have;
    } else {
        MO.misses++;
        int moving = 0;
        for (int b = 3; b <= 16; b++) {
            if (!(banks >> b & 1) || b == 4) continue;
            const p_bind_buf *u = &ex->ubo[NVN_STAGE_VS][b - 3];
            int changed;
            if (u->addr && u->size && mo_prev_cached(b - 3, u, &prevb[b], &changed))
                have |= 1u << b, moving |= changed << b;   // the banks whose block changed
        }
        memo[mi].frame = frame, memo[mi].key = key, memo[mi].moving = moving;
        memcpy(memo[mi].b, prevb, sizeof prevb), memo[mi].have = have;
        if (!moving) {
            if (t0) MO.ns_still += kern_now_ns() - tp;
            return (void)MO.still++;
        }
    }
    if (t0) MO.ns_part[1] += kern_now_ns() - tp, MO.n_part[1]++, tp = kern_now_ns();
    GfxShaderIo io[32];
    uint32_t extra = gfx_shader_outputs(vs, io) & ~gfx_shader_outputs(cx->B.st.vs, io);
    const GfxShaderRes *r;
    if (gfx_shader_resources(vs, GFX_RES_IMG, &r)) {
        MO.storage++;
        return;
    }
    const GfxShader *fs = mo_fs(31 - __builtin_clz(extra));
    if (!fs) {
        MO.no_fs++;
        return;
    }
    VkPipeState ms = cx->B.st;
    ms.vs = vs, ms.fs = fs, ms.feedback = 0;
    memset(ms.color_fmt, 0, sizeof ms.color_fmt);
    ms.color_fmt[0] = NVN_FORMAT_RG16F;
    // blending off (blend_en below); the factors stay the game's, valid NVN values
    ms.color.blend_en = 0, ms.color.logic_op = 0;
    ms.chmask.mask = 0x3;   // r and g of target 0
    ms.ms.a2c = 0;
    // the game's own test with its equal case (LESS -> LEQUAL, GREATER -> GEQUAL): the surface the draw left in the
    // scene depth passes, anything nearer hides it (NX2NAVI_MVOBJ_EQUAL=1: EQUAL, for comparison)
    static int eq = -1;
    if (eq < 0) eq = rt_knob("MVOBJ_EQUAL", "0");
    int df = cx->B.st.ds.df;
    df = eq ? NVN_DEPTH_FUNC_EQUAL : df == NVN_DEPTH_FUNC_LESS ? NVN_DEPTH_FUNC_LEQUAL
       : df == NVN_DEPTH_FUNC_GREATER ? NVN_DEPTH_FUNC_GEQUAL : df == NVN_DEPTH_FUNC_LEQUAL || df == NVN_DEPTH_FUNC_GEQUAL ? df
       : NVN_DEPTH_FUNC_EQUAL;
    ms.ds.dt = 1, ms.ds.dw = 0, ms.ds.df = (uint64_t)df, ms.ds.st = 0;
    // the pipeline per state, kept: the lookup hashes and locks the whole state
    static struct { VkPipeState st; VkPipeline p; const VkPipeInfo *info; int used; } pmemo[64];
    static int plast = -1;   // the entry of the last draw: a model's parts in a row share the state, no hash then
    uint32_t pi;
    if (plast >= 0 && pmemo[plast].used && !memcmp(&pmemo[plast].st, &ms, sizeof ms)) {
        pi = (uint32_t)plast;
    } else {
        uint64_t ph = 0xcbf29ce484222325ull;
        for (size_t i = 0; i < sizeof ms; i += 8) {
            uint64_t w8;
            memcpy(&w8, (const uint8_t *)&ms + i, sizeof ms - i < 8 ? sizeof ms - i : 8);
            ph = (ph ^ w8) * 0x100000001b3ull;
        }
        pi = (uint32_t)(ph >> 58);
    }
    const VkPipeInfo *info = NULL;
    VkPipeline pipe;
    int pending = 0;
    if (pmemo[pi].used && !memcmp(&pmemo[pi].st, &ms, sizeof ms)) {
        info = pmemo[pi].info;
        pipe = vk_pipeline_graphics_memo_acquire(info, NULL);
        if (!pipe) {
            pmemo[pi].used = 0;
            pipe = vk_pipeline_graphics_async(&ms, &info, &pending, 0);
            if (pending || !pipe || !info) return;
            pmemo[pi].p = pipe, pmemo[pi].info = info, pmemo[pi].used = 1;
        }
    } else {
        pipe = vk_pipeline_graphics_async(&ms, &info, &pending, 0);
        if (pending || !pipe || !info) {
            MO.building += pending != 0;
            return;
        }
        pmemo[pi].st = ms, pmemo[pi].p = pipe, pmemo[pi].info = info, pmemo[pi].used = 1;
    }
    plast = (int)pi;
    uint64_t t1 = kern_now_ns();
    if (t0) MO.ns_part[2] += t1 - tp, MO.n_part[2]++;
    if (t0) MO.ns_check -= t1 - t0;   // counted as recording below
    // into the frame's list, past the primary's binding caches (mo_desc); mo_emit records it
    MQ.d = mo_grow(MQ.d, &MQ.cap, MQ.n + 1, sizeof *MQ.d);
    MoDraw *q = &MQ.d[MQ.n];
    float par_in[4] = {(float)z->width, (float)z->height, jit[0], jit[1]};
    if (!MQ.par.buffer || memcmp(par_in, MQ.par_in, sizeof par_in)) {
        VkBuffer pbuf;
        VkDeviceSize poff;
        memcpy(scratch(ex, 16, &pbuf, &poff), par_in, sizeof par_in);
        MQ.par = (VkDescriptorBufferInfo){pbuf, poff, 16};
        memcpy(MQ.par_in, par_in, sizeof par_in);
    }
    memset(cx->mo_ovr, 0, sizeof cx->mo_ovr);
    for (int bk = 3; bk <= 16; bk++)   // last frame's block, or this frame's where none was found
        cx->mo_ovr[NVN_STAGE_VS][bk + 15] = bk == 4 ? cam : have >> bk & 1 ? prevb[bk] : ubo_info(ex, NVN_STAGE_VS, bk);
    cx->mo_ovr[NVN_STAGE_FS][3] = MQ.par;
    cx->mo_ovr_on = 1;
    int bound = mo_desc(ex, info, q);
    cx->mo_ovr_on = 0;
    if (vk_texture_deferred()) return;
    if (!bound) {
        MO.storage++;
        return;
    }
    q->pipe = pipe, q->info = info;
    if (!MQ.nst || memcmp(&MQ.st[MQ.nst - 1], &ms, sizeof ms)) {
        MQ.st = mo_grow(MQ.st, &MQ.cst, MQ.nst + 1, sizeof *MQ.st);
        MQ.st[MQ.nst++] = ms;
    }
    q->st = (uint32_t)MQ.nst - 1;
    q->v = draw_viewport(ex), q->sc = vk_exec_scissor(ex);
    q->bias[0] = ex->poly_offset.units, q->bias[1] = ex->poly_offset.clamp, q->bias[2] = ex->poly_offset.factor;
    q->vb = mo_vertex_buffers(ex);
    q->ib = ib, q->ib_off = ib_off;
    q->it = d->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    q->count = (uint32_t)d->count, q->instances = d->instances > 0 ? (uint32_t)d->instances : 1;
    q->base_vertex = d->base_vertex, q->base_instance = (uint32_t)d->base_instance;
    q->cam = ex->ubo[NVN_STAGE_VS][1].addr;
    MQ.n++;
    MO.draws++;
    for (int i = 0; i < 16; i++)   // the frame's draws per position banks and changed banks (vk_mvobj_frame_masks)
        if (!MF[i].n || (MF[i].mask == banks && MF[i].chg == (uint32_t)memo[mi].moving)) {
            MF[i].mask = banks, MF[i].chg = (uint32_t)memo[mi].moving, MF[i].n++;
            break;
        }
    if (t0) MO.ns_rec += kern_now_ns() - t1, MO.n_rec++;
}

int vk_mvobj_execute(VkExec *ex, uint64_t cam, VkImageView mv, VkImageView depth, VkFormat depth_fmt, uint32_t w,
                     uint32_t h) {
    static uint64_t frames;
    if (!frames && RT_V111)
        rt_log("vk_exec: first Ocarina scene using the legacy object-motion pass, collector %s",
               vk_mvprev_on() ? "active" : "inactive");
    if (++frames % 60 == 0)
        rt_log("vk_exec: per-object motion: %.2f ms a frame checking, %.2f ms listing (%.1f us a draw), %.2f ms recording",
               MO.ns_check / 1e6 / (frames ? frames : 1), MO.ns_rec / 1e6 / (frames ? frames : 1),
               MO.n_rec ? MO.ns_rec / 1e3 / MO.n_rec : 0.0, MO.ns_emit / 1e6 / (frames ? frames : 1));
    if (frames % 600 == 0) {
        char l[1400];
        int o = 0;
        for (int i = 0; i < 32 && MM[i].n && o < 1300; i++)
            o += snprintf(l + o, sizeof l - o, " %#x:%llu (u%d s%d t%d)", MM[i].mask, (unsigned long long)MM[i].n, MM[i].ubo,
                          MM[i].ssbo, MM[i].tex);
        if (o) rt_log("vk_exec: per-object motion position banks (bit n: cn) and draws:%s", l);
        o = 0;
        for (int i = 0; i < 14 && o < 1300; i++)
            if (MO.lk[i][0] + MO.lk[i][1] + MO.lk[i][2] + MO.lk[i][3])
                o += snprintf(l + o, sizeof l - o, " c%d %llu/%llu/%llu/%llu/%llu", i + 3, (unsigned long long)MO.lk[i][0],
                              (unsigned long long)MO.lk[i][1], (unsigned long long)MO.lk[i][2],
                              (unsigned long long)MO.lk[i][3], (unsigned long long)MO.lk[i][4]);
        if (o) rt_log("vk_exec: per-object motion last-frame lookups (none/self/side/nearer/refused):%s", l);
    }
    if (frames % 60 == 0 && MO.ran)
        rt_log("vk_exec: per-object motion recorded a frame: %.0f draws, %.0f pipeline binds, %.0f dynamic states, %.0f "
               "pushes of %.1f bindings, %.0f set binds, %.0f vertex buffer binds; sets written %.0f, reused %.0f",
               (double)MO.e_draws / MO.ran, (double)MO.e_pipe / MO.ran, (double)MO.e_dyn / MO.ran, (double)MO.e_push / MO.ran,
               MO.e_push ? (double)MO.e_pushw / MO.e_push : 0.0, (double)MO.e_sets / MO.ran, (double)MO.e_vb / MO.ran,
               (double)MO.e_setw / MO.ran, (double)MO.e_setreuse / MO.ran);
    if (frames % 60 == 0)
        rt_log("vk_exec: per-object motion checks: filter %.2f ms (%.0f a frame), data %.2f ms (%.0f), variant and "
               "pipeline %.2f ms (%.0f); %.0f objects looked up; still draws %.2f ms", MO.ns_part[0] / 1e6 / frames,
               (double)MO.n_part[0] / frames,
               MO.ns_part[1] / 1e6 / frames, (double)MO.n_part[1] / frames, MO.ns_part[2] / 1e6 / frames,
               (double)MO.n_part[2] / frames, (double)MO.misses / frames, MO.ns_still / 1e6 / frames);
    if (frames % 60 == 0 && MO.ncyc)
        rt_log("vk_exec: per-object motion lookups: %llu cycles finding last frame's, %llu the copies, %llu comparing, "
               "a lookup; %llu bytes a lookup", (unsigned long long)(MO.cyc[0] / MO.ncyc),
               (unsigned long long)(MO.cyc[1] / MO.ncyc), (unsigned long long)(MO.cyc[2] / MO.ncyc),
               (unsigned long long)(MO.big / MO.ncyc));
    if (frames % 60 == 0)
        rt_log("vk_exec: per-object motion: %llu draws read place or bones, %llu of them still, %llu drawn again, %llu without last frame's data, %llu "
               "waiting for a shader or pipeline; %llu frames ran, %llu dropped (no data: camera %llu, bones %llu, place %llu, "
               "bones copy %llu, place copy %llu; uniform alignment %llu; variant without its output %llu, with storage %llu, "
               "no fragment shader %llu; another camera %llu)",
               (unsigned long long)MO.cand, (unsigned long long)MO.still, (unsigned long long)MO.draws, (unsigned long long)MO.nodata,
               (unsigned long long)MO.building,
               (unsigned long long)MO.ran, (unsigned long long)MO.dropped, (unsigned long long)MO.why[0],
               (unsigned long long)MO.why[1], (unsigned long long)MO.why[2], (unsigned long long)MO.why[3],
               (unsigned long long)MO.why[4], (unsigned long long)LIM.ubo_align, (unsigned long long)MO.no_out,
               (unsigned long long)MO.storage, (unsigned long long)MO.no_fs, (unsigned long long)MO.other_cam);
    if (!MQ.n) return 0;
    static int exec = -1;
    if (exec < 0) exec = rt_knob("MVOBJ_EXEC", "1");   // NX2NAVI_MVOBJ_EXEC=0: listed, never recorded (test)
    if (!exec) {
        mo_drop();
        return 0;
    }
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (MQ.frame != frame || MQ.fence != ex->fence || MQ.depth_fmt != depth_fmt) {
        mo_drop();
        return 0;
    }
    int fo = 0;
    for (int i = 0; i < 16 && MF[i].n && fo < (int)sizeof fm_last - 40; i++)
        fo += snprintf(fm_last + fo, sizeof fm_last - fo, " %#x/%#x:%u", MF[i].mask, MF[i].chg, MF[i].n);
    if (!fo) fm_last[0] = 0;
    // only draws with the scene camera block (vk_dlaa.c mv_pass's): last frame's camera they get is that block's, and
    // a draw of another view would move by the difference between the two views
    int kept = 0;
    for (int i = 0; i < MQ.n; i++)
        if (MQ.d[i].cam == cam) MQ.d[kept++] = MQ.d[i];
        else MO.other_cam++;
    MQ.n = kept;
    if (!MQ.n) {
        mo_drop();
        return 0;
    }
    uint64_t t0 = kern_now_ns();
    VkCommandBuffer cb = ex->cb;
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = mv,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingAttachmentInfo da = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = depth,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca, .pDepthAttachment = &da};
    vkCmdBeginRendering(cb, &ri);   // through the recorder (vk_rec.h), in order with the draws and the end
    mo_emit(cb);
    vkCmdEndRendering(cb);
    // the draws left their pipeline, descriptors, buffers and dynamic state bound: the next game draw sets everything
    vk_exec_draw_new_cb();
    ex->dirty = VK_EXEC_DIRTY_ALL;
    ex->recorded += MQ.n;
    MQ.n = MQ.nst = MQ.nvb = 0, MQ.ndesc = 0, MQ.frame = 0;
    MO.ran++;
    MO.ns_emit += kern_now_ns() - t0;
    return 1;
}

// NVN2 mesh draws (DrawMeshTasks): count task workgroups, or mesh workgroups for a program without a task stage, through
// VK_EXT_mesh_shader. The stages are the translator's TaskEXT / MeshEXT modules (tools/xlate/MeshSpirv.cs).
// The lazy lookups below store the pointer before the flag that says it was looked up: the chunks of a parallel
// group draw meshes at once, and one that saw the flag first went on with no pointer and skipped its draws.
static PFN_vkCmdDrawMeshTasksEXT draw_mesh_fn(void) {
    static PFN_vkCmdDrawMeshTasksEXT fn;
    static int looked;
    if (!__atomic_load_n(&looked, __ATOMIC_ACQUIRE)) {
        if (vk_ctx()->has_mesh_shader) fn = (PFN_vkCmdDrawMeshTasksEXT)vk_dpa(vk_ctx()->device, "vkCmdDrawMeshTasksEXT");
        __atomic_store_n(&looked, 1, __ATOMIC_RELEASE);
    }
    return fn;
}

static PFN_vkCmdDrawMeshTasksIndirectEXT draw_mesh_ind_fn(void) {
    static PFN_vkCmdDrawMeshTasksIndirectEXT fn;
    static int looked;
    if (!__atomic_load_n(&looked, __ATOMIC_ACQUIRE)) {
        if (vk_ctx()->has_mesh_shader)
            fn = (PFN_vkCmdDrawMeshTasksIndirectEXT)vk_dpa(vk_ctx()->device, "vkCmdDrawMeshTasksIndirectEXT");
        __atomic_store_n(&looked, 1, __ATOMIC_RELEASE);
    }
    return fn;
}

// NX2NAVI_FOLIAGE_SHADOW_VRS (0 to 3, default 2): the foliage's mesh draws in the shadow cascades from this one on shade one
// fragment per 2x2 pixels; 3 turns it off. A leaf's alpha test then runs a quarter as often, and the far cascade's texels
// are metres across the forest floor, where the coarser cut-out does not show. A mesh pipeline has the rate as dynamic
// state, so every mesh draw sets it.
static void mesh_shading_rate(VkExec *ex) {
    static PFN_vkCmdSetFragmentShadingRateKHR fn;
    static int looked, from;
    if (!__atomic_load_n(&looked, __ATOMIC_ACQUIRE)) {   // as draw_mesh_fn: the pointer before the flag
        const char *e = cfg_get("NX2NAVI_FOLIAGE_SHADOW_VRS");
        from = e && *e ? atoi(e) : 2;
        if (vk_ctx()->has_vrs)
            fn = (PFN_vkCmdSetFragmentShadingRateKHR)vkGetDeviceProcAddr(vk_ctx()->device, "vkCmdSetFragmentShadingRateKHR");
        __atomic_store_n(&looked, 1, __ATOMIC_RELEASE);
    }
    if (!fn) return;
    rec_shading_rate(fn, ex->cb, !ex->color[0].image && ex->depth.image && (int)ex->depth.base_layer >= from ? 2 : 1);
    ex->recorded++;
}

// ---- mesh fallback: a mesh draw on a device without VK_EXT_mesh_shader (mesh_fallback, vk_device.c), or on any
// device with mesh_fallback = 1. The program's task and mesh stages run as compute dispatches that write the
// fallback's buffers, and an ordinary draw reads them (mesh_fb.c makes the modules, vk_mesh_fb.c holds the buffers):
//   the draw's record        its workgroup count, copied on the GPU when the game's own record holds it
//   [task dispatch           the task module, with the task stage's bindings
//    scan                    lists the mesh workgroups the tasks started and counts them into the record]
//   mesh dispatch            the mesh module, with the mesh stage's bindings
//   draw                     one instance per mesh workgroup, with the generated vertex stage and the program's
//                            fragment stage, the instance count from the record
// Every step reads what the one before wrote, so a full barrier stands between them, and the dispatches cannot be
// recorded inside a pass: each such draw ends the open pass, and the next draw begins it again. The buffers are
// reused by every draw (vk_mesh_fb.c), which the barrier before a draw's first dispatch makes safe: the previous
// draw's vertex stage has read them by then.
//
// The modules of a program are made once, on a thread of their own, with their compute pipelines (a mesh program of
// the game is up to 900,000 SPIR-V words, and its pipeline compiles for as long as the mesh pipeline it replaces):
// until they are ready the program's draws are skipped, like draws whose pipeline is being built. Without background
// pipeline builds (the probes) they are made at the draw.
typedef struct MfbCs {
    const GfxShader *ms, *ts;              // the key: the translated mesh and task shaders (ts NULL: none)
    MeshFbInfo mi, ti;
    volatile int32_t state;                // 0 queued or being made, 1 ready, -1 failed
    const GfxShader *cs_mesh, *cs_task;    // the compute modules (gfx_shader_own)
    struct MfbCs *next;                    // the worker's queue
} MfbCs;
typedef struct { const GfxShader *ms; uint32_t mask; uint8_t type[32]; const GfxShader *vs; } MfbVs;
#define MFB_TAB 4096
static MfbCs *mfb_cs_tab[MFB_TAB];
static MfbVs mfb_vs_tab[MFB_TAB];
static struct {
    PlatMutex lock;
    PlatCond wake;
    int threads, busy;                     // workers started, workers making a program now
    MfbCs *head, *tail;
    uint64_t made, failed, pending_skips;
    uint64_t first_ms, drained;            // the first program's queueing; the queue has emptied once (logged)
} MFB = {.lock = PLAT_MUTEX_INIT};

static uint32_t mfb_binding_base(const GfxShader *s) {   // one past the highest binding the module declares
    uint64_t n;
    const uint32_t *w = gfx_shader_spirv(s, &n);
    uint32_t top = 0;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len) break;
        if (op == 71 && len == 4 && w[i + 2] == 33 && w[i + 3] > top) top = w[i + 3];   // OpDecorate Binding
        i += len;
    }
    return top + 1;
}

// The compute module of stage (6 task, 7 mesh) of e, as a shader of the runtime's own with the stage's resources and
// the fallback's buffers.
static const GfxShader *mfb_module(const MfbCs *e, int stage, char *err, size_t cap) {
    const GfxShader *src = stage == 6 ? e->ts : e->ms;
    uint64_t n, on = 0;
    const uint32_t *w = gfx_shader_spirv(src, &n);
    uint32_t base = mfb_binding_base(src);
    uint32_t *out = stage == 6 ? meshfb_task_cs(w, n, &e->ti, base, &on, err, cap)
                               : meshfb_mesh_cs(w, n, &e->mi, base, e->ti.payload_bytes / 4, &on, err, cap);
    if (!out) return NULL;
    static const int task_slots[1] = {MESHFB_CB_TASK}, mesh_slots[3] = {MESHFB_CB_TASK, MESHFB_CB_MESH, MESHFB_CB_LIST};
    char *res = stage == 6 ? meshfb_res_json(gfx_shader_res_json(src), base, task_slots, 1)
              : e->mi.has_task ? meshfb_res_json(gfx_shader_res_json(src), base, mesh_slots, 3)
                               : meshfb_res_json(gfx_shader_res_json(src), base + 1, mesh_slots + 1, 1);
    const GfxShader *s = res ? gfx_shader_own(out, on, res) : NULL;
    if (!s) snprintf(err, cap, "the converted module or its reflection is malformed");
    free(out), free(res);
    return s;
}

static void mfb_make(MfbCs *e) {
    char err[200] = "";
    const VkPipeInfo *info;
    int ok = (e->cs_mesh = mfb_module(e, 7, err, sizeof err)) != NULL;
    if (ok && e->ts) ok = (e->cs_task = mfb_module(e, 6, err, sizeof err)) != NULL;
    VkPipelineUse *compute_use = NULL;
    if (ok && !vk_pipeline_compute_acquire(e->cs_mesh, &info, &compute_use))
        ok = 0, snprintf(err, sizeof err, "the mesh stage's compute pipeline failed");
    vk_pipeline_use_release(&compute_use);
    if (ok && e->ts && !vk_pipeline_compute_acquire(e->cs_task, &info, &compute_use))
        ok = 0, snprintf(err, sizeof err, "the task stage's compute pipeline failed");
    vk_pipeline_use_release(&compute_use);
    plat_mutex_lock(&MFB.lock);
    uint64_t nth = ok ? ++MFB.made : ++MFB.failed;
    plat_mutex_unlock(&MFB.lock);
    if (!ok && (nth <= 8 || !(nth & (nth - 1))))
        rt_log("vk: mesh fallback: a program's modules could not be made (%s): its draws are skipped (%llu such programs)", err,
               (unsigned long long)nth);
    __atomic_store_n(&e->state, ok ? 1 : -1, __ATOMIC_RELEASE);
}

// The programs queued at their first draws are made by NX2NAVI_MESH_FALLBACK_WORKERS threads (auto: one for each 4
// logical processors, 1 to 4). A place's mesh programs all arrive in its first frames and each one's draws are left
// out until its compute pipelines are built (up to seconds each on some drivers), so with one thread the foliage of a
// first visit filled in one program at a time. The first time the queue empties the log says how long it took.
static int mfb_worker_count(void) {
    const char *v = cfg_value("NX2NAVI_MESH_FALLBACK_WORKERS");
    int n = strcmp(v, "auto") ? atoi(v) : (int)plat_cpu_usable() / 4;
    return n < 1 ? 1 : n > 4 ? 4 : n;
}

static void mfb_worker(void *arg) {
    (void)arg;
    plat_thread_priority(PLAT_PRIO_BELOW_NORMAL);   // as the pipeline workers' optimised builds: the game's threads go first
    for (;;) {
        plat_mutex_lock(&MFB.lock);
        while (!MFB.head) plat_cond_wait(&MFB.wake, &MFB.lock);
        MfbCs *e = MFB.head;
        if (!(MFB.head = e->next)) MFB.tail = NULL;
        MFB.busy++;
        plat_mutex_unlock(&MFB.lock);
        mfb_make(e);
        plat_mutex_lock(&MFB.lock);
        if (!--MFB.busy && !MFB.head && !MFB.drained++)
            rt_log("vk: mesh fallback: %llu programs made (%llu refused) on %d threads, the queue empty %llu ms after the "
                   "first program was queued (NX2NAVI_MESH_FALLBACK_WORKERS)", (unsigned long long)MFB.made,
                   (unsigned long long)MFB.failed, MFB.threads, (unsigned long long)(plat_now_ms() - MFB.first_ms));
        plat_mutex_unlock(&MFB.lock);
    }
}

// The entry of (ms, ts), made and queued at its first draw; NULL (logged) when the program's layout is not carried.
static MfbCs *mfb_cs_get(VkExec *ex, const GfxShader *ms, const GfxShader *ts) {
    uint32_t i = (uint32_t)((((uintptr_t)ms >> 4) * 0x9e3779b1u) ^ (((uintptr_t)ts >> 4) * 0x85ebca6bu)) & (MFB_TAB - 1);
    for (uint32_t k = 0; k < MFB_TAB; k++, i = (i + 1) & (MFB_TAB - 1)) {
        MfbCs *e = mfb_cs_tab[i];
        if (e && (e->ms != ms || e->ts != ts)) continue;
        if (e) return e;
        const uint8_t *ctl, *code;
        uint32_t len;
        char err[160] = "";
        e = calloc(1, sizeof *e);
        if (!e) rt_fatal("vk: out of memory");
        e->ms = ms, e->ts = ts, e->state = -1;
        mfb_cs_tab[i] = e;   // a program that is refused is not looked at again
        int ok = find_stage_scan(ex->prog, NVN_STAGE_MESH, &ctl, &code, &len) && len >= 0x80 &&
                 meshfb_info(ctl, code, 7, &e->mi, err, sizeof err);
        if (ok && ts) ok = find_stage_scan(ex->prog, NVN_STAGE_TASK, &ctl, &code, &len) && meshfb_info(ctl, code, 6, &e->ti, err, sizeof err);
        if (ok && e->mi.has_task != (ts != NULL)) ok = 0, snprintf(err, sizeof err, "the mesh stage %s a task stage and the program has %s",
                                                                   e->mi.has_task ? "expects" : "does not expect", ts ? "one" : "none");
        if (!ok) {
            warn_once(W_MESH, "mesh fallback: a program is not carried (%s): its draws are skipped", *err ? err : "no stage data");
            return e;
        }
        e->state = 0;
        if (!vk_pipeline_async_on()) {
            mfb_make(e);
            return e;
        }
        plat_mutex_lock(&MFB.lock);
        if (!MFB.threads) {
            plat_cond_init(&MFB.wake);
            MFB.first_ms = plat_now_ms();
            for (int w = mfb_worker_count(); w > 0; w--) {
                PlatThread *t = plat_thread_new(mfb_worker, NULL, "mesh fallback");
                if (t) plat_thread_detach(t), MFB.threads++;
            }
            if (!MFB.threads) rt_fatal("vk: mesh fallback: cannot start a worker thread");
        }
        if (MFB.tail) MFB.tail->next = e;
        else MFB.head = e;
        MFB.tail = e;
        plat_cond_signal(&MFB.wake);
        plat_mutex_unlock(&MFB.lock);
        return e;
    }
    rt_fatal("vk: mesh fallback: more than %d task and mesh program pairs", MFB_TAB);
}

// The vertex stage that draws e's mesh buffer slots for fragment shader fs: an output for every input fs reads, in
// its type.
static const GfxShader *mfb_vs_get(const MfbCs *e, const GfxShader *fs) {
    GfxShaderIo fin[32];
    uint8_t type[32] = {0};
    uint32_t mask = fs ? gfx_shader_inputs(fs, fin) : 0;
    for (int g = 0; g < 32; g++)
        if (mask >> g & 1) type[g] = fin[g].type;
    uint32_t i = (uint32_t)((((uintptr_t)e->ms >> 4) * 0x9e3779b1u) ^ (mask * 0x85ebca6bu)) & (MFB_TAB - 1);
    for (uint32_t k = 0; k < MFB_TAB; k++, i = (i + 1) & (MFB_TAB - 1)) {
        MfbVs *v = &mfb_vs_tab[i];
        if (v->ms && (v->ms != e->ms || v->mask != mask || memcmp(v->type, type, 32))) continue;
        if (v->ms) return v->vs;
        static const char res[] = "{\"key\":\"meshfb\",\"stage\":\"vs\",\"notes\":[],\"cbufs\":[],\"sbufs\":[{\"binding\": 1, "
                                  "\"slot\": -1, \"cb_slot\": 66, \"cb_offset\": 0, \"flags\": 0}],\"textures\":[],\"images\":[]}";
        _Static_assert(MESHFB_CB_MESH == 66, "the vertex stage's reflection names the mesh buffer");
        uint64_t n = 0;
        uint32_t *w = meshfb_vs(&e->mi, mask, type, &n);
        v->ms = e->ms, v->mask = mask, memcpy(v->type, type, 32);
        v->vs = w ? gfx_shader_own(w, n, res) : NULL;
        free(w);
        if (!v->vs) warn_once(W_MESH, "mesh fallback: a vertex stage could not be made: its draws are skipped");
        return v->vs;
    }
    rt_fatal("vk: mesh fallback: more than %d vertex stages", MFB_TAB);
}

// One of the draw's compute dispatches: module cs with the bindings of NVN stage `stage`, its group counts read from
// the record at `at`. 0 when its pipeline is not there.
static int mfb_dispatch(VkExec *ex, const GfxShader *cs, int stage, VkBuffer rec, VkDeviceSize at) {
    const VkPipeInfo *info = NULL;
    VkPipelineUse *compute_use __attribute__((cleanup(vk_pipeline_use_release))) = NULL;
    VkPipeline p = RWT_CALL(RWT_STAGE_PIPELINE, ROUTE_CALL(ROUTE_PIPELINE, vk_pipeline_compute_acquire(cs, &info, &compute_use)));
    if (!p || !info || (info->pool && !pool_on())) return 0;
    if (!flat3d_preflight(ex, &cs, &stage, 1)) return 0;
    pipeline_recording_use(ex, compute_use);
    bind_pipeline(ex, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    ex->dc->mfb_stage = stage;
    bind_resources(ex, info, 0, NULL);
    ex->dc->mfb_stage = 0;
    if (vk_texture_deferred()) return 0;
    VkPassMark *m = dispatch_mark(ex, cs, 0, 0, 0);
    vkCmdDispatchIndirect(ex->cb, rec, at);
    storage_images_written(ex, 0);
    vk_pass_mark_end(ex->cb, m);
    ex->recorded++;
    return 1;
}

// A mesh draw of `count` workgroups, or of the count in the game's record at ind (4 bytes, GPU-written).
static void mfb_draw(VkExec *ex, uint32_t count, const VkMemSpan *ind) {
    DrawCtx *const cx = ex->dc;
    if (ex->render_disabled) {
        vk_cond_draws_skip += ex->has_render_cond;
        draw_skipped(ex, 1, SK_DISABLED);
        return;
    }
    if (!ex->prog) { draw_skipped(ex, 1, SK_NO_PROGRAM); return; }
    cb_res(ex);
    dummies_init();
    int has_ms, has_ts, has_fs, w_ms = 0, w_ts = 0, w_fs = 0;
    const GfxShader *ms = shader_for(ex, NVN_STAGE_MESH, &has_ms, &w_ms, 0);
    const GfxShader *ts = shader_for(ex, NVN_STAGE_TASK, &has_ts, &w_ts, 0);
    const GfxShader *fs = shader_for(ex, NVN_STAGE_FS, &has_fs, &w_fs, 0);
    if (vk_texture_deferred()) return;
    if (!has_ms) { draw_skipped(ex, 1, SK_NO_VERTEX_STAGE); return; }
    if (w_ms || w_ts || w_fs) {
        vk_exec_ahead(ex);
        perf_count(PERF_CNT_SHADER_SKIP);
        draw_skipped(ex, 1, SK_SHADER_PENDING);
        return;
    }
    if (!ms || (has_ts && !ts) || (has_fs && !fs)) { draw_skipped(ex, 1, SK_SHADER_FAILED); return; }
    MfbCs *c = mfb_cs_get(ex, ms, ts);
    int state = __atomic_load_n(&c->state, __ATOMIC_ACQUIRE);
    if (!state && !vk_exec_targets_recent(ex, pipe_skip_mode() >= 1)) {
        // a target the game does not render every frame: the draw may not come again, so it waits for its modules
        // from the frame's wait pool, as such a draw waits for a pipeline (prepare_draw_ex)
        uint64_t *pool = frame_wait(), t0 = kern_now_ns();
        while (!state && pool_ms(pool, t0)) plat_sleep_ms(1), state = __atomic_load_n(&c->state, __ATOMIC_ACQUIRE);
        pool_charge(pool, t0);
    }
    if (!state) { MFB.pending_skips++; draw_skipped(ex, 1, SK_PIPE_PENDING); return; }
    const GfxShader *vs = state > 0 ? mfb_vs_get(c, fs) : NULL;
    if (!vs || !vk_meshfb_init()) { draw_skipped(ex, 1, SK_PIPE_FAILED); return; }
    uint32_t verts = c->mi.maxp * c->mi.ipp, slot_words = meshfb_slot_words(&c->mi);
    uint32_t most = vk_ctx()->props.limits.maxComputeWorkGroupCount[0];
    if (count > most) count = most;   // a count the GPU wrote is not looked at here: the dispatch reads it as it is
    VkBuffer rec;
    int cmds;
    vk_exec_barrier(ex);   // ends the pass; the culling's record and the last draw's reads come before what follows
    VkDeviceSize at = vk_meshfb_record(ex->cb, ind ? ind->buffer : VK_NULL_HANDLE, ind ? ind->offset : 0, count, ts != NULL,
                                       verts, slot_words, &rec, &cmds);
    ex->recorded += (uint32_t)cmds;
    vk_exec_barrier(ex);
    if (ts) {
        if (!mfb_dispatch(ex, c->cs_task, NVN_STAGE_TASK, rec, at)) { draw_skipped(ex, 1, SK_PIPE_FAILED); return; }
        vk_exec_barrier(ex);
        vk_meshfb_scan(ex->cb, at, c->ti.payload_bytes / 4, c->ti.threads, slot_words, verts);
        compute_bindings_disturbed(cx);   // the scan bound its own
        ex->recorded += 4;
        vk_exec_barrier(ex);
    }
    if (!mfb_dispatch(ex, c->cs_mesh, NVN_STAGE_MESH, rec, at + 16)) { draw_skipped(ex, 1, SK_PIPE_FAILED); return; }
    vk_exec_barrier(ex);
    vk_meshfb_note(ex->cb, at);
    ex->recorded++;
    vk_exec_barrier(ex);
    cx->c0_binst = 0;
    cx->mfb_cur_vs = vs;
    int prim = c->mi.ipp == 1 ? NVN_DRAW_PRIMITIVE_POINTS : c->mi.ipp == 2 ? NVN_DRAW_PRIMITIVE_LINES : NVN_DRAW_PRIMITIVE_TRIANGLES;
    if (!prepare_draw_ex(ex, prim, 0x7fffffff, 0, 2, 0)) return;
    vk_exec_frame.draws++;
    cpu_sample_before_draw(ex);
    vkCmdDrawIndirect(ex->cb, rec, at + 32, 1, sizeof(VkDrawIndirectCommand));
    named_table_issued(ex);
    sampler_publication_issued(ex);
    sampler_pool_observer_issued(ex); pool_domain_issued(ex);
    cpu_sample_draw_issued(ex); regular_buffer_issued(ex); inline_uniform_issued(ex);
    storage_images_written(ex, 0);
    ex->recorded++;
}

static void op_draw_mesh(VkExec *ex, const p_draw_mesh *d) {
    static int on = -1;
    if (on < 0) on = rt_knob("MESH", "1");   // NX2NAVI_MESH=0: mesh draws are skipped (diagnosis)
    if (!d->count || !on) return;
    if (vk_ctx()->mesh_fallback) {
        if (d->first) warn_once(W_MESH, "a mesh draw from workgroup %u: drawn from workgroup 0", d->first);
        mfb_draw(ex, d->count, NULL);
        return;
    }
    PFN_vkCmdDrawMeshTasksEXT fn = draw_mesh_fn();
    if (!fn) return warn_once(W_MESH, "mesh draws need VK_EXT_mesh_shader: skipped");
    ex->dc->c0_binst = 0;
    if (!prepare_draw_ex(ex, NVN_DRAW_PRIMITIVE_TRIANGLES, 0x7fffffff, 0, 1, 1)) return;
    ROUTE_STAGE(route_issue, ROUTE_ISSUE);
    if (d->first) warn_once(W_MESH, "a mesh draw from workgroup %u: drawn from workgroup 0", d->first);
    vk_exec_frame.draws++;
    static uint32_t n_logged;
    if (n_logged < 8 && knob_log_mesh()) {
        n_logged++;
        rt_log("vk: mesh draw: %u workgroups, program %llu", d->count, (unsigned long long)ex->prog->serial);
    }
    mesh_shading_rate(ex);
    int q = vk_dump_armed ? vk_dump_mesh_begin(ex) : -1;
    cpu_sample_before_draw(ex);
    rec_draw_mesh(fn, ex->cb, d->count, 1, 1);
    named_table_issued(ex);
    sampler_publication_issued(ex);
    sampler_pool_observer_issued(ex); pool_domain_issued(ex);
    cpu_sample_draw_issued(ex); regular_buffer_issued(ex); inline_uniform_issued(ex);
    finish_storage_writes(ex, 0, 1);
    ex->recorded++;
    vk_dump_mesh_end(ex, q);
}

// The record NVN's DrawMeshTasksIndirect reads is {count, first} (as NV_mesh_shader's), and Vulkan's {x, y, z}: read as
// it is, y = first (0) drew nothing. Each draw gets an entry of this ring, {count, 1, 1}: y and z filled with 1 and x
// copied from the game's record on the GPU, between the pass's end and the draw (the record is written by the culling
// compute earlier in the frame and never comes back to guest memory). `first` is not applied: the game leaves it 0.
// MESH_RING entries outlast the frames in flight: an entry is rewritten only after a barrier behind its last draw.
enum { MESH_RING = 4096 };
static VkBuffer mesh_ring;
static VmaAllocation mesh_ring_alloc;
static uint32_t mesh_ring_next;

// NX2NAVI_GPU_PASSES: the workgroup counts of the indirect mesh draws of the timed frames, copied to host memory.
int vk_gpu_passes_capturing(void);
enum { MESH_COUNTS = 4096 };
static VkBuffer mesh_count_buf;
static VmaAllocation mesh_count_alloc;
static uint32_t *mesh_count_map, mesh_count_n, mesh_count_was;

static void mesh_ring_release(VkCtx *c) {   // vk_exec_draw_shutdown: a probe ends with the device idle
    if (mesh_ring) vmaDestroyBuffer(c->vma, mesh_ring, mesh_ring_alloc);
    if (mesh_count_buf) vmaDestroyBuffer(c->vma, mesh_count_buf, mesh_count_alloc);
    mesh_ring = mesh_count_buf = VK_NULL_HANDLE, mesh_count_map = NULL;
}
uint32_t vk_exec_mesh_counts(const uint32_t **out) {
    *out = mesh_count_map;
    return mesh_count_map ? mesh_count_n : 0;
}
static void mesh_count_note(VkExec *ex, const VkMemSpan *src) {
    uint32_t cap = (uint32_t)vk_gpu_passes_capturing();
    if (!cap) { mesh_count_was = 0; return; }
    if (!mesh_count_was) mesh_count_was = 1, mesh_count_n = 0;
    if (!mesh_count_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4ull * MESH_COUNTS,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        if (vmaCreateBuffer(vk_ctx()->vma, &bi, &ai, &mesh_count_buf, &mesh_count_alloc, &info) != VK_SUCCESS) return;
        mesh_count_map = info.pMappedData;
    }
    if (mesh_count_n >= MESH_COUNTS) return;
    VkBufferCopy cp = {src->offset, 4ull * mesh_count_n++, 4};
    vkCmdCopyBuffer(ex->cb, src->buffer, mesh_count_buf, 1, &cp);
    ex->recorded++;
}

// NX2NAVI_MESH_AHEAD (default 1; 0 = each draw by itself, "ab" switches with the A/B blocks): the copy of a record
// cannot be recorded inside a pass, so every indirect mesh draw ended its pass, and a pass that draws its meshes one
// after another was cut into as many pieces (a village: 45 of them a frame, each with a gap of its own on the GPU).
// The first such draw of a run now fills the entries of the ones that follow it as well, with nothing but state,
// draws and counter reports between them (vk_exec.c op_linear, vk_exec_mesh_run): those draws then find their entry
// and stay in the pass. The culling compute that writes the records cannot run inside that run, and an entry is taken
// only by the draw it was filled for, at the same record address, while no other op was replayed since
// (vk_exec_brk). In the village 42 of the 45 draws a frame are served that way: 3 gaps with these copies a frame
// where there were 41 (0.04 ms of GPU time for 0.22), and about 40 passes fewer to begin and end.
// The entries filled ahead are the draw context's (DrawCtx.ma): a chunk of a parallel group (vk_exec.c) fills them for
// the draws that follow its own (vk_exec_mesh_run reads on from the op it records), and an entry it filled for a draw
// another chunk records is left unused.
enum { MESH_AHEAD = 64 };
_Static_assert(MESH_AHEAD == sizeof dc_main.ma / sizeof dc_main.ma[0], "DrawCtx.ma holds MESH_AHEAD entries");
static uint64_t mesh_ahead_taken, mesh_ahead_own;   // since the start: draws served by an entry filled ahead; the others

// The ring, made before the chunks of a group record (vk_exec_draw_group_begin) or at the first indirect mesh draw.
static int mesh_ring_make(void) {
    if (mesh_ring) return 1;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 12ull * MESH_RING,
                             .usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkBuffer b;
    if (vmaCreateBuffer(vk_ctx()->vma, &bi, &ai, &b, &mesh_ring_alloc, NULL) != VK_SUCCESS) return 0;
    __atomic_store_n(&mesh_ring, b, __ATOMIC_RELEASE);
    return 1;
}

static int mesh_ahead_on(void) {
    static int mode = -1;
    if (mode < 0) mode = rt_knob("MESH_AHEAD", "1");
    return RT_KNOB_ON(mode);
}

static int mesh_ring_entry(VkExec *ex, const p_draw_mesh_ind *d, const VkMemSpan *src, VkDeviceSize *at) {
    DrawCtx *const cx = ex->dc;
    if ((rt_trace & RT_TRACE_PERF) && (mesh_ahead_taken + mesh_ahead_own) % 20000 == 19999) {
        char stops[160];
        vk_exec_mesh_run_stops(stops, sizeof stops);
        rt_log("perf: indirect mesh draws: %llu so far, %llu of them with their record filled ahead by an earlier draw of "
               "their pass; the runs ended: %s", (unsigned long long)(mesh_ahead_taken + mesh_ahead_own + 1),
               (unsigned long long)mesh_ahead_taken, stops);
    }
    if (cx->ma_i < cx->ma_n) {
        if (cx->ma[cx->ma_i].d == d && cx->ma[cx->ma_i].ind == d->ind && cx->ma_brk == vk_exec_brk_now()) {
            *at = cx->ma[cx->ma_i++].at;
            __atomic_add_fetch(&mesh_ahead_taken, 1, __ATOMIC_RELAXED);
            return 1;
        }
        cx->ma_n = cx->ma_i = 0;   // the walk went another way: the entries left are never drawn from
    }
    __atomic_add_fetch(&mesh_ahead_own, 1, __ATOMIC_RELAXED);
    if (!__atomic_load_n(&mesh_ring, __ATOMIC_ACQUIRE) && (vk_exec_in_chunk() || !mesh_ring_make())) return 0;
    *at = 12ull * (__atomic_fetch_add(&mesh_ring_next, 1, __ATOMIC_RELAXED) % MESH_RING);
    vk_exec_barrier(ex);   // ends the pass (the next draw opens it again) and orders the culling's writes before the copy
    vk_gpu_gap_note(VK_GAP_MESH_RING, 12);
    vkCmdFillBuffer(ex->cb, mesh_ring, *at + 4, 8, 1);
    VkBufferCopy cp = {src->offset, *at, 4};
    vkCmdCopyBuffer(ex->cb, src->buffer, mesh_ring, 1, &cp);
    mesh_count_note(ex, src);
    cx->ma_n = cx->ma_i = 0;
    if (mesh_ahead_on()) {
        const void *run[MESH_AHEAD];
        int n = vk_exec_mesh_run(d, run, MESH_AHEAD);
        for (int i = 0; i < n; i++) {
            const p_draw_mesh_ind *f = run[i];
            VkMemSpan ip;
            if (!vk_mem_resolve(f->ind, 12, &ip) || ip.offset % 4) break;   // that draw reports it when the walk gets there
            VK_MEM_USE(ip);
            VkDeviceSize fa = 12ull * (__atomic_fetch_add(&mesh_ring_next, 1, __ATOMIC_RELAXED) % MESH_RING);
            vk_gpu_gap_note(VK_GAP_MESH_RING, 12);
            vkCmdFillBuffer(ex->cb, mesh_ring, fa + 4, 8, 1);
            VkBufferCopy fc = {ip.offset, fa, 4};
            vkCmdCopyBuffer(ex->cb, ip.buffer, mesh_ring, 1, &fc);
            mesh_count_note(ex, &ip);
            ex->recorded += 2;
            cx->ma[cx->ma_n].d = f, cx->ma[cx->ma_n].ind = f->ind, cx->ma[cx->ma_n].at = fa;
            cx->ma_n++;
        }
        cx->ma_brk = vk_exec_brk_now();
    }
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                           .dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(ex->cb, &di);
    ex->recorded += 3;
    return 1;
}

static int mesh_argument_trace(int ahead) {
    static int enabled;
    int current = __atomic_load_n(&enabled, __ATOMIC_RELAXED);
    if (!current) {
        current = rt_knob("MESH_ARG_TRACE", "0") ? 2 : 1;
        __atomic_store_n(&enabled, current, __ATOMIC_RELAXED);
    }
    static unsigned hits[2][2];
    return current == 2 && __atomic_fetch_add(&hits[frame_step_world_us() >= 0][ahead], 1, __ATOMIC_RELAXED) < 16;
}

#include "mesh_argument_draw.inc"

// DrawMeshTasksIndirect: one draw from its ring entry (mesh_ring_entry); x2-x4 of the call vary like leftovers, so they
// are not read as a count or stride.
static void op_draw_mesh_ind(VkExec *ex, const p_draw_mesh_ind *d) {
    PFN_vkCmdDrawMeshTasksIndirectEXT fn = draw_mesh_ind_fn();
    int fallback = vk_ctx()->mesh_fallback;
    if (!fn && !fallback) return warn_once(W_MESH, "mesh draws need VK_EXT_mesh_shader: skipped");
    static int on = -1;
    if (on < 0) on = rt_knob("MESH", "1");
    if (!on) return;
    MeshArgumentRead *argument = fallback ? NULL : mesh_argument_original(ex, d);
    if (vk_device_is_lost()) return;
    VkMemSpan ip;
    if (argument) ip = argument->selected;
    else {
        if (!vk_mem_resolve(d->ind, 12, &ip) || ip.offset % 4)
            return warn_once(W_INDIRECT, "indirect mesh draw arguments at %#llx are not backed or not aligned: skipped",
                             (unsigned long long)d->ind);
        VK_MEM_USE(ip);
    }
    ex->dc->c0_binst = 0;
    if (fallback) {
        mfb_draw(ex, 0, &ip);
        vk_mem_count(ip.cls, VK_MUSE_IND, 4);
        VK_MEM_BOUND(ip);
        return;
    }
    VkDeviceSize at;
    if (argument) at = argument->argument.offset;
    else if (!mesh_ring_entry(ex, d, &ip, &at)) return warn_once(W_MESH, "the indirect mesh ring could not be created: skipped");
    if (!prepare_draw_ex(ex, NVN_DRAW_PRIMITIVE_TRIANGLES, 0x7fffffff, 0, 1, 0)) return;
    ROUTE_STAGE(route_issue, ROUTE_ISSUE);
    vk_exec_frame.draws++;
    static uint32_t n_logged;
    if (n_logged < 8 && knob_log_mesh()) {
        n_logged++;
        rt_log("vk: indirect mesh draw: arguments at %#llx, program %llu", (unsigned long long)d->ind,
               (unsigned long long)ex->prog->serial);
    }
    mesh_shading_rate(ex);
    int q = vk_dump_armed ? vk_dump_mesh_begin(ex) : -1;
    cpu_sample_before_draw(ex);
    rec_draw_mesh_ind(fn, ex->cb, argument ? argument->argument.page->buffer : mesh_ring, at, 1, 12);
    if (effect_range_trace(effect_current)) {
        static unsigned rows;
        if (__atomic_fetch_add(&rows, 1, __ATOMIC_RELAXED) < 16) {
            EffectDeclaration *d = effect_current;
            const EffectInputCapture *capture = d->capture[NVN_STAGE_MESH];
            const uint8_t *key = ex->dc->B.st_valid && ex->dc->B.st.vs ? gfx_shader_key(ex->dc->B.st.vs) : NULL;
            char hex[65] = {0};
            if (key)
                for (unsigned i = 0; i < 32; ++i) snprintf(hex + 2*i, 3, "%02x", key[i]);
            const char *gate = d->range_trace_gate ? d->range_trace_gate : "stage-not-visited";
            if (capture && !strcmp(gate, "declared") && !capture->narrowed)
                gate = "narrowed-input-revoked";
            rt_log("resource-core effect-range mesh-draw program=%llu scene=%llu ordinal=%llu shader=%s "
                   "first_gate=%s evaluation=%u ranges=%u uniform_plan=%d c0=%d refused=%u "
                   "narrowed=%d opaque=%d reasons=%u",
                   (unsigned long long)d->program_serial, (unsigned long long)d->position.scene,
                   (unsigned long long)d->position.ordinal, key ? hex : "unkeyed", gate,
                   d->range_trace_status, d->range_trace_count, capture ? capture->uniform_write_plan : 0,
                   capture ? capture->c0_ready : 0, capture ? capture->input_refused : 0,
                   capture ? capture->narrowed : 0, resource_effects_is_opaque(d->commands), d->opaque_reasons);
        }
    }
    if (argument) mesh_argument_issued(ex, argument);
    named_table_issued(ex);
    sampler_publication_issued(ex);
    sampler_pool_observer_issued(ex); pool_domain_issued(ex);
    cpu_sample_draw_issued(ex); regular_buffer_issued(ex); inline_uniform_issued(ex);
    finish_storage_writes(ex, 0, 1);
    ex->recorded++;
    vk_dump_mesh_end(ex, q);
    vk_mem_count(ip.cls, VK_MUSE_IND, 4);
    VK_MEM_BOUND(ip);
}

static void bind_index(VkExec *ex, const void *data, uint64_t bytes, VkIndexType type) {
    VkBuffer b;
    VkDeviceSize o;
    memcpy(scratch(ex, bytes, &b, &o), data, bytes);
    vkCmdBindIndexBuffer(ex->cb, b, o, type);
    ex->recorded++;
}

static void op_draw(VkExec *ex, const p_draw *d) {
    ex->dc->c0_binst = (uint32_t)d->base_instance;
    if (d->count <= 0 || !prepare_draw(ex, d->prim, d->count, 0)) return;
    ROUTE_STAGE(route_issue, ROUTE_ISSUE);
    vk_exec_frame.draws++;
    uint32_t inst = d->instances > 0 ? (uint32_t)d->instances : 1, first = (uint32_t)d->first, n = (uint32_t)d->count;
    if (d->prim == NVN_DRAW_PRIMITIVE_QUADS && n >= 4) {   // quads become two triangles each
        uint32_t q = n / 4;
        uint32_t *ix = malloc(sizeof *ix * 6 * q);
        if (!ix) rt_fatal("vk: out of memory");
        for (uint32_t i = 0; i < q; i++) {
            uint32_t v = first + 4 * i, k[6] = {0, 1, 2, 0, 2, 3};
            for (int j = 0; j < 6; j++) ix[6 * i + j] = v + k[j];
        }
        bind_index(ex, ix, sizeof *ix * 6 * q, VK_INDEX_TYPE_UINT32);
        free(ix);
        cpu_sample_before_draw(ex);
        vkCmdDrawIndexed(ex->cb, 6 * q, inst, 0, 0, (uint32_t)d->base_instance);
        named_table_issued(ex);
    sampler_publication_issued(ex);
    sampler_pool_observer_issued(ex); pool_domain_issued(ex);
        cpu_sample_draw_issued(ex); regular_buffer_issued(ex); inline_uniform_issued(ex);
    } else if (d->prim == NVN_DRAW_PRIMITIVE_LINE_LOOP && n >= 2) {   // a strip that returns to its first vertex
        uint32_t *ix = malloc(sizeof *ix * (n + 1));
        if (!ix) rt_fatal("vk: out of memory");
        for (uint32_t i = 0; i < n; i++) ix[i] = first + i;
        ix[n] = first;
        bind_index(ex, ix, sizeof *ix * (n + 1), VK_INDEX_TYPE_UINT32);
        free(ix);
        cpu_sample_before_draw(ex);
        vkCmdDrawIndexed(ex->cb, n + 1, inst, 0, 0, (uint32_t)d->base_instance);
        named_table_issued(ex);
    sampler_publication_issued(ex);
    sampler_pool_observer_issued(ex); pool_domain_issued(ex);
        cpu_sample_draw_issued(ex); regular_buffer_issued(ex); inline_uniform_issued(ex);
    } else {
        cpu_sample_before_draw(ex);
        vkCmdDraw(ex->cb, n, inst, first, (uint32_t)d->base_instance);
        named_table_issued(ex);
    sampler_publication_issued(ex);
    sampler_pool_observer_issued(ex); pool_domain_issued(ex);
        cpu_sample_draw_issued(ex); regular_buffer_issued(ex); inline_uniform_issued(ex);
    }
    storage_images_written(ex, 1);
    if (ex->tonemap_extent.width) ex->tonemap_drawn = 1;
    ex->recorded++;
}

// Primitive restart of an indexed draw. NVN restarts strips wherever an index equals the SetPrimitiveRestart value;
// Vulkan restarts only at the all-ones value of the bound index type, and only strips and fans without
// primitiveTopologyListRestart. Byte indices are widened to 16 bits, so their restart value becomes 0xffff
// (op_draw_idx). Without restart the 0xffff entries of NX2NAVI's terrain and cliff strips fetch vertex 65535 + base and
// the triangles around them drop out.
static int restart_for(const VkExec *ex, int prim, int itype) {
    if (!ex->prim_restart.enable) return 0;
    switch (vk_pipeline_topology(prim)) {
    case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP: case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP: case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN:
    case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY: case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY: break;
    default: return 0;   // lists: a restart index only drops the unfinished primitive
    }
    static const uint32_t all_ones[3] = {0xffu, 0xffffu, 0xffffffffu};
    if (ex->prim_restart.index == all_ones[itype]) return 1;
    warn_once(W_RESTART, "primitive restart index %#x with %d-byte indices is not replayed: strips drawn without restart",
              ex->prim_restart.index, 1 << itype);
    return 0;
}

#include "vk_shield_motion.inc"

static void op_draw_idx(VkExec *ex, const p_draw_idx *d) {
    ex->dc->c0_binst = (uint32_t)d->base_instance;
    static const uint32_t isize[3] = {1, 2, 4};
    if (d->itype < 0 || d->itype > 2) return warn_once(W_INDEX, "index type %d is unknown: draw skipped", d->itype);
    int restart = restart_for(ex, d->prim, d->itype);
    if (d->count <= 0 || !prepare_draw(ex, d->prim, d->count, restart)) return;
    ROUTE_STAGE(route_issue, ROUTE_ISSUE);
    vk_exec_frame.draws++;
    uint64_t bytes = regular_index_size(d->itype, (uint32_t)d->count);
    VkMemSpan sp = {0};
    EffectDeclaration *decl=effect_current;
    int pinned_indices=decl && decl->index_captured && decl->capture[NVN_STAGE_VS] && decl->capture[NVN_STAGE_VS]->narrowed;
    if(pinned_indices)sp=(VkMemSpan){.buffer=decl->indices.buffer,.offset=decl->indices.offset,.avail=decl->indices.range,.cls=VK_MCLS_SCRATCH};
    if (pinned_indices)
        regular_retain_packed(ex, REGULAR_BUFFER_INDEX, (uint32_t)d->itype, d->ibuf, bytes, decl->indices,
            d->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32, restart, decl->regular_index_owner, decl->regular_index_storage);
    ResolvedBufferInput *native = !pinned_indices && d->itype != NVN_INDEX_TYPE_UNSIGNED_BYTE ?
        resolved_input_find(ex, d->ibuf, bytes, isize[d->itype], bytes, REGULAR_DEVICE_INDEX) : NULL;
    if (native) sp = native->span;
    else if (!pinned_indices && !vk_mem_resolve(d->ibuf, bytes, &sp))
        return warn_once(W_INDEX, "index buffer %#llx is not backed: draws with it are skipped", (unsigned long long)d->ibuf);
    VkRegularBufferRead acquired;
    int retained = !pinned_indices && d->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE &&
        regular_index_input(ex, d->ibuf, bytes, restart, &sp, &acquired);
    if (retained) {
        sp.buffer = acquired.descriptor.buffer;
        sp.offset = acquired.descriptor.offset;
        vkCmdBindIndexBuffer(ex->cb, sp.buffer, sp.offset, acquired.index_type);
        ex->recorded++;
        vk_mem_count(sp.cls, VK_MUSE_CPU_READ, bytes);
        vk_mem_count(VK_MCLS_SCRATCH, VK_MUSE_IB, acquired.descriptor.range);
    } else if (d->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE) {   // no uint8 index type here: widen (host-readable backing only)
        if (sp.alloc) return warn_once(W_INDEX, "byte indices in device-local memory: draw skipped");
        vk_mem_count(sp.cls, VK_MUSE_CPU_READ, bytes);
        vk_mem_count(VK_MCLS_SCRATCH, VK_MUSE_IB, 2 * bytes);
        uint16_t *ix = malloc(sizeof *ix * (size_t)d->count);
        if (!ix) rt_fatal("vk: out of memory");
        regular_index_widen(ix, (const uint8_t *)(uintptr_t)d->ibuf, bytes, restart);
        bind_index(ex, ix, sizeof *ix * (size_t)d->count, VK_INDEX_TYPE_UINT16);
        free(ix);
    } else if (sp.offset % isize[d->itype]) {
        return warn_once(W_INDEX, "index buffer %#llx is not aligned to its index size: draw skipped", (unsigned long long)d->ibuf);
    } else {
        if (native) resolved_input_bind(native);
        else {
            VK_MEM_USE(sp);
            if (!pinned_indices)
                resolved_input_capture(ex, d->ibuf, bytes, isize[d->itype], bytes, bytes, &sp, REGULAR_DEVICE_INDEX);
        }
        vkCmdBindIndexBuffer(ex->cb, sp.buffer, sp.offset, d->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
        ex->recorded++;
        vk_mem_count(sp.cls, VK_MUSE_IB, bytes);
        VK_MEM_BOUND(sp);
    }
    cpu_sample_before_draw(ex);
    vkCmdDrawIndexed(ex->cb, (uint32_t)d->count, d->instances > 0 ? (uint32_t)d->instances : 1, 0, d->base_vertex,
                     (uint32_t)d->base_instance);
    named_table_issued(ex);
    sampler_publication_issued(ex);
    sampler_pool_observer_issued(ex); pool_domain_issued(ex);
    cpu_sample_draw_issued(ex); regular_buffer_issued(ex); inline_uniform_issued(ex);
    storage_images_written(ex, 1);
    ex->recorded++;
    if (ex->tonemap_extent.width) ex->tonemap_drawn = 1;
    native_output_read_issued(ex);
    if (vk_gpu_output_observer_on()) gpu_output_issued(ex, OP_DRAW_IDX, ex->dc->B.st.fs);
    if (RT_V111) shield_capture(ex,d);
    if (d->itype != NVN_INDEX_TYPE_UNSIGNED_BYTE) mvobj_draw(ex, d, sp.buffer, sp.offset);
}

// DrawElementsIndirect: the arguments are read by the GPU from the pool buffer (they are often written by an earlier
// dispatch). The base instance stays out of c0 (0x644): c0 cannot be patched by a transfer
// inside a pass; gl_BaseInstance of the Vulkan draw is the argument's. Byte indices need the count to be widened: skipped.
static void op_draw_idx_ind(VkExec *ex, const p_draw_idx_ind *d) {
    ex->dc->c0_binst = 0;
    if (d->itype != NVN_INDEX_TYPE_UNSIGNED_SHORT && d->itype != NVN_INDEX_TYPE_UNSIGNED_INT)
        return warn_once(W_INDEX, "indirect draw with index type %d: skipped", d->itype);
    VkMemSpan ib, ip;
    if (!vk_mem_resolve(d->ind, sizeof(VkDrawIndexedIndirectCommand), &ip) || ip.offset % 4)
        return warn_once(W_INDIRECT, "indirect draw arguments at %#llx are not backed or not aligned: draws skipped", (unsigned long long)d->ind);
    if (!vk_mem_resolve(d->ibuf, 1, &ib) || ib.offset % (d->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? 2 : 4))
        return warn_once(W_INDEX, "index buffer %#llx is not backed or not aligned: indirect draws skipped", (unsigned long long)d->ibuf);
    if (!prepare_draw(ex, d->prim, 0x7fffffff, restart_for(ex, d->prim, d->itype))) return;
    ROUTE_STAGE(route_issue, ROUTE_ISSUE);
    vk_exec_frame.draws++;
    VK_MEM_USE(ip);
    VkRegularDeviceRead indirect;
    if (regular_device_prepare_binding(d->ind, sizeof(VkDrawIndexedIndirectCommand), &ip,
                                       vk_exec_resource_position(), 0, &indirect)) {
        ip.buffer = indirect.descriptor.buffer;
        ip.offset = indirect.descriptor.offset;
    }
    VK_MEM_USE(ib);
    vkCmdBindIndexBuffer(ex->cb, ib.buffer, ib.offset, d->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
    cpu_sample_before_draw(ex);
    vkCmdDrawIndexedIndirect(ex->cb, ip.buffer, ip.offset, 1, sizeof(VkDrawIndexedIndirectCommand));
    regular_device_bound(&indirect, REGULAR_DEVICE_DRAW_INDIRECT, 0);
    named_table_issued(ex);
    sampler_publication_issued(ex);
    sampler_pool_observer_issued(ex); pool_domain_issued(ex);
    cpu_sample_draw_issued(ex); regular_buffer_issued(ex); inline_uniform_issued(ex);
    storage_images_written(ex, 1);
    if (ex->tonemap_extent.width) ex->tonemap_drawn = 1;
    ex->recorded += 2;
    vk_mem_count(ip.cls, VK_MUSE_IND, sizeof(VkDrawIndexedIndirectCommand));
    VK_MEM_BOUND(ip);
    VK_MEM_BOUND(ib);
}

// ---- dispatch and uniform buffer updates

// A compute dispatch whose shader cannot be translated: Switch 2 titles run tensor-core networks (HMMA/LDSM, an
// AI upscaler: Ocarina's title movie goes 1920x1080 -> 2560x1440 through ten such passes) that the Maxwell translator
// has no model for. Instead of leaving the outputs untouched (black), the largest bound storage image receives a
// linear blit of the largest bound sampled RGBA8 texture that is a different image and no larger (the networks'
// 10-bit intermediates are only partly meaningful as pictures, so they are not a source): what an upscaler
// approximates. In-place passes (the output also sampled) are left alone. NX2NAVI_CS_FALLBACK=0 turns it off.
// sRGB-ness of the RGBA8 formats the fallback blits: a blit converts between encodings, the game's network writes the
// bits through a UNORM view, so a UNORM source and an sRGB target go through a scratch image in the source's format
// (blit, scaling only) and then a raw copy.
static int fmt_srgb(VkFormat f) { return f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB || f == VK_FORMAT_A8B8G8R8_SRGB_PACK32; }
static int fmt_rgba8(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_UNORM ||
           f == VK_FORMAT_B8G8R8A8_SRGB || f == VK_FORMAT_A8B8G8R8_UNORM_PACK32 || f == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}

// Scratch images for those blits, one per (size, format), kept for the life of the process (a handful).
static VkImage fallback_scratch( uint32_t w, uint32_t h, VkFormat f) {
    for (unsigned i = 0; i < fallback_count; ++i) if (fallback_images[i].w == w && fallback_images[i].h == h && fallback_images[i].f == f) return fallback_images[i].img;
    if (fallback_count == 8) return VK_NULL_HANDLE;
    VkCtx *c = vk_ctx();
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                     (f == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 && knob_tm_dispatch() != 2 ? VK_IMAGE_USAGE_SAMPLED_BIT : 0),
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ia = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage img; VmaAllocation a;
    if (resource_core_vma_create_image(&(RcVmaRequest){.producer = RC_BUDGET_TEXTURE, .required = 1}, c->vma, &ii, &ia, &img, &a, NULL, NULL) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkImageMemoryBarrier2 bar = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                 .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                 .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                 .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                 .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                 .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &bar};
    // The preparation stays valid if the requesting render part is later abandoned.
    VkCommandBuffer upload = vk_upload_begin();
    vkCmdPipelineBarrier2(upload, &di);
    vk_upload_end();
    fallback_images[fallback_count].w = w, fallback_images[fallback_count].h = h, fallback_images[fallback_count].f = f, fallback_images[fallback_count].img = img, fallback_images[fallback_count].a = a, fallback_count++;
    vk_concrete_budget_native(BUDGET_FALLBACK_SCRATCH, a);
    return img;
}

// 1 when the bound compute program uses tensor-core instructions (HMMA 0x23c, IMMA 0x237, LDSM 0x83b): the game's
// upscalers (the movie's and the 3D scene's), which the translator cannot run and the fallback blit stands in for.
// Other untranslated programs (bindless texturing, indirect branches) bind the output image too, and a blit for them
// pasted G-buffer normals and intermediates over the picture. Kept per program serial.
static int uses_tensor_ops(const VkExec *ex) {
    static struct { uint64_t serial; int8_t v; } memo[256];
    const uint8_t *ctl, *code;
    uint32_t len;
    if (!ex->prog || !find_stage(ex->dc, ex->prog, NVN_STAGE_CS, &ctl, &code, &len)) return 0;
    uint64_t sr = ex->prog->serial;
    typeof(memo[0]) *m = &memo[(sr * 0x9E3779B97F4A7C15ull) >> 56];
    if (sr && m->serial == sr) return m->v;
    int v = 0;
    if (ctl_nvn2(ctl))
        for (uint32_t o = 0; o + 16 <= len && !v; o += 16) {
            uint32_t op = (uint32_t)(code[o] | code[o + 1] << 8) & 0xfff;
            v = op == 0x23c || op == 0x237 || op == 0x83b;
        }
    m->serial = sr, m->v = (int8_t)v;
    return v;
}

// NX2NAVI_NATIVE_TENSOR=1: tensor-core programs run their translation (HMMA, LDSM and MOVM lowered to warp shuffles in
// tools/xlate/AmpereLowering.cs Hmma, Ldsm, Movm). Off by default: the lowered networks do not match the hardware yet
// (Ocarina's scene upscaler wrote infinities and noise), so they take the fallback below as untranslated ones do.
static int native_tensor(const VkExec *ex) {
    static int on = -1;
    if (on < 0) on = rt_knob("NATIVE_TENSOR", "0");
    return on || !uses_tensor_ops(ex);
}

// Everything an untranslated program binds (NX2NAVI_LOG_CS_BINDS): what a stand-in could use instead. Texture lock held.
static void log_cs_bindings_locked(const VkExec *ex) {
    char line[1600];
    int o = 0;
    line[0] = 0;
    for (int i = 0; i < 160 && o < (int)sizeof line - 80; i++) {
        int im = i >= 128;
        uint64_t h = im ? ex->img[NVN_STAGE_CS][i - 128 < 32 ? i - 128 : 0] : ex->tex[NVN_STAGE_CS][i];
        if (im && i - 128 >= 32) break;
        view_t v; int hv = 0;
        const VkTexImage *t = h ? vk_texture_by_id_locked(NVN_HANDLE_TEX(h), &v, &hv) : NULL;
        if (t && (i == 0 || h != ex->tex[NVN_STAGE_CS][0] || im))
            o += snprintf(line + o, sizeof line - o, " %s%d=%ux%u/f%d@%#llx", im ? "img" : "tex", im ? i - 128 : i,
                          t->width, t->height, t->format, (unsigned long long)t->addr);
    }
    for (int i = 0; i < 18 && o < (int)sizeof line - 60; i++)
        if (ex->ubo[NVN_STAGE_CS][i].size)
            o += snprintf(line + o, sizeof line - o, " ubo%d=%#llx+%#x", i + 3,
                          (unsigned long long)ex->ubo[NVN_STAGE_CS][i].addr, (unsigned)ex->ubo[NVN_STAGE_CS][i].size);
    const uint8_t *ctl, *code;
    uint32_t len;
    int ntex = -1, nimg = -1;
    if (ex->prog && find_stage(ex->dc, ex->prog, NVN_STAGE_CS, &ctl, &code, &len) && ctl_nvn2(ctl)) ntex = ctl[0xb3], nimg = ctl[0xb6];
    rt_log("vk_exec:   its bindings (control: %d texture, %d image entries):%s", ntex, nimg, line);
}

// NX2NAVI_LOG_CS_BINDS: an untranslated program the fallback leaves alone, so its output keeps what it held (black when
// nothing else wrote it): why, and what it binds. in_place -1: not a tensor program (its translation failed). Each
// (program, output) once, 256 at most. Texture lock held.
static void log_fallback_skip_locked(const VkExec *ex, const VkTexImage *out, int in_place) {
    static struct { uint64_t prog, d; } seen[256];
    static int n;
    uint64_t pr = ex->prog ? ex->prog->serial : 0, d = out ? out->addr : 0;
    for (int k = 0; k < n; k++)
        if (seen[k].prog == pr && seen[k].d == d) return;
    if (n == 256) return;
    seen[n].prog = pr, seen[n].d = d, n++;
    if (in_place < 0)
        rt_log("vk_exec: fallback leaves prog %llu alone: not translated and no tensor-core ops, so nothing stands in",
               (unsigned long long)pr);
    else if (!out)
        rt_log("vk_exec: fallback leaves prog %llu alone: it binds no single-sample 2D colour image to write",
               (unsigned long long)pr);
    else
        rt_log("vk_exec: fallback leaves prog %llu alone: %s; its output %ux%u fmt %d at %#llx", (unsigned long long)pr,
               in_place ? "it also samples its output (in place)"
                        : "no RGBA8 input and no input in the output's format, no larger than the output",
               out->width, out->height, out->format, (unsigned long long)out->addr);
    log_cs_bindings_locked(ex);
}

// The scene upscaler's input as an RGB9E5 image, for an output in r11g11b10f: the post pass's picture (raw_9e5's words).
static int fallback_9e5_scene(VkFormat src, VkFormat dst) {
    return src == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 && dst == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
}

// FNV-1a of a program's compute code as the game hands it over, kept per program: what vk_aa.c knows the game's SMAA
// passes by, the same with every translator and setting. 0 without compute code.
static uint64_t cs_guest_hash(const prog_t *p) {
    static struct { uint64_t serial, hash; } memo[1024];
    typeof(memo[0]) *m = p->serial ? &memo[p->serial * 0x9E3779B97F4A7C15ull >> 54] : NULL;
    if (m && m->serial == p->serial) return m->hash;
    const uint8_t *ctl, *code;
    uint32_t len;
    uint64_t h = 0;
    if (find_stage_scan(p, NVN_STAGE_CS, &ctl, &code, &len) && code && len) {
        h = 0xcbf29ce484222325ull;
        for (uint32_t i = 0; i < len; i++) h = (h ^ code[i]) * 0x100000001b3ull;
    }
    if (m) m->serial = p->serial, m->hash = h;
    return h;
}

// The anti-aliasing setting (vk_aa.c): while it asks for something other than the game's SMAA, the game's edge and
// weight passes are left out and its composition is replaced by vk_aa_record, from the same composite (the sampled
// R11G11B10F image of the output's size) into the same scene target, through the integer storage view the game's own
// pass writes it with. 1: the dispatch is handled (left out or replaced). NX2NAVI_AA_LOG=1 logs each compute program's
// guest code hash once, with its dispatch size and output, to find the passes in another game version.
static int aa_dispatch(VkExec *ex, int x, int y, int z) {
    int mode = vk_aa_mode();
    if (mode == VK_AA_GAME || !ex->prog) return 0;
    uint64_t gh = cs_guest_hash(ex->prog);
    static int log_on = -1;
    if (log_on < 0) log_on = rt_knob("AA_LOG", "0");
    if (log_on) {
        static uint64_t seen[512];
        static int nseen;
        int known = 0;
        for (int i = 0; i < nseen; i++) known |= seen[i] == gh;
        if (!known && nseen < 512) {
            seen[nseen++] = gh;
            const VkTexImage *o = NULL;
            vk_texture_lock();
            for (int i = 0; i < 32 && !o; i++) {
                uint64_t h = ex->img[NVN_STAGE_CS][i];
                view_t v; int hv = 0;
                o = h ? vk_texture_by_id_locked(NVN_HANDLE_TEX(h), &v, &hv) : NULL;
            }
            rt_log("aa: compute prog %llu guest %016llx dispatch %dx%dx%d output %ux%u fmt %d",
                   (unsigned long long)ex->prog->serial, (unsigned long long)gh, x, y, z, o ? o->width : 0,
                   o ? o->height : 0, o ? (int)o->format : 0);
            vk_texture_unlock();
        }
    }
    int role = vk_aa_role(gh);
    if (role == VK_AA_ROLE_NONE) return 0;
    if (role != VK_AA_ROLE_COMPOSE) return vk_aa_skip_ok();
    const VkTexImage *dst = NULL, *src = NULL;
    VkImageView dv = VK_NULL_HANDLE, sv = VK_NULL_HANDLE;
    vk_texture_lock();
    // the scene target, written as raw words: the R11G11B10F image, or at times the RGB9E5 one the same memory also
    // resolves as (raw_9e5_twin), which takes the same words
    for (int i = 0; i < 32 && !dst; i++) {
        uint64_t h = ex->img[NVN_STAGE_CS][i];
        view_t v; int hv = 0;
        const VkTexImage *t = h ? vk_texture_by_id_locked(NVN_HANDLE_TEX(h), &v, &hv) : NULL;
        if (!t || (t->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32 && t->format != VK_FORMAT_E5B9G9R9_UFLOAT_PACK32) ||
            t->type != VK_IMAGE_TYPE_2D || t->samples != 1)
            continue;
        t = vk_texture_writable_locked(t);
        if (!t) break;
        dst = t;
        if (storage_view_format(t, &v, hv) == VK_FORMAT_R32_UINT) dv = get_view(ex, t, &v, hv, 3, 1);   // 3: Texture2D
    }
    for (int i = 0; dst && i < 128 && !src; i++) {   // the composite: R11G11B10F of the same size, another image
        uint64_t h = ex->tex[NVN_STAGE_CS][i];
        view_t v; int hv = 0;
        const VkTexImage *t = h ? vk_texture_by_id_locked(NVN_HANDLE_TEX(h), &v, &hv) : NULL;
        if (!t || t->image == dst->image || t->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32 || t->width != dst->width ||
            t->height != dst->height || t->type != VK_IMAGE_TYPE_2D || t->samples != 1)
            continue;
        src = t;
        view_t nv;
        memset(&nv, 0, sizeof nv);
        sv = get_view(ex, t, &nv, 0, 3, 0);
    }
    uint32_t w = dst ? dst->width : 0, hh = dst ? dst->height : 0;
    VkImage dst_image = dst ? dst->image : VK_NULL_HANDLE;
    uint64_t dst_addr = dst ? dst->addr : 0;
    // Left to the game, once logged. Expected while an area loads: the target is then the RGB9E5 image at the same
    // memory, made without storage use, which the game's own pass cannot write either.
    static int told;
    if ((!dv || !sv) && !told++)
        rt_log("aa: a composition of the game's SMAA left to the game: target %s (%ux%u fmt %d, storage %d), composite %s",
               dst ? (dv ? "ok" : "without an integer storage view") : "not found", w, hh, dst ? (int)dst->format : 0,
               dst ? !!(dst->usage & VK_IMAGE_USAGE_STORAGE_BIT) : 0, src ? (sv ? "ok" : "without a view") : "not found");
    vk_texture_unlock();
    // recorded without the texture lock: SMAA's first frame waits for its lookup textures' upload. The views stay valid
    // meanwhile: images and views go only through the deferred release.
    int ok = 0;
    if (dv && sv) {
        RWT_CALL(RWT_STAGE_STATE, ROUTE_CALL(ROUTE_STATE, vk_exec_barrier_dispatch(ex)));   // ends the pass; the composite's writes are visible
        ok = vk_aa_record(ex->cb, mode, sv, dv, w, hh);
        if (ok) {
            vk_exec_graphics_effect_emitted(ex);
            resource_image_written((uint64_t)(uintptr_t)dst_image, dst_addr);
            vk_texture_storage_written(dst_image, dst_addr);
            compute_bindings_disturbed(ex->dc);
            ex->recorded++;
            vk_exec_barrier(ex);
        }
    }
    vk_aa_composed(ok);
    return ok;
}

// Both declaration and execution use this selector. Capturing only the winning writable image avoids making
// every bound output mutable, and its full owner range includes any representation followed by slot resolution.
static const VkTexImage *fallback_destination_locked(VkExec *ex,int *selected_slot) {
    int nimg=32;
    const uint8_t *ctl,*code;uint32_t len;
    if (ex->prog && find_stage(ex->dc,ex->prog,NVN_STAGE_CS,&ctl,&code,&len) && ctl_nvn2(ctl))
        nimg=ctl[0xb6]?ctl[0xb6]:1;
    if(nimg>32)nimg=32;
    const VkTexImage *dst=NULL;
    *selected_slot=-1;
    for(int i=0;i<nimg;i++) {
        uint64_t h=ex->img[NVN_STAGE_CS][i];view_t v;int hv=0;
        const VkTexImage *t=h?vk_texture_by_id_locked(NVN_HANDLE_TEX(h),&v,&hv):NULL;
        if(t && t->aspect==VK_IMAGE_ASPECT_COLOR_BIT && t->type==VK_IMAGE_TYPE_2D && t->samples==1 &&
           (!dst || (uint64_t)t->width*t->height>(uint64_t)dst->width*dst->height))dst=t,*selected_slot=i;
    }
    return dst;
}

static void untranslated_dispatch_fallback(VkExec *ex) {
    static int on = -1;
    if (on < 0) on = rt_knob("CS_FALLBACK", "1");
    if (!on) return;
    if (!uses_tensor_ops(ex)) {   // its translation failed, and no stand-in exists for programs without tensor ops
        if (knob_log_cs_binds()) {
            vk_texture_lock();
            log_fallback_skip_locked(ex, NULL, -1);
            vk_texture_unlock();
        }
        return;
    }
    const VkTexImage *dst = NULL, *src = NULL, *out;
    int in_place = 0;
    // The output is looked for among the image slots the program uses: the count of image entries of its NVN2 control
    // section (byte +0xb6), at least slot 0 (the networks' in-place passes count none and write slot 0). An image slot
    // keeps its binding from earlier dispatches, so past that count lie other programs' images: with a 3840x2160
    // picture the scene upscaler leaves its 3840x2160 RGB9E5 target in slot 2, the largest image bound to the movie
    // network's last pass, and that pass's real output (2560x1440, slot 1, which the frame's last passes enlarge) kept
    // stale bits for the whole movie: the Triforce movie after Gohma showed as frozen coloured stripes.
    EffectFallbackCapture *captured=effect_current?effect_current->fallback:NULL;
    if(captured && (effect_current->program!=ex->prog || !ex->prog ||
        effect_current->program_serial!=ex->prog->serial))return;
    VkTexImage captured_output={0};
    vk_texture_lock();
    if(captured) {
        captured_output=captured->output;
        if(!vk_texture_image_live_locked(&captured_output))captured_output.gone=1;
        dst=&captured_output;
        resource_image_prepare((uint64_t)(uintptr_t)dst->image,dst->addr,captured->size);
    } else {
        int selected_slot;
        dst=fallback_destination_locked(ex,&selected_slot);
        // Distinct logical textures may share immutable contents. Detach before physical-image comparisons.
        if(dst)dst=vk_texture_writable_locked(dst);
    }
    out = dst;
    for (int i = 0; dst && i < 128; i++) {   // an in-place pass (its output also sampled) is left alone
        uint64_t h = ex->tex[NVN_STAGE_CS][i];
        view_t v; int hv = 0;
        const VkTexImage *t = h ? vk_texture_by_id_locked(NVN_HANDLE_TEX(h), &v, &hv) : NULL;
        if (t && t->image == dst->image) { dst = NULL; in_place = 1; break; }
    }
    for (int i = 0; dst && i < 128; i++) {
        uint64_t h = ex->tex[NVN_STAGE_CS][i];
        view_t v; int hv = 0;
        const VkTexImage *t = h ? vk_texture_by_id_locked(NVN_HANDLE_TEX(h), &v, &hv) : NULL;
        // RGBA8 sources (the movie's frames; its 10-bit intermediates gave black bands), or one in the output's own
        // format: the 3D scene (r11g11b10f) the game's upscaler enlarges to the output resolution
        int rgba8 = t && (t->format == VK_FORMAT_R8G8B8A8_UNORM || t->format == VK_FORMAT_R8G8B8A8_SRGB);
        // The picture also resolves as RGB9E5 at the same address; what the post pass wrote there stands in for it below.
        // Refused for its format, the next input of its size (the older picture the upscaler blends with) was shown, and
        // what moves trailed.
        int same = t && (t->format == dst->format || (fallback_9e5_scene(t->format, dst->format) && raw_9e5_twin(t)));
        if (t && (rgba8 || same) && t->image != dst->image && t->aspect == VK_IMAGE_ASPECT_COLOR_BIT && t->type == VK_IMAGE_TYPE_2D &&
            t->samples == 1 && t->width <= dst->width && t->height <= dst->height && t->width >= 16 && t->height >= 16 &&
            (!src || (uint64_t)t->width * t->height > (uint64_t)src->width * src->height))
            src = t;
    }
    if ((!dst || !src) && knob_log_cs_binds()) log_fallback_skip_locked(ex, out, in_place);
    if (dst && src && knob_log_cs_binds()) {   // each distinct (program, source, target) once, 256 at most
        static struct { uint64_t prog, s, d; } seen[256];
        static int n;
        uint64_t pr = ex->prog ? ex->prog->serial : 0;
        int k = 0;
        while (k < n && (seen[k].prog != pr || seen[k].s != src->addr || seen[k].d != dst->addr)) k++;
        if (k == n && n < 256) seen[n++] = (typeof(seen[0])){pr, src->addr, dst->addr}, k = -1;
        if (k < 0) {
            rt_log("vk_exec: fallback blit prog %llu: %ux%u fmt %d at %#llx -> %ux%u fmt %d at %#llx",
                   (unsigned long long)(ex->prog ? ex->prog->serial : 0), src->width, src->height, src->format,
                   (unsigned long long)src->addr, dst->width, dst->height, dst->format, (unsigned long long)dst->addr);
            log_cs_bindings_locked(ex);
        }
    }
    VkImage si = src ? src->image : VK_NULL_HANDLE, di = dst ? dst->image : VK_NULL_HANDLE;
    uint64_t dst_addr = dst ? dst->addr : 0;
    VkFormat sf = src ? src->format : VK_FORMAT_UNDEFINED;
    if (src && dst && fallback_9e5_scene(sf, dst->format)) {   // the image the post pass wrote this frame (raw_9e5_twin)
        const VkTexImage *twin = raw_9e5_twin(src);
        si = twin ? twin->image : VK_NULL_HANDLE, sf = twin ? twin->format : VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    }
    int native = raw_native_9e5(si, sf);   // RGB9E5 texels in an RGB9E5 image: decoded as they are, no copy
    int packed_scene = dst && dst->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 && (native || raw_9e5(si, sf));
    VkImageView dst_view = VK_NULL_HANDLE;   // for the tonemap pass, while the lock keeps the image
    if (src && dst && (dst->usage & VK_IMAGE_USAGE_STORAGE_BIT) && packed_scene && knob_tm_dispatch() != 2) {
        view_t nv;
        memset(&nv, 0, sizeof nv);
        dst_view = get_view(ex, dst, &nv, 0, 3, 1);   // 3: the translator's Texture2D
    }
    uint32_t sw = src ? src->width : 0, sh = src ? src->height : 0, dw = dst ? dst->width : 0, dh = dst ? dst->height : 0;
    VkFormat df = dst ? dst->format : VK_FORMAT_UNDEFINED;
    vk_texture_unlock();
    if (vk_texture_deferred() || !si || !di) return;
    if (packed_scene && vk_dlaa_scene_upscale(ex, sw, sh, dst, captured?&captured->scene:NULL)) {
        resource_effects_emitted();
        resource_image_written((uint64_t)(uintptr_t)di, dst_addr);
        vk_texture_storage_written(di, dst_addr);
        return;
    }
    static int logged;
    if (!logged++) rt_log("vk_exec: untranslated compute dispatch: its output image (%ux%u) gets a linear blit of its "
                          "largest input (%ux%u) instead (NX2NAVI_CS_FALLBACK=0 turns this off)", dw, dh, sw, sh);
    vk_exec_pass_end(ex);
    vk_exec_barrier(ex);
    VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}};
    bl.srcOffsets[1] = (VkOffset3D){(int32_t)sw, (int32_t)sh, 1};
    bl.dstOffsets[1] = (VkOffset3D){(int32_t)dw, (int32_t)dh, 1};
    VkImage scratch = fmt_rgba8(df) && fmt_srgb(sf) != fmt_srgb(df) ? fallback_scratch(dw, dh, sf) : VK_NULL_HANDLE;
    static int e5_blit = -1;   // E5B9G9R9 can be a blit source (with linear filtering)
    if (e5_blit < 0) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, &fp);
        VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        e5_blit = (fp.optimalTilingFeatures & need) == need ? 1 + !!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) : 0;
        rt_log("vk_exec: RGB9E5 fallback decode %s", e5_blit ? "on" : "unavailable (E5B9G9R9 is no blit source here)");
    }
    VkImage e5 = scratch || !e5_blit ? VK_NULL_HANDLE : native ? si
               : raw_9e5(si, sf) ? fallback_scratch(sw, sh, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32) : VK_NULL_HANDLE;
    if (e5 && !native) {   // the raw words into a shared-exponent image (same texel size: a copy keeps the bits), then the blit
        VkImageCopy cp = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .extent = {sw, sh, 1}};
        vkCmdCopyImage(ex->cb, si, VK_IMAGE_LAYOUT_GENERAL, e5, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                               .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                               .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT};
        VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vkCmdPipelineBarrier2(ex->cb, &dep);
        si = e5;
    }
#if NX2NAVI_TONEMAP_STANDIN
    // The square decode of the stored picture (vk_tonemap.c). Builds of round 24 lost the device with it: its descriptor
    // push did not go through the recorder (vk_rec.h rec_push; PORT-HANDOFF 7.12 item 11), which it now does.
    VkImage tm = e5 && dst_view ? vk_tonemap_record(ex->cb, e5, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, dw, dh) : VK_NULL_HANDLE;
    if (tm) {   // the tonemapped picture, already at the target's size, then the same blit as below
        compute_bindings_disturbed(ex->dc);
        si = tm, sw = dw, sh = dh;
        bl.srcOffsets[1] = (VkOffset3D){(int32_t)sw, (int32_t)sh, 1};
    }
#else
    VkImage tm = VK_NULL_HANDLE;
    (void)dst_view;
#endif
    // The scene upscaler's input is the post pass's picture stored as the square root of each linear value (prog 102
    // packs sqrt(composite) into RGB9E5), and its output is linear: the HUD is drawn over it and the frame's last pass
    // encodes to sRGB. A plain blit carried the stored values into the linear target, so the picture was washed out.
    // The pass above squares them. Without it, this approximation decodes with the sRGB curve instead: scale into an
    // RGBA8 UNORM scratch (the stored values), copy those bits into an RGBA8 sRGB scratch, and blit that into the
    // target, which reads the sRGB image as linear (mid-tones a little dark, the darkest values a little lifted).
    int filter_nearest = tm || (e5 && e5_blit == 1);
    VkImage g8 = VK_NULL_HANDLE, g8s = VK_NULL_HANDLE;
    if (e5 && !tm && !scratch && !fmt_rgba8(df)) {
        g8 = fallback_scratch(dw, dh, VK_FORMAT_R8G8B8A8_UNORM);
        g8s = g8 ? fallback_scratch(dw, dh, VK_FORMAT_R8G8B8A8_SRGB) : VK_NULL_HANDLE;
    }
    if (g8 && g8s) {
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                               .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                               .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
        VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vkCmdBlitImage(ex->cb, si, VK_IMAGE_LAYOUT_GENERAL, g8, VK_IMAGE_LAYOUT_GENERAL, 1, &bl,
                       filter_nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        vkCmdPipelineBarrier2(ex->cb, &dep);
        VkImageCopy cp = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .extent = {dw, dh, 1}};
        vkCmdCopyImage(ex->cb, g8, VK_IMAGE_LAYOUT_GENERAL, g8s, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
        vkCmdPipelineBarrier2(ex->cb, &dep);
        si = g8s, sw = dw, sh = dh, filter_nearest = 1;
        bl.srcOffsets[1] = (VkOffset3D){(int32_t)sw, (int32_t)sh, 1};
    }
    vkCmdBlitImage(ex->cb, si, VK_IMAGE_LAYOUT_GENERAL, scratch ? scratch : di, VK_IMAGE_LAYOUT_GENERAL, 1, &bl,
                   filter_nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    if (scratch) {   // the bits as they are: a UNORM picture stays the same picture in an sRGB image's memory
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                               .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                               .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT};
        VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vkCmdPipelineBarrier2(ex->cb, &dep);
        VkImageCopy cp = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .extent = {dw, dh, 1}};
        vkCmdCopyImage(ex->cb, scratch, VK_IMAGE_LAYOUT_GENERAL, di, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
    }
    vk_exec_graphics_effect_emitted(ex);
    resource_image_written((uint64_t)(uintptr_t)di, dst_addr);
    vk_texture_storage_written(di, dst_addr);
    ex->recorded++;
    vk_exec_barrier(ex);
}

static void op_dispatch(VkExec *ex, const p_dispatch *d) {
    DrawCtx *const cx = ex->dc;
    if (d->x <= 0 || d->y <= 0 || d->z <= 0) return;
    if (!ex->prog) return warn_once(W_PROGRAM, "a dispatch without a bound program is skipped");
    if (prog_lead_on()) prog_lead(ex->prog, 2);
    const int before_contact = ex->recorded;
    vk_contact_flush(ex);
    int other_writes = ex->recorded != before_contact || vk_dump_armed;
    cb_res(ex);
    dummies_init();
    if (aa_dispatch(ex, d->x, d->y, d->z)) return;   // the game's SMAA left out or replaced (vk_aa.c)
    if (vk_texture_deferred()) return;
    // A tensor-core program runs the stand-in while NX2NAVI_NATIVE_TENSOR is off, so ask that before translating it.
    // Translating it anyway recorded four AI-upscaler compute shaders of 0.87-4.4M SPIR-V words that this game never
    // dispatches natively, and building them cost gigabytes of memory at boot (NX2NAVI_LIB_PREBUILD_BIG, bg_main).
    if (!native_tensor(ex)) { untranslated_dispatch_fallback(ex); return; }
    int present;
    const GfxShader *cs = RWT_CALL(RWT_STAGE_SHADER, ROUTE_CALL(ROUTE_SHADER, shader_for(ex, NVN_STAGE_CS, &present, NULL, 0)));   // synchronous: a skipped dispatch changes results
    if (vk_texture_deferred()) return;   // retry in order before diagnostics or the untranslated-program fallback
    if (knob_log_cs_binds()) {   // diagnosis: the compute bindings of the first dispatch of each program
        static uint64_t seen[64]; static int nseen;
        int known = 0;
        for (int i = 0; i < nseen; i++) known |= seen[i] == ex->prog->serial;
        if (!known && nseen < 64) {
            seen[nseen++] = ex->prog->serial;
            char line[2048]; int o = snprintf(line, sizeof line, "cs binds prog %llu %dx%dx%d:", (unsigned long long)ex->prog->serial, d->x, d->y, d->z);
            for (int i = 0; i < 128 && o < 1900; i++) if (ex->tex[NVN_STAGE_CS][i]) o += snprintf(line + o, sizeof line - o, " tex%d=%llx", i, (unsigned long long)ex->tex[NVN_STAGE_CS][i]);
            for (int i = 0; i < 32 && o < 1900; i++) if (ex->img[NVN_STAGE_CS][i]) o += snprintf(line + o, sizeof line - o, " img%d=%llx", i, (unsigned long long)ex->img[NVN_STAGE_CS][i]);
            const GfxShaderRes *rs;
            int nt = cs ? gfx_shader_resources(cs, GFX_RES_TEX, &rs) : 0;
            for (int i = 0; i < nt && o < 1900; i++) o += snprintf(line + o, sizeof line - o, " want-tex(h%u,slot%d)", rs[i].handle, rs[i].slot);
            int ni = cs ? gfx_shader_resources(cs, GFX_RES_IMG, &rs) : 0;
            for (int i = 0; i < ni && o < 1900; i++) o += snprintf(line + o, sizeof line - o, " want-img(h%u,slot%d)", rs[i].handle, rs[i].slot);
            rt_log("%s%s", line, cs ? "" : " (not translated)");
        }
    }
    if (!cs || !native_tensor(ex)) { untranslated_dispatch_fallback(ex); return; }
    const VkPipeInfo *info = NULL;
    VkPipelineUse *compute_use __attribute__((cleanup(vk_pipeline_use_release))) = NULL;
    VkPipeline p = RWT_CALL(RWT_STAGE_PIPELINE, ROUTE_CALL(ROUTE_PIPELINE, vk_pipeline_compute_acquire(cs, &info, &compute_use)));
    if (!p || !info) return warn_once(W_PIPELINE, "a compute pipeline could not be created: dispatches with it are skipped");
    if ((info->pool && !pool_on()) || shader_skipped(cs)) return;   // NX2NAVI_POOL=0, NX2NAVI_SKIP_SHADERS
    // Remember work outside the reflected compute body before granting its bounded writer union.
    const int pass_end = ex->recorded + !!ex->in_pass;
    vk_exec_pass_end(ex);
    other_writes |= ex->recorded != pass_end || ex->nfbl != 0;
    RWT_CALL(RWT_STAGE_STATE, ROUTE_CALL(ROUTE_STATE, vk_exec_barrier_dispatch(ex)));   // earlier writes are visible to the shader
    int flat_stage = NVN_STAGE_CS;
    const int before_flat = ex->recorded;
    if (!flat3d_preflight(ex, &cs, &flat_stage, 1)) return;
    other_writes |= before_flat != ex->recorded;
    pipeline_recording_use(ex, compute_use);
    bind_pipeline(ex, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    cx->c0_dim[0] = (uint32_t)d->x, cx->c0_dim[1] = (uint32_t)d->y, cx->c0_dim[2] = (uint32_t)d->z;
    twin_dispatch = 1;
    {   // the replay's binding path is the CPU cost the frame profile needs to separate from recording
        uint64_t bt = bt_now();
        bind_resources(ex, info, OP_DISPATCH, cs);
        vk_exec_frame.bind_ns += (uint64_t)(bt_now() - bt);
        vk_exec_frame.bind_calls++;
    }
    twin_dispatch = 0;
    if (cx->cpu_sample_canceled || vk_exec_draw_prefix_requested(ex) || vk_texture_deferred()) return;
    ROUTE_STAGE(route_issue, ROUTE_ISSUE);
    VkPassMark *m = dispatch_mark(ex, cs, (uint32_t)d->x, (uint32_t)d->y, (uint32_t)d->z);
    vkCmdDispatch(ex->cb, (uint32_t)d->x, (uint32_t)d->y, (uint32_t)d->z);
    named_table_issued(ex);
    native_dispatch_issued(ex, OP_DISPATCH);
    storage_images_written(ex, 1);
    physical_writer_dispatch_issued(ex, info, cs, other_writes, NULL);
    native_output_issued(ex);
    if (vk_gpu_output_observer_on()) gpu_output_issued(ex, OP_DISPATCH, cs);
    vk_pass_mark_end(ex->cb, m);
    ex->recorded++;
    if (vk_dump_armed) vk_dump_dispatch(ex, cs, p, info, d);
}

// DispatchComputeIndirect: vkCmdDispatchIndirect from the pool buffer. The shader reads the group counts from c0 0x200,
// so they are copied there on the GPU, into a c0 range no other dispatch uses, before the dispatch.
static void op_dispatch_ind(VkExec *ex, const p_dispatch_ind *d) {
    DrawCtx *const cx = ex->dc;
    if (!ex->prog) return warn_once(W_PROGRAM, "a dispatch without a bound program is skipped");
    VkMemSpan ip;
    if (!vk_mem_resolve(d->ind, sizeof(VkDispatchIndirectCommand), &ip) || ip.offset % 4)
        return warn_once(W_INDIRECT, "indirect dispatch arguments at %#llx are not backed or not aligned: skipped", (unsigned long long)d->ind);
    cb_res(ex);
    dummies_init();
    if (aa_dispatch(ex, 0, 0, 0)) return;   // as in op_dispatch
    if (vk_texture_deferred()) return;
    if (!native_tensor(ex)) { untranslated_dispatch_fallback(ex); return; }   // as in op_dispatch: never translate it
    int present;
    const GfxShader *cs = RWT_CALL(RWT_STAGE_SHADER, ROUTE_CALL(ROUTE_SHADER, shader_for(ex, NVN_STAGE_CS, &present, NULL, 0)));
    if (vk_texture_deferred()) return;   // an incomplete selection is not an untranslated program
    if (!cs || !native_tensor(ex)) { untranslated_dispatch_fallback(ex); return; }
    const VkPipeInfo *info = NULL;
    VkPipelineUse *compute_use __attribute__((cleanup(vk_pipeline_use_release))) = NULL;
    VkPipeline p = RWT_CALL(RWT_STAGE_PIPELINE, ROUTE_CALL(ROUTE_PIPELINE, vk_pipeline_compute_acquire(cs, &info, &compute_use)));
    if (!p || !info) return warn_once(W_PIPELINE, "a compute pipeline could not be created: dispatches with it are skipped");
    if ((info->pool && !pool_on()) || shader_skipped(cs)) return;   // NX2NAVI_POOL=0, NX2NAVI_SKIP_SHADERS
    const int pass_end = ex->recorded + !!ex->in_pass;
    vk_exec_pass_end(ex);
    int other_writes = ex->recorded != pass_end || ex->nfbl != 0 || vk_dump_armed;
    RWT_CALL(RWT_STAGE_STATE, ROUTE_CALL(ROUTE_STATE, vk_exec_barrier_dispatch(ex)));
    int flat_stage = NVN_STAGE_CS;
    const int before_flat = ex->recorded;
    if (!flat3d_preflight(ex, &cs, &flat_stage, 1)) return;
    other_writes |= before_flat != ex->recorded;
    VK_MEM_USE(ip);
    pipeline_recording_use(ex, compute_use);
    bind_pipeline(ex, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    cx->c0_dim[0] = cx->c0_dim[1] = cx->c0_dim[2] = 0;
    cx->B.c0_valid[2] = 0;   // a fresh c0 range: the copy below must not change one an earlier dispatch reads
    cx->native_indirect = d->ind;
    twin_dispatch = 1;
    {   // the replay's binding path is the CPU cost the frame profile needs to separate from recording
        uint64_t bt = bt_now();
        bind_resources(ex, info, OP_DISPATCH_IND, NULL);
        vk_exec_frame.bind_ns += (uint64_t)(bt_now() - bt);
        vk_exec_frame.bind_calls++;
    }
    twin_dispatch = 0;
    if (cx->cpu_sample_canceled || vk_exec_draw_prefix_requested(ex) || vk_texture_deferred()) return;
    ROUTE_STAGE(route_issue, ROUTE_ISSUE);
    VkRegularDeviceRead indirect;
    if (regular_device_prepare_binding(d->ind, sizeof(VkDispatchIndirectCommand), &ip,
                                       vk_exec_resource_position(), 0, &indirect)) {
        ip.buffer = indirect.descriptor.buffer;
        ip.offset = indirect.descriptor.offset;
    }
    VkGpaNativeRange scratch_write = {0};
    if (cx->B.c0_valid[2]) {   // the shader binds c0
        // NVN2 programs read the group counts from c0 byte 0 (c0_info); at 0x200 their bank holds pushed constants
        // or the driver's tables, which the copy would overwrite
        const uint8_t *pctl, *pcode;
        uint32_t plen;
        int nvn2 = find_stage(ex->dc, ex->prog, NVN_STAGE_CS, &pctl, &pcode, &plen) && ctl_nvn2(pctl);
        VkBufferCopy cp = {ip.offset, cx->B.c0_off[2] + (nvn2 ? 0 : 0x200), sizeof(VkDispatchIndirectCommand)};
        vkCmdCopyBuffer(ex->cb, ip.buffer, cx->B.c0_buf[2], 1, &cp);
        if (effect_current && effect_current->possible_linear_writes &&
            resource_effects_is_opaque(effect_current->commands)) {
            const CbRes *owner = cb_res(ex);
            for (int i = 0; i < owner->nchunks; ++i) {
                const Chunk *chunk = &owner->chunks[i];
                if (chunk->buf != cx->B.c0_buf[2] || cp.dstOffset > chunk->used) continue;
                const VkMemSpan span = {.buffer = chunk->buf, .offset = cp.dstOffset, .avail = chunk->used - cp.dstOffset,
                                        .alloc = chunk->alloc, .alloc_offset = cp.dstOffset, .cls = VK_MCLS_SCRATCH};
                if (vk_mem_physical_buffer_write(&span, cp.size, &scratch_write)) break;
            }
            other_writes |= scratch_write.memory == VK_NULL_HANDLE;
        }
        ex->recorded++;
        vk_exec_barrier(ex);
        cx->B.c0_valid[2] = 0;   // the range no longer holds B.c0[2]
    }
    VkPassMark *m = dispatch_mark(ex, cs, 0, 0, 0);
    vkCmdDispatchIndirect(ex->cb, ip.buffer, ip.offset);
    indirect.program = ex->prog ? ex->prog->serial : 0;
    regular_device_bound(&indirect, REGULAR_DEVICE_DISPATCH_INDIRECT, 0);
    named_table_issued(ex);
    native_dispatch_issued(ex, OP_DISPATCH_IND);
    storage_images_written(ex, 1);
    physical_writer_dispatch_issued(ex, info, cs, other_writes, scratch_write.memory ? &scratch_write : NULL);
    vk_pass_mark_end(ex->cb, m);
    ex->recorded++;
    vk_mem_count(ip.cls, VK_MUSE_IND, sizeof(VkDispatchIndirectCommand));
    VK_MEM_BOUND(ip);
    if (vk_dump_armed) vk_dump_dispatch(ex, cs, p, info, &(p_dispatch){0, 0, 0, d->caller});
}

static void op_update_ub(VkExec *ex, const p_update_ub *u) {
    if (!u->size) return;
    VkMemSpan sp;
    if (!vk_mem_resolve(u->dst, u->size, &sp)) return warn_once(W_UB, "UpdateUniformBuffer to %#llx is not backed: dropped", (unsigned long long)u->dst);
    cb_res(ex);
    vk_exec_frame.ub_updates++;
    if (ex->in_pass) vk_exec_frame.ub_pass_breaks++;
    vk_exec_barrier(ex);   // earlier draws finished with the old contents
    VkBuffer b;
    VkDeviceSize o;
    memcpy(scratch(ex, u->size, &b, &o), u->data, u->size);
    VK_MEM_PICK(sp);
    VkRegularInlineUpdate native = inline_uniform_update_begin(ex, u, &sp);
    VkBufferCopy cp = {o, sp.offset, u->size};
    note_written(ex, u->dst, u->size, &sp);
    vkCmdCopyBuffer(ex->cb, b, sp.buffer, 1, &cp);
    vk_exec_graphics_effect_emitted(ex);
    commit_recorded_writes(ex);
    vk_mem_gpu_wrote(&sp, u->size);
    vk_usnap_drop(u->dst, u->size);
    ex->recorded++;
    vk_mem_count(sp.cls, VK_MUSE_GPU_WRITE, u->size);
    upd_note(ex, u, inline_uniform_update_issued(ex, native));
}

// ---- bind ops

static uint32_t bind_handles(uint64_t *dst, int cap, const p_bind_handles *b, const uint32_t *watch) {
    if (b->stage < 0 || b->stage >= 8 || b->first < 0 || b->first > cap || b->n < 0 || b->n > 32 || b->n > cap - b->first) {
        warn_once(W_BIND, "a bind of %d handles at %d of stage %d is out of range: ignored", b->n, b->first, b->stage);
        return 0;
    }
    uint32_t dirty = 0;
    for (int k = 0; k < b->n; k++) {
        int slot = b->first + k;
        if (dst[slot] == b->h[k]) continue;
        dst[slot] = b->h[k];
        if (watch) dirty |= watch[slot];
    }
    return dirty;
}

static void op_bind_program(VkExec *ex, const void *payload) {
    DrawCtx *const cx = ex->dc;
    (void)cx;
    const p_bind_program *b = payload;
    ex->prog = b->prog, ex->prog_stages = b->stages;
    cx->bind_gen++;
}

static void op_bind_state(VkExec *ex, const void *payload) {
    DrawCtx *const cx = ex->dc;
    (void)cx;
    const p_bind_state *b = payload;
    blend_st bs;
    switch (b->kind) {
    case 0:
        memcpy(&bs, b->bytes, sizeof bs);
        if (bs.target < 8) ex->pipe.blend[bs.target] = bs;
        break;
    case 1: memcpy(&ex->pipe.color, b->bytes, sizeof ex->pipe.color); break;
    case 2: memcpy(&ex->pipe.chmask, b->bytes, sizeof ex->pipe.chmask); break;
    case 3: memcpy(&ex->pipe.ms, b->bytes, sizeof ex->pipe.ms); break;
    case 4: memcpy(&ex->pipe.poly, b->bytes, sizeof ex->pipe.poly); break;
    case 5: memcpy(&ex->pipe.ds, b->bytes, sizeof ex->pipe.ds); break;
    case 6: memcpy(&ex->point_size, b->bytes, sizeof ex->point_size); break;
    }
}

static void op_bind_vattr(VkExec *ex, const void *payload) {
    DrawCtx *const cx = ex->dc;
    (void)cx;
    const p_bind_vattr *b = payload;
    if (b->first < 0 || b->n < 0 || b->first + b->n > 16) return;
    memset(ex->pipe.vattr, 0, sizeof ex->pipe.vattr);   // the new list replaces the old one
    memcpy(&ex->pipe.vattr[b->first], b->st, sizeof(uint32_t) * (size_t)b->n);
}

static void op_bind_vstream(VkExec *ex, const void *payload) {
    DrawCtx *const cx = ex->dc;
    (void)cx;
    const p_bind_vstream *b = payload;
    if (b->first < 0 || b->n < 0 || b->first + b->n > 16) return;
    memset(ex->pipe.vstream, 0, sizeof ex->pipe.vstream);
    memcpy(&ex->pipe.vstream[b->first], b->st, sizeof(vs_st) * (size_t)b->n);
}

static void op_bind_vbuf(VkExec *ex, const void *payload) {
    DrawCtx *const cx = ex->dc;
    (void)cx;
    const p_bind_vbuf *b = payload;
    if (b->first < 0 || b->n < 0 || b->first + b->n > 16) return;
    memcpy(&ex->vbuf[b->first], b->r, sizeof(NVNbufferRange) * (size_t)b->n);
}

static void op_bind_ubo(VkExec *ex, const void *payload) {
    DrawCtx *const cx = ex->dc;
    (void)cx;
    const p_bind_buf *b = payload;
    if (b->stage >= 0 && b->stage < 8 && b->index >= 0 && b->index < 18) {
        p_bind_buf *old = &ex->ubo[b->stage][b->index];
        if (old->addr != b->addr || old->size != b->size)
            cx->prep_dirty[VK_BR_GROUP_BUFFER] |= cx->prep_ubo[b->stage][b->index];
        *old = *b;
    }
    else if (b->index >= 18 && b->index < 64) {   // NVN2 has more banks than Maxwell's 18: say which, once each
        static uint64_t seen;
        if (!(__atomic_fetch_or(&seen, 1ull << b->index, __ATOMIC_RELAXED) >> b->index & 1))
            rt_log("vk: uniform buffer bind to index %d (bank %d), stage %d, %llu bytes: beyond Maxwell's banks, dropped",
                   b->index, b->index + 3, b->stage, (unsigned long long)b->size);
    }
    cx->bind_gen++;
}

static void op_bind_ssbo(VkExec *ex, const void *payload) {
    DrawCtx *const cx = ex->dc;
    (void)cx;
    const p_bind_buf *b = payload;
    if (b->stage >= 0 && b->stage < 8 && b->index >= 0 && b->index < 16) {
        p_bind_buf *old = &ex->ssbo[b->stage][b->index];
        if (old->addr != b->addr || old->size != b->size)
            cx->prep_dirty[VK_BR_GROUP_BUFFER] |= cx->prep_ssbo[b->stage][b->index];
        *old = *b;
    }
    if (b->stage >= NVN_STAGE_TASK && b->stage <= NVN_STAGE_MESH && b->index >= 0 && b->index < 16) {   // once per slot
        static uint32_t seen;
        uint32_t bit = 1u << (16 * (b->stage - NVN_STAGE_TASK) + b->index);
        if (!(__atomic_fetch_or(&seen, bit, __ATOMIC_RELAXED) & bit))
            rt_log("vk: storage buffer bind, stage %d slot %d: %#llx, %llu bytes", b->stage, b->index,
                   (unsigned long long)b->addr, (unsigned long long)b->size);
    }
    cx->bind_gen++;
}

static void op_bind_tex(VkExec *ex, const void *payload) {
    DrawCtx *const cx = ex->dc;
    (void)cx;
    const p_bind_handles *b = payload;
    cx->prep_dirty[VK_BR_GROUP_TEXTURE] |= bind_handles(b->stage >= 0 && b->stage < 8 ? ex->tex[b->stage] : NULL, 128, b,
                                  b->stage >= 0 && b->stage < 8 ? cx->prep_tex[b->stage] : NULL);
    ex->tex_serial++;
    cx->bind_gen++;
}

static void op_bind_samp(VkExec *ex, const void *payload) {
    DrawCtx *const cx = ex->dc;
    (void)cx;
    const p_bind_handles *b = payload;
    bind_handles(b->stage >= 0 && b->stage < 8 ? ex->samp[b->stage] : NULL, 128, b, NULL);
}

static void op_bind_img(VkExec *ex, const void *payload) {
    DrawCtx *const cx = ex->dc;
    (void)cx;
    const p_bind_handles *b = payload;
    cx->prep_dirty[VK_BR_GROUP_BUFFER] |= bind_handles(b->stage >= 0 && b->stage < 8 ? ex->img[b->stage] : NULL, 32, b,
                                  b->stage >= 0 && b->stage < 8 ? cx->prep_img[b->stage] : NULL);
    ex->tex_serial++;   // the shader memo's handle check (feedback_scan reads only textures: a rescan at most)
    cx->bind_gen++;
}

static void op_push_cc(VkExec *ex, const void *payload) {
    DrawCtx *const cx = ex->dc;
    (void)cx;
    const p_push_cc *p = payload;
    if (p->offset + (uint64_t)p->size <= sizeof ex->cs_push) memcpy(ex->cs_push + p->offset, p->data, p->size);
    cx->bind_gen++;   // storage buffers may come from these words (push_ptr)
}

static void op_draw_impl(VkExec *ex, uint32_t op, const void *payload) {
    switch (op) {
    case OP_BIND_PROGRAM: op_bind_program(ex, payload); break;
    case OP_BIND_STATE: op_bind_state(ex, payload); break;
    case OP_BIND_VATTR: op_bind_vattr(ex, payload); break;
    case OP_BIND_VSTREAM: op_bind_vstream(ex, payload); break;
    case OP_BIND_VBUF: op_bind_vbuf(ex, payload); break;
    case OP_BIND_UBO: op_bind_ubo(ex, payload); break;
    case OP_BIND_SSBO: op_bind_ssbo(ex, payload); break;
    case OP_BIND_TEX: op_bind_tex(ex, payload); break;
    case OP_BIND_SAMP: op_bind_samp(ex, payload); break;
    case OP_BIND_IMG: op_bind_img(ex, payload); break;
    case OP_UPDATE_UB: op_update_ub(ex, payload); break;
    case OP_PUSH_CC: op_push_cc(ex, payload); break;
    case OP_DRAW: op_draw(ex, payload); break;
    case OP_DRAW_MESH: op_draw_mesh(ex, payload); break;
    case OP_DRAW_MESH_IND: op_draw_mesh_ind(ex, payload); break;
    case OP_DRAW_IDX: op_draw_idx(ex, payload); break;
    case OP_DISPATCH: op_dispatch(ex, payload); break;
    case OP_DRAW_IDX_IND: op_draw_idx_ind(ex, payload); break;
    case OP_DISPATCH_IND: op_dispatch_ind(ex, payload); break;
    default: rt_fatal("vk: op %s is not a draw op", nvn_op_name(op));
    }
}


#include "vk_exec_state.h"

static int replay_op_timing(void) {
    static int on = -1;
    if (on < 0) on = cfg_bool("NX2NAVI_REPLAY_TIME");
    return on;
}

// The execution plan selects the operation handler once. Compiled state blocks use precomputed writes; individual
// handlers retain their ordinary validation. Publication and optional per-operation timing boundaries are unchanged.
#if NX2NAVI_REPLAY_WORK
static unsigned work_kind(uint32_t op) {
    switch (op) {
    case OP_DRAW_MESH: case OP_DRAW_MESH_IND: return RWT_KIND_MESH;
    case OP_DISPATCH: case OP_DISPATCH_IND: return RWT_KIND_COMPUTE;
    case OP_UPDATE_UB: return RWT_KIND_UPDATE;
    default: return RWT_KIND_DRAW;
    }
}
#define WORK_HANDLER_0(op) ((void)0)
#define WORK_HANDLER_1(op) RWT_DRAW(work_draw_scope, work_kind(op))
#define WORK_HANDLER(drawing, op) WORK_HANDLER_##drawing(op)
#else
#define WORK_HANDLER(drawing, op) ((void)0)
#endif

#define EXEC_HANDLER(name, body, opcode, drawing) \
    static void prepared_##name(VkExec *ex, const void *payload) { \
        if (!ex->dc) ex->dc = dc; \
        if ((drawing) && !table_capacity_preflight(ex, opcode)) return; \
        RESOURCE_IMAGE_SCOPE(image_writes, ex->fence); \
        WORK_HANDLER(drawing, opcode); \
        int batch = (drawing) && resource_prep_mode() ? rec_batch_begin(ex->cb) : 0; \
        int timed = replay_op_timing(); \
        uint64_t t0 = timed ? plat_now_ns() : 0; \
        body; \
        if (drawing) { cpu_sample_draw_end_attempt(ex->dc); cancel_unrecorded_writes(ex); } \
        if (batch) rec_batch_end(batch); \
        if (timed) perf_replay_op_at((drawing) ? PERF_RP_DRAW : PERF_RP_BIND, opcode, plat_now_ns() - t0); \
    }
EXEC_HANDLER(op_bind_program, op_bind_program(ex, payload), OP_BIND_PROGRAM, 0)
EXEC_HANDLER(op_bind_state, op_bind_state(ex, payload), OP_BIND_STATE, 0)
EXEC_HANDLER(op_bind_vattr, op_bind_vattr(ex, payload), OP_BIND_VATTR, 0)
EXEC_HANDLER(op_bind_vstream, op_bind_vstream(ex, payload), OP_BIND_VSTREAM, 0)
EXEC_HANDLER(op_bind_vbuf, op_bind_vbuf(ex, payload), OP_BIND_VBUF, 0)
EXEC_HANDLER(op_bind_ubo, op_bind_ubo(ex, payload), OP_BIND_UBO, 0)
EXEC_HANDLER(op_bind_ssbo, op_bind_ssbo(ex, payload), OP_BIND_SSBO, 0)
EXEC_HANDLER(op_bind_tex, op_bind_tex(ex, payload), OP_BIND_TEX, 0)
EXEC_HANDLER(op_bind_samp, op_bind_samp(ex, payload), OP_BIND_SAMP, 0)
EXEC_HANDLER(op_bind_img, op_bind_img(ex, payload), OP_BIND_IMG, 0)
EXEC_HANDLER(op_push_cc, op_push_cc(ex, payload), OP_PUSH_CC, 0)
EXEC_HANDLER(op_draw, op_draw(ex, payload), OP_DRAW, 1)
EXEC_HANDLER(op_draw_idx, op_draw_idx(ex, payload), OP_DRAW_IDX, 1)
EXEC_HANDLER(op_draw_idx_ind, op_draw_idx_ind(ex, payload), OP_DRAW_IDX_IND, 1)
EXEC_HANDLER(op_draw_mesh, op_draw_mesh(ex, payload), OP_DRAW_MESH, 1)
EXEC_HANDLER(op_draw_mesh_ind, op_draw_mesh_ind(ex, payload), OP_DRAW_MESH_IND, 1)
EXEC_HANDLER(op_dispatch, op_dispatch(ex, payload), OP_DISPATCH, 1)
EXEC_HANDLER(op_dispatch_ind, op_dispatch_ind(ex, payload), OP_DISPATCH_IND, 1)
EXEC_HANDLER(op_update_ub, op_update_ub(ex, payload), OP_UPDATE_UB, 1)
#undef EXEC_HANDLER

NvnExecFn vk_exec_draw_prepared_handler(uint32_t opcode) {
    switch (opcode) {
    case OP_BIND_PROGRAM: return prepared_op_bind_program;
    case OP_BIND_STATE: return prepared_op_bind_state;
    case OP_BIND_VATTR: return prepared_op_bind_vattr;
    case OP_BIND_VSTREAM: return prepared_op_bind_vstream;
    case OP_BIND_VBUF: return prepared_op_bind_vbuf;
    case OP_BIND_UBO: return prepared_op_bind_ubo;
    case OP_BIND_SSBO: return prepared_op_bind_ssbo;
    case OP_BIND_TEX: return prepared_op_bind_tex;
    case OP_BIND_SAMP: return prepared_op_bind_samp;
    case OP_BIND_IMG: return prepared_op_bind_img;
    case OP_PUSH_CC: return prepared_op_push_cc;
    case OP_DRAW: return prepared_op_draw;
    case OP_DRAW_IDX: return prepared_op_draw_idx;
    case OP_DRAW_IDX_IND: return prepared_op_draw_idx_ind;
    case OP_DRAW_MESH: return prepared_op_draw_mesh;
    case OP_DRAW_MESH_IND: return prepared_op_draw_mesh_ind;
    case OP_DISPATCH: return prepared_op_dispatch;
    case OP_DISPATCH_IND: return prepared_op_dispatch_ind;
    case OP_UPDATE_UB: return prepared_op_update_ub;
    default: return NULL;
    }
}

// The last executed list's draws as " <position banks>/<changed banks>:<draws>" (bit n: cn), for NX2NAVI_MV_CHECK's lines.
const char *vk_mvobj_frame_masks(void) { return fm_last; }

// NX2NAVI_REPLAY_TIME (default 0, off): times each op so the frame-time summary can say how the replay splits between
// draws, binds and transfers. The clock reads cost a fraction of a millisecond a frame, which is why it is off by
// default and why the wrapper is the only thing between the walk and the switch.
static int op_is_draw(uint32_t op) {
    switch (op) {
    case OP_DRAW: case OP_DRAW_IDX: case OP_DRAW_IDX_IND:
    case OP_DISPATCH: case OP_DISPATCH_IND:
    case OP_DRAW_MESH: case OP_DRAW_MESH_IND:
    case OP_UPDATE_UB:
        return 1;
    default:
        return 0;
    }
}

void vk_exec_op_draw(VkExec *ex, uint32_t op, const void *payload) {
    if (!ex->dc) ex->dc = dc;
    int drawing = op_is_draw(op);
    if (drawing && !table_capacity_preflight(ex, op)) return;
    RESOURCE_IMAGE_SCOPE(image_writes, ex->fence);
    static int on = -1;
    if (on < 0) on = cfg_bool("NX2NAVI_REPLAY_TIME");
    RWT_MAYBE_DRAW(work_draw_scope, drawing, work_kind(op));
    int batch = drawing && resource_prep_mode() ? rec_batch_begin(ex->cb) : 0;
    uint64_t t0 = on ? plat_now_ns() : 0;
    op_draw_impl(ex, op, payload);
    if (drawing) { cpu_sample_draw_end_attempt(ex->dc); cancel_unrecorded_writes(ex); }
    if (batch) rec_batch_end(batch);    // implementation early returns rejoin here; pure state ops have no scope
    if (on) perf_replay_op_at(drawing ? PERF_RP_DRAW : PERF_RP_BIND, op, plat_now_ns() - t0);
}

// NX2NAVI_TRACE=perf "mem: sizes" (perf.c): the image view cache (under the texture lock), the spare descriptor pools
// and transient chunks, and the continuations held for event order.
static int descriptor_image_order(const void *left, const void *right) {
    const uintptr_t a = *(const uintptr_t *)left, b = *(const uintptr_t *)right;
    return (a > b) - (a < b);
}

void vk_exec_descriptor_census(uint64_t frame) {
    if (!plat_mutex_trylock(&pool_mt)) return;
    unsigned base = PL.dpool != VK_NULL_HANDLE;
    if (PL.direct_admits || PL.direct_refused)
        rt_log("vk: direct named banks: allocated=%u admitted=%llu used=%llu refused=%llu",
               (unsigned)__builtin_popcount(PL.direct_mask), (unsigned long long)PL.direct_admits,
               (unsigned long long)PL.direct_used, (unsigned long long)PL.direct_refused);
    unsigned overflow = 0, held = 0;
    for (int i = 0; i < PL.nsets; ++i) {
        overflow += PL.overflow[i] != VK_NULL_HANDLE;
        held += __atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE) != 0;
    }
    const unsigned sets = (base ? PL.regular_sets : 0) + overflow;
    const unsigned overflow_high = PL.overflow_high, held_high = PL.held_high;
    const uint64_t prefixes = PL.descriptor_prefixes;
    uint32_t views = 0, owners = 0, active = named_table.installed ? named_table.live : 0;
    for (uint32_t bits = active ? named_table.kinds : 0; bits; bits &= bits - 1)
        views += named_table.native_by_kind[__builtin_ctz(bits)];
    uintptr_t *images = views ? malloc((size_t)views * sizeof *images) : NULL;
    if (images) {
        uint32_t count = 0;
        for (uint32_t bits = named_table.kinds; bits; bits &= bits - 1) {
            const VkImage *entries = PL.image + (size_t)__builtin_ctz(bits) * VK_POOL_TEX;
            for (uint32_t id = 0; id < VK_POOL_TEX; ++id) if (entries[id]) images[count++] = (uintptr_t)entries[id];
        }
        qsort(images, count, sizeof *images, descriptor_image_order);
        for (uint32_t i = 0; i < count; ++i) owners += !i || images[i] != images[i - 1];
        free(images);
    }
    plat_mutex_unlock(&pool_mt);
    rt_log("resource-core opaque-descriptor-pools frame=%llu handles=%u overflow=%u sets=%u held=%u "
           "overflow_high=%u held_high=%u prefixes=%llu named_active=%u named_views=%u named_images=%u",
           (unsigned long long)frame, base + overflow, overflow, sets, held, overflow_high, held_high,
           (unsigned long long)prefixes, active, views, owners);
}

void vk_exec_sizes(PerfSizes *s) {
    vk_texture_lock();
    uint64_t views = view_of.n, imgs = views_by_image.n;
    vk_texture_unlock();
    plat_mutex_lock(&spare_lock);
    uint64_t sp = (uint64_t)nspare_pool, sc = (uint64_t)nspare_chunk, scratch_bytes = 0;
    for (int i = 0; i < nspare_chunk; ++i) scratch_bytes += spare_chunk[i].size;
    plat_mutex_unlock(&spare_lock);
    perf_size(s, "image views", views, 0, PERF_SIZE_NONE);
    perf_size(s, "images with views", imgs, 0, PERF_SIZE_NONE);
    perf_size(s, "spare descriptor pools", sp, SPARE_POOLS, PERF_SIZE_NONE);
    perf_size(s, "spare transient chunks", sc, SPARE_CHUNKS, scratch_bytes);
    perf_size(s, "held continuations", (uint64_t)vk_exec_held(), 36, PERF_SIZE_NONE);
    uint64_t contexts=1+__atomic_load_n(&prepared_context_count,__ATOMIC_RELAXED);
    perf_size(s,"effect dependency memos",__atomic_load_n(&effect_memo_live_slots,__ATOMIC_RELAXED),
        contexts*EFFECT_MEMO_SLOTS,__atomic_load_n(&effect_memo_live_bytes,__ATOMIC_RELAXED));
}

// ---- complete ordered output declarations and immutable shader inputs

static void effect_emit_to(EffectDeclaration *d, uint64_t addr, uint64_t size, RcRegistryWriterKind kind,
                           VkImage image, uint32_t slot) {
    vk_native_effect_note_typed(d->native_effects, addr, size, image, slot, kind, slot ? VN_OUT_OBS_STORAGE_IMAGE :
        kind == RC_REGISTRY_IMAGE ? VN_OUT_OBS_IMAGE : VN_OUT_OBS_BUFFER);
    if(!size || nvn_gpu_only(addr)) return;
    if(size>UINT64_MAX-addr) addr=0,size=UINT64_MAX;
    RcSourceRange range={1,addr,size};resource_effects_add(d->commands,range,range,kind);
}
static void effect_emit(void *context,uint64_t addr,uint64_t size,RcRegistryWriterKind kind) {
    effect_emit_to(context, addr, size, kind, VK_NULL_HANDLE, 0);
}

static void effect_trace_whole_image(VkExec *ex, const EffectDeclaration *d, const char *reason, int stage) {
    const char *trace = cfg_get("NX2NAVI_TEXTURE_FRONTIER_TRACE");
    if (!trace || (strcmp(trace, "1") && strcmp(trace, "2"))) return;
    // Resource declarations are made on the submission owner before recording is handed to workers.
    static uint64_t trace_frame;
    static unsigned traces;
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (frame != trace_frame) trace_frame = frame, traces = 0;
    if (traces++ >= 8) return;
    rt_log("texture frontier whole-image declaration frame=%llu scene=%llu ordinal=%llu opcode=%u program=%llu stage=%d reason=%s",
        (unsigned long long)frame, (unsigned long long)d->position.scene, (unsigned long long)d->position.ordinal,
        d->opcode, (unsigned long long)d->program_serial, stage, reason);
    if (*trace == '2' && !strcmp(reason, "shader-pending")) {
        uint64_t started = kern_now_ns();
        int present = 0, pending = 0;
        const GfxShader *probe = shader_for(ex, stage, &present, &pending, 1);
        uint64_t elapsed = kern_now_ns() - started;
        uint32_t textures = 0, images = 0;
        if (probe) gfx_shader_slot_dependencies(probe, &textures, &images);
        rt_log("texture frontier shader probe scene=%llu ordinal=%llu program=%llu stage=%d ns=%llu state=%s "
               "writes=%u complete=%d queried_tex=%#x queried_img=%#x",
               (unsigned long long)d->position.scene, (unsigned long long)d->position.ordinal,
               (unsigned long long)d->program_serial, stage, (unsigned long long)elapsed,
               pending ? "pending" : present && probe ? "ready" : "unavailable",
               probe ? gfx_shader_guest_writes(probe) : RC_EFFECT_WRITES_UNKNOWN,
               probe && gfx_shader_write_inventory_complete(probe), textures, images);
    }
}
static void effect_opaque(EffectDeclaration *d) {
    d->native_effects->unknown = 1;
    resource_effects_opaque(d->commands);
}
static void effect_texture(EffectDeclaration *d,const tex_t *t) {
    if(t) effect_emit(d,(uint64_t)(uintptr_t)t->mem,t->L.size,RC_REGISTRY_IMAGE);
}

// The GPU-only address window is outside every host backing map. Pool topology is sufficient to
// validate these projections. Authored origins and per-operation registry claims remain distinct.
static int effect_target_projection(EffectDeclaration *d, VkExec *ex) {
    VkNativeEffectSet *effects = d->native_effects;
    DrawTargetProjection *saved = &ex->dc->target_projection;
    DrawTargetRange ranges[9];
    uint32_t count = 0;
    for (int i = 0; i <= 8; ++i) {
        const tex_t *target = i == 8 ? ex->rt.depth : i < ex->rt.n ? ex->rt.color[i] : NULL;
        if (!target || !target->L.size) continue;
        const uint64_t addr = (uintptr_t)target->mem, size = target->L.size;
        if (!nvn_gpu_only(addr) || size - 1 > UINT64_MAX - addr || !nvn_gpu_only(addr + size - 1))
            return 0;
        ranges[count++] = (DrawTargetRange){addr, size};
    }
    if (!count) return 1;
    if (saved->topology == effects->topology && saved->target_count == count &&
        !memcmp(saved->targets, ranges, count * sizeof ranges[0]) &&
        vk_native_effect_topology_current(effects->topology)) {
        effects->count = saved->extent_count;
        memcpy(effects->extents, saved->extents, saved->extent_count * sizeof effects->extents[0]);
        VkNativeEffectOrigins *origins = effects->origins;
        for (uint32_t i = 0; i < count; ++i)
            origins->items[i] = (VkNativeEffectOrigin){ranges[i].address, ranges[i].size,
                VK_NULL_HANDLE, 0, RC_REGISTRY_IMAGE, VN_OUT_OBS_IMAGE};
        origins->count = count;
        return 1;
    }
    for (uint32_t i = 0; i < count; ++i)
        vk_native_effect_note_typed(effects, ranges[i].address, ranges[i].size, VK_NULL_HANDLE,
                                    0, RC_REGISTRY_IMAGE, VN_OUT_OBS_IMAGE);
    // Each projection checked this revision while holding the pool lock. If any check failed,
    // the conservative declaration must reach the registry without replacing a valid template.
    if (!effects->unknown) {
        saved->topology = effects->topology;
        saved->target_count = count;
        saved->extent_count = effects->count;
        memcpy(saved->targets, ranges, count * sizeof ranges[0]);
        memcpy(saved->extents, effects->extents, effects->count * sizeof effects->extents[0]);
    }
    return 1;
}

static int effect_tensor_outputs(EffectDeclaration *d,VkExec *ex) {
    // Other AA substitutions have their own output selection. Keep their conservative declaration until that
    // path also supplies an exact capture. Settings and program replacement retain their existing replay guards.
    if(!rt_knob("CS_FALLBACK","1") ||
       (vk_aa_mode()!=VK_AA_GAME && vk_aa_role(cs_guest_hash(ex->prog))!=VK_AA_ROLE_NONE))return 0;
    // Native replacement already waits for earlier hooks/recording before modifying scene outputs. Establish
    // that order before selecting the immutable output inventory, without holding texture or pool locks.
    vk_exec_turn();
    EffectFallbackCapture candidate={0};
    RESOURCE_IMAGE_SCOPE(preparation,ex->fence);
    vk_texture_lock();
    int slot=-1,has_view=0;view_t view={0};
    const VkTexImage *selected=fallback_destination_locked(ex,&slot);
    int valid=selected && !vk_texture_deferred() && slot>=0 &&
        vk_texture_effect_image(NVN_HANDLE_TEX(ex->img[NVN_STAGE_CS][slot]),0,
            &candidate.output,&view,&has_view,&candidate.size)>0;
    valid=valid && candidate.output.image && candidate.size && candidate.output.addr<=UINT64_MAX-candidate.size;
    vk_texture_unlock();
    if(!valid || !vk_dlaa_scene_effects(&candidate.scene))return 0;
    EffectFallbackCapture *capture=malloc(sizeof *capture);
    if(!capture)return 0;
    *capture=candidate;d->fallback=capture;
    effect_emit(d,candidate.output.addr,candidate.size,RC_REGISTRY_IMAGE);
    for(unsigned i=0;i<2;i++)if(candidate.scene.ranges[i].size)
        effect_emit(d,candidate.scene.ranges[i].offset,candidate.scene.ranges[i].size,RC_REGISTRY_IMAGE);
    // The replacement's buffers, scratch images, motion fields and reconstruction outputs are backend-private.
    // Only this destination and the captured scene borders can write guest resource storage.
    return 1;
}
static void effect_gpa_append(EffectDeclaration *d,uint64_t addr,uint64_t size) {
    if(!size || size>UINT64_MAX-addr) {d->gpa_unknown=1;return;}
    void *p=realloc(d->gpa_effects,(size_t)(d->gpa_count+1)*sizeof *d->gpa_effects);
    if(!p) rt_fatal("resource effects: GPA range allocation failed");
    d->gpa_effects=p;d->gpa_effects[d->gpa_count++]=(VkGpaEffectRange){addr,size};
}
static int effect_storage_whole(EffectStorageCapture *v,uint64_t *size) {
    // Only enabled robustBufferAccess2 bounds unknown writes to the descriptor's rounded range. Core robustness
    // permits writes elsewhere in the underlying allocation. The descriptor itself remains unchanged.
    uint64_t alignment=vk_caps.storage_write_alignment;
    if(!v || !v->written || !alignment || (alignment&(alignment-1)) ||
       v->descriptor.buffer!=v->span.buffer || v->descriptor.offset!=v->span.offset ||
       v->descriptor.offset%alignment || v->descriptor.range!=v->size ||
       !v->size || v->size>UINT64_MAX-(alignment-1))return 0;
    uint64_t rounded=(v->size+alignment-1)&~(alignment-1);
    if(rounded>v->span.avail || rounded>UINT64_MAX-v->addr)return 0;
    *size=rounded;return 1;
}
static int effect_output_ranges_valid(EffectInputCapture *c,RcEffectRange *ranges,size_t count) {
    for(size_t i=0;i<count;i++) {
        RcEffectRange *r=&ranges[i];
        if(r->kind==RC_EFFECT_SSBO_WHOLE) {
            EffectStorageCapture *v=effect_storage_find(c,r->set,r->binding);
            uint64_t size;
            // GPA-table and transformed internal bindings never acquire ordinary storage captures.
            if(r->begin || r->size || !effect_storage_whole(v,&size))return 0;
            r->kind=RC_EFFECT_SSBO;r->size=size;v->authority_size=size;
        }
        if(r->kind!=RC_EFFECT_SSBO && r->kind!=RC_EFFECT_GPA)return 0;
        if(!r->size || r->size>UINT64_MAX-r->begin) return 0;
        uint64_t address=r->begin;
        if(r->kind==RC_EFFECT_SSBO) {
            EffectStorageCapture *v=effect_storage_find(c,r->set,r->binding);
            if(!v || !v->written || r->begin>v->authority_size || r->size>v->authority_size-r->begin) return 0;
            address=v->addr+r->begin;
        }
        // A readonly declaration is not enough: another binding or a physical store can alias the captured input.
        // Such a shader may observe its own writes, so replacing that input with an immutable prefix is invalid.
        for(uint32_t j=0;j<c->storage_count;j++) {
            EffectStorageCapture *input=&c->storage[j];
            if(input->immutable && address<input->addr+input->descriptor.range && input->addr<address+r->size)return 0;
        }
    }
    return 1;
}
static int effect_capture_indices(EffectDeclaration *d,VkExec *ex,const p_draw_idx *draw) {
    if(d->index_captured)return 1;
    if(draw->itype!=NVN_INDEX_TYPE_UNSIGNED_SHORT && draw->itype!=NVN_INDEX_TYPE_UNSIGNED_INT)return 0;
    uint32_t width=1u<<draw->itype;
    if(draw->count<=0 || (uint64_t)draw->count>CHUNK_BYTES/width)return 0;
    uint64_t bytes=(uint64_t)draw->count*width,addr=draw->ibuf;
    RcRegistryPosition read={d->position.scene,d->position.ordinal-1};
    RcSourceRange range={1,addr,bytes};
    uint64_t authority=rc_registry_authority_epoch(rc_registry_runtime());
    if(!authority || !addr || bytes>UINT64_MAX-addr || rc_registry_read_range_at(rc_registry_runtime(),range,read)!=RC_REGISTRY_OK)return 0;
    VkDescriptorBufferInfo snap;VkUsnapLease lease;const uint8_t *src=NULL;
    int snapped=vk_usnap_find_lease(addr,bytes,1,&snap,&lease),held=0;
    uint64_t mapping=0,protection=0;
    if(snapped && vk_usnap_map())src=vk_usnap_map()+snap.offset;
    if(!src) {
        VkMemSpan span;
        if(!vk_mem_lookup(addr,bytes,&span) || !vk_mem_cpu_visible_span(&span,addr,bytes))return 0;
        for(uint64_t p=addr&~((1ull<<21)-1);p<addr+bytes;p+=1ull<<21)
            if(!mem_freeze(p) || !mem_frozen_stable(p))return 0;
        protection=mem_protection_serial();mapping=mem_mapping_serial();
        if(!mapping || !protection || !(held=mem_read_hold(addr,bytes)))return 0;
        src=(const uint8_t *)(uintptr_t)addr;
    }
    VkBuffer buffer;VkDeviceSize offset;uint8_t *copy=scratch(ex,bytes,&buffer,&offset);memcpy(copy,src,(size_t)bytes);
    int valid=snapped?vk_usnap_lease_valid(&lease):mem_mapping_range_unchanged(addr,bytes,mapping) && mem_protection_range_unchanged(addr,bytes,protection);
    if(held)mem_read_release();
    if(!valid || authority!=rc_registry_authority_epoch(rc_registry_runtime()) ||
       rc_registry_read_range_at(rc_registry_runtime(),range,read)!=RC_REGISTRY_OK)return 0;
    uint32_t lo=UINT32_MAX,hi=0;int found=0;
    uint32_t restart=width==2?UINT16_MAX:UINT32_MAX;
    int restart_enabled=restart_for(ex,draw->prim,draw->itype);
    for(int i=0;i<draw->count;i++) {
        uint32_t v=0;memcpy(&v,copy+(size_t)i*width,width);
        if(restart_enabled && v==restart)continue;
        int64_t vertex=(int64_t)v+draw->base_vertex;
        if(vertex<0 || vertex>UINT32_MAX)return 0;
        if((uint32_t)vertex<lo)lo=(uint32_t)vertex;if((uint32_t)vertex>hi)hi=(uint32_t)vertex;found=1;
    }
    if(!found)return 0;
    d->regular_index_owner = cb_res(ex);
    d->regular_index_storage = d->regular_index_owner->chunks[d->regular_index_owner->nchunks-1].use;
    d->indices=(VkDescriptorBufferInfo){buffer,offset,bytes};d->vertex_lo=lo;d->vertex_hi=hi;d->index_captured=1;d->index_addr=addr;return 1;
}
// Capture only direct image dependencies of specialization, plus the stage's writable images. The selected image
// and registration view survive slot replacement; no Vulkan view is selected until final shader reflection agrees.
static int effect_stage_image_inputs(EffectDeclaration *d,VkExec *ex,int st,const GfxShader *shader,
                                     uint32_t queried,GfxShaderAnswers *answers) {
    const GfxShaderRes *images,*textures;
    int ni=gfx_shader_resources(shader,GFX_RES_IMG,&images),nt=gfx_shader_resources(shader,GFX_RES_TEX,&textures);
    if(queried)for(int i=0;i<nt;i++)if(textures[i].pool)return -2;
    uint32_t covered=0;
    for(int i=0;i<ni;i++) {
        const GfxShaderRes *r=&images[i];uint32_t n=r->count?r->count:1;
        for(uint32_t k=0;k<n;k++) {
            int slot=r->slot+(int)k;
            if(slot>=0 && slot<32 && (queried&(1u<<slot))) {
                if(r->pool || (r->type&0xff)==2)return -2;
                covered|=1u<<slot;
            }
        }
    }
    if(covered!=queried)return -2;
    const uint8_t *ctl,*code;uint32_t length;
    if(queried && !find_stage(ex->dc,ex->prog,st,&ctl,&code,&length))return -2;
    RESOURCE_IMAGE_SCOPE(preparation,ex->fence);
    vk_texture_lock();
    if(queried && !answers_for(ex,st,ctl,queried,answers)){vk_texture_unlock();return -1;}
    // Writable peers establish their final backing before readonly views of the same image are captured.
    for(int pass=0;pass<2;pass++)for(int i=0;i<ni;i++) {
        const GfxShaderRes *r=&images[i];int written=!!(r->flags&4);
        if(written!=(pass==0))continue;
        uint32_t count=r->count?r->count:1;
        for(uint32_t k=0;k<count;k++) {
            int slot=r->slot+(int)k;
            int dependency=slot>=0 && slot<32 && (queried&(1u<<slot));
            if(!written && !dependency)continue;
            if((r->type&0xff)==2){vk_texture_unlock();return -2;}
            uint64_t handle=slot>=0 && slot<32?ex->img[st][slot]:0;
            void *memory=realloc(d->images,(size_t)(d->image_count+1)*sizeof *d->images);
            if(!memory)rt_fatal("resource effects: image capture allocation failed");
            d->images=memory;EffectImageCapture *c=&d->images[d->image_count++];
            *c=(EffectImageCapture){.resource=r,.handle=handle,.stage=st,.slot=slot,.written=written};
            int result=0;
            if(handle)result=written?vk_texture_effect_image(NVN_HANDLE_TEX(handle),r->exact,&c->image,&c->view,&c->has_view,&c->size)
                :vk_texture_effect_sample(NVN_HANDLE_TEX(handle),r->exact,&c->image,&c->view,&c->has_view,&c->size);
            if(result<0){vk_texture_unlock();return -1;}
            if(result>0 && dependency) {
                answers->img_type[slot]=(uint8_t)gfx_type_of(&c->image,&c->view,c->has_view);
                VkFormat format=VK_FORMAT_UNDEFINED;answers->img_format[slot]=0;
                if(c->has_view && c->view.set_format && int_view_format(c->view.format,&format) &&
                   texel_bytes(format)==texel_bytes(c->image.format) && texel_bytes(format))
                    answers->img_format[slot]=(uint8_t)int_view_format(c->view.format,NULL);
            }
        }
    }
    vk_texture_unlock();return 1;
}
static int effect_stage_image_views(EffectDeclaration *d,VkExec *ex,int st,const GfxShader *shader,
                                    uint32_t first,uint32_t queried) {
    const GfxShaderRes *images;int ni=gfx_shader_resources(shader,GFX_RES_IMG,&images);
    for(uint32_t i=first;i<d->image_count;i++)d->images[i].resource=NULL;
    for(int i=0;i<ni;i++) {
        const GfxShaderRes *r=&images[i];uint32_t n=r->count?r->count:1;
        for(uint32_t k=0;k<n;k++) {
            int slot=r->slot+(int)k,written=!!(r->flags&4);
            if(!written && !(slot>=0 && slot<32 && (queried&(1u<<slot))))continue;
            EffectImageCapture *found=NULL;
            for(uint32_t j=first;j<d->image_count;j++)if(!d->images[j].resource && d->images[j].stage==st &&
                d->images[j].slot==slot && d->images[j].written==written){found=&d->images[j];break;}
            if(!found || (r->type&0xff)==2 || (r->exact && found->image.skip))return 0;
            found->resource=r;
        }
    }
    // A changed output set is never accepted using a subset of the initial reflection.
    for(uint32_t i=first;i<d->image_count;i++)if(!d->images[i].resource)return 0;
    vk_texture_lock();
    for(uint32_t i=first;i<d->image_count;i++) {
        EffectImageCapture *c=&d->images[i];const GfxShaderRes *r=c->resource;
        VkTexImage image=c->image;
        if(image.image && !vk_texture_image_live_locked(&image))image.gone=1;
        VkImageView view=image.image?get_view(ex,&image,&c->view,c->has_view,r->type,1):VK_NULL_HANDLE;
        if(!view){c->image.image=VK_NULL_HANDLE;dummies_init();view=storage_dummy(dummy_index(res_view_type(r->type),(r->type&0x200)!=0),r->format);}
        c->descriptor=(VkDescriptorImageInfo){.imageView=view,.imageLayout=VK_IMAGE_LAYOUT_GENERAL};
    }
    vk_texture_unlock();return 1;
}
static void effect_stage(EffectDeclaration *d,VkExec *ex,int st,uint32_t op,const void *payload) {
    uint32_t first_image=d->image_count;int attempt=0;
    const int range_trace = st == NVN_STAGE_MESH && op == OP_DRAW_MESH_IND && effect_range_trace(d);
    const char *trace_compat = "shader-compatibility";
retry:
    int present=0,pending=0;
    const GfxShader *shader=shader_for(ex,st,&present,&pending,0);
    if(!present) {
        if (range_trace) d->range_trace_gate = "shader-absent";
        return;
    }
    if(!shader || pending) {
        fallback_writer_shader(d, st, NULL, pending ? VK_FALLBACK_SHADER_PENDING : VK_FALLBACK_SHADER_UNAVAILABLE, 2);
        if (range_trace) d->range_trace_gate = pending ? "shader-pending" : "shader-unavailable";
        if(pending)effect_stats.shader_pending++;
        else if(vk_texture_deferred())effect_stats.shader_answers_deferred++;
        else effect_stats.shader_failed++;
        effect_trace_whole_image(ex, d, pending ? "shader-pending" :
            vk_texture_deferred() ? "shader-answers-deferred" : "shader-unavailable", st);
        effect_stats.shader_unknown++;d->gpa_unknown=1;
        effect_emit(d,0,UINT64_MAX,RC_REGISTRY_BUFFER);effect_emit(d,0,UINT64_MAX,RC_REGISTRY_IMAGE);return;
    }
    uint32_t queried_tex,queried_img;
    gfx_shader_slot_dependencies(shader,&queried_tex,&queried_img);
    // Dynamic sampled-type, bindless and transformed clone paths retain ordinary replay until their exact
    // substitution identities participate. The installed corpus's dependencies are direct storage-image formats.
    if(queried_tex || (vk_ctx()->mesh_fallback && (st==NVN_STAGE_TASK || st==NVN_STAGE_MESH))) {
        trace_compat = queried_tex ? "shader-texture-dependency" : "transformed-mesh";
        goto compatibility;
    }
    uint32_t write_class=gfx_shader_guest_writes(shader);
    if((write_class&RC_EFFECT_WRITES_UNKNOWN) || !gfx_shader_write_inventory_complete(shader)) {
        trace_compat = "shader-write-inventory";
        goto compatibility;
    }
    if(write_class || queried_img) {
        trace_compat = "shader-image-inputs";
        GfxShaderAnswers actual_answers={0};
        int prepared=effect_stage_image_inputs(d,ex,st,shader,queried_img,&actual_answers);
        if(prepared!=1) {
            if(prepared==-1 && attempt++==0){d->image_count=first_image;vk_texture_deferred_take();vk_exec_turn();goto retry;}
            goto compatibility;
        }
        if(queried_img) {
            // Never compile under the texture lock. These answers belong to the captured images/views, not to a
            // mutable registration which the recording worker could see later.
            shader=shader_for_resolve_answers(ex,st,&present,&pending,0,&actual_answers);
            if(!shader || pending)goto compatibility;
            uint32_t next_tex,next_img;gfx_shader_slot_dependencies(shader,&next_tex,&next_img);
            if(next_tex || next_img!=queried_img) {
                if(attempt++==0){d->image_count=first_image;vk_texture_deferred_take();vk_exec_turn();goto retry;}
                goto compatibility;
            }
            const GfxShaderRes *textures;int nt=gfx_shader_resources(shader,GFX_RES_TEX,&textures);
            for(int i=0;i<nt;i++)if(textures[i].pool)goto compatibility;
        }
        if(!effect_stage_image_views(d,ex,st,shader,first_image,queried_img))goto compatibility;
    }
    write_class=gfx_shader_guest_writes(shader);
    if (write_class & (RC_EFFECT_WRITES_BUFFER | RC_EFFECT_WRITES_GPA))
        fallback_writer_shader(d, st, shader, VK_FALLBACK_SHADER_DECLARED, 1);
    d->companion_writes |= !!(write_class & (RC_EFFECT_WRITES_BUFFER | RC_EFFECT_WRITES_IMAGE));
    d->possible_linear_writes |= !!(write_class & RC_EFFECT_WRITES_BUFFER);
    if((write_class&RC_EFFECT_WRITES_UNKNOWN) || !gfx_shader_write_inventory_complete(shader)) {
        trace_compat = "shader-write-inventory";
        goto compatibility;
    }
    effect_stats.shader_known++;d->shader[st]=shader;
    for(uint32_t i=first_image;i<d->image_count;i++)if(d->images[i].written && d->images[i].image.image)
        effect_emit_to(d, d->images[i].image.addr, d->images[i].size, RC_REGISTRY_IMAGE,
            d->images[i].image.image, (uint32_t)d->images[i].slot + 1);
    if(!write_class){
        if (range_trace) d->range_trace_gate = "stage-classified-readonly";
        effect_stats.readonly_stages++;
        return;
    }
    const GfxShaderRes *rs;int nr=gfx_shader_resources(shader,GFX_RES_SSBO,&rs);
    int writes=0,gpa=0;
    for(int i=0;i<nr;i++) if(rs[i].flags&1) {writes++;gpa|=rs[i].cbuf_slot==VK_GPA_CB_SLOT;}
    if(!writes) {
        if (range_trace) d->range_trace_gate = "no-reflected-storage-writes";
        return;
    }
    EffectInputCapture *c=calloc(1,sizeof *c);
    if(!c) rt_fatal("resource effects: input capture allocation failed");
    *c=(EffectInputCapture){.ex=ex,.shader=shader,.stage=st,
        .read_position={d->position.scene,d->position.ordinal-1}};
    d->capture[st]=c;
    int direct=op==OP_DISPATCH;c->direct_dispatch=direct;
    if(direct) {
        const p_dispatch *p=payload;c->groups[0]=p->x;c->groups[1]=p->y;c->groups[2]=p->z;
    } else if(op==OP_DRAW) {
        const p_draw *p=payload;
        c->base_instance=p->base_instance;
        if(p->first>=0 && p->count>0 && (uint64_t)p->first+p->count<=UINT32_MAX && p->base_instance>=0) {
            c->vertex_lo=p->first;c->vertex_hi=p->first+p->count-1;
            c->instance_lo=p->base_instance;
            uint64_t hi=(uint64_t)p->base_instance+(p->instances>0?p->instances:1)-1;
            if(hi<=UINT32_MAX) c->instance_hi=(uint32_t)hi,c->vertices_known=1;
        }
    }
    if(op==OP_DRAW_IDX) {
        const p_draw_idx *draw=payload;c->base_instance=draw->base_instance;
        if(st==NVN_STAGE_VS && draw->base_instance>=0 && effect_capture_indices(d,ex,draw)) {
            c->vertex_lo=d->vertex_lo;c->vertex_hi=d->vertex_hi;c->instance_lo=draw->base_instance;
            uint64_t hi=(uint64_t)draw->base_instance+(draw->instances>0?draw->instances:1)-1;
            if(hi<=UINT32_MAX)c->instance_hi=(uint32_t)hi,c->vertices_known=1;
        }
    }
    int bindings_known=1;
    for(int i=0;i<nr;i++) if((rs[i].flags&1) && rs[i].cbuf_slot!=VK_GPA_CB_SLOT &&
        !(rs[i].cbuf_slot>=MESHFB_CB_TASK && rs[i].cbuf_slot<=MESHFB_CB_LIST))
        if(!effect_storage_bind(c,&rs[i]))bindings_known=0;
    RcEffectRange ranges[256];size_t n=0;
    int skip_diagnostic=st==NVN_STAGE_CS && effect_capture_enabled();
    RcEffectResult result=RC_EFFECT_UNKNOWN;
    // Mesh fallback rewrites stage execution and bindings. Until that transformed module is analyzed, its original
    // stage cannot certify or substitute immutable inputs for the generated compute pass.
    int transformed=vk_ctx()->mesh_fallback && (st==NVN_STAGE_TASK || st==NVN_STAGE_MESH);
    if(bindings_known && !skip_diagnostic && !transformed) {
        uint64_t begin=plat_now_ns();result=effect_shader_ranges(c,direct,ranges,256,&n);
        effect_stats.evaluation_ns+=plat_now_ns()-begin;effect_stats.evaluation_calls++;
    } else if(skip_diagnostic)effect_stats.capture_skipped++;
    effect_stats.input_refused+=c->input_refused;
    int whole=0;
    for(size_t i=0;i<n;i++)whole|=ranges[i].kind==RC_EFFECT_SSBO_WHOLE;
    int complete=bindings_known && result==RC_EFFECT_COMPLETE && effect_output_ranges_valid(c,ranges,n);
    if (range_trace) {
        const RcEffectProgram *program = gfx_shader_effects(shader);
        d->range_trace_status = result;
        d->range_trace_count = (uint32_t)n;
        d->range_trace_gate = !bindings_known ? "storage-capture" :
            !program ? "effect-program-missing" : !rc_effect_supported(program) ? "effect-program-unsupported" :
            !c->uniform_write_plan ? "no-uniform-write-plan" : c->input_refused ? "immutable-input-refused" :
            result != RC_EFFECT_COMPLETE ? "effect-evaluation" : !complete ? "effect-range-validation" :
            !n ? "no-evaluated-writes" : "declared";
    }
    if(complete) {
        effect_stats.effect_complete++;c->narrowed=1;
        for(uint32_t i=0;i<c->storage_count;i++) if(c->storage[i].written)
            resource_effects_empty(d->commands,(RcSourceRange){1,c->storage[i].addr,c->storage[i].authority_size});
        for(size_t i=0;i<n;i++) {
            RcEffectRange *r=&ranges[i];
            if(r->kind==RC_EFFECT_GPA)effect_gpa_append(d,r->begin,r->size);
            else {
                EffectStorageCapture *v=effect_storage_find(c,r->set,r->binding);
                if (!v->native) shader_buffer_select(v, c->read_position, v->authority_size);
                vk_native_effect_note_observed(d->native_effects, v->addr + r->begin, r->size,
                                               VK_NULL_HANDLE, 0, VN_OUT_OBS_BUFFER);
                resource_effects_add(d->commands,(RcSourceRange){1,v->addr+r->begin,r->size},
                    (RcSourceRange){1,v->addr,v->authority_size},RC_REGISTRY_BUFFER);
                if (c->uniform_write_plan && effect_range_trace(d)) {
                    static unsigned rows;
                    if (__atomic_fetch_add(&rows, 1, __ATOMIC_RELAXED) < 24)
                        rt_log("resource-core effect-range declared program=%llu scene=%llu ordinal=%llu stage=%d "
                               "set=%u binding=%u address=%#llx begin=%llu size=%llu descriptor_size=%llu carrier=%d",
                               (unsigned long long)d->program_serial, (unsigned long long)d->position.scene,
                               (unsigned long long)d->position.ordinal, st, r->set, r->binding,
                               (unsigned long long)v->addr, (unsigned long long)r->begin,
                               (unsigned long long)r->size, (unsigned long long)v->descriptor.range, v->native != NULL);
                }
            }
        }
        if(gpa)d->gpa_declared=1,effect_stats.gpa_known++;
    } else {
        // Unknown descriptor offsets without a proven robustness envelope cannot be discharged by the normal
        // descriptor-sized completion range. Keep the existing emitted-command opaque obligation instead.
        if(whole){effect_opaque(d);effect_stats.opaque_stages++;}
        effect_stats.effect_unknown++;if(!bindings_known)effect_stats.input_refused++;
        if(gpa)d->gpa_unknown=1,effect_stats.gpa_unknown++;
        for(int i=0;i<nr;i++) if((rs[i].flags&1) && rs[i].cbuf_slot!=VK_GPA_CB_SLOT &&
            !(rs[i].cbuf_slot>=MESHFB_CB_TASK && rs[i].cbuf_slot<=MESHFB_CB_LIST)) {
            EffectStorageCapture *v=effect_storage_find(c,rs[i].set,rs[i].binding);
            uint64_t scope;
            if (!gpa && !whole && !transformed && effect_storage_whole(v, &scope) &&
                shader_buffer_select(v, c->read_position, scope)) effect_emit(d, v->addr, scope, RC_REGISTRY_BUFFER);
            else if(v && !rs[i].ptr && !ubo_ptr_res(&rs[i]))effect_emit(d,v->addr,v->size,RC_REGISTRY_BUFFER);
            else effect_emit(d,0,UINT64_MAX,RC_REGISTRY_BUFFER);
        }
    }
    return;
compatibility:
    fallback_writer_shader(d, st, shader, shader ? VK_FALLBACK_SHADER_DECLARED : VK_FALLBACK_SHADER_UNAVAILABLE,
                           shader ? 3 : 2);
    if (range_trace) d->range_trace_gate = trace_compat;
    d->image_count=first_image;d->shader[st]=NULL;
    effect_opaque(d);d->gpa_unknown=1;effect_stats.opaque_stages++;

}
static int effect_command_input_clear(EffectDeclaration *d,uint64_t addr,uint64_t size) {
    if(!resource_effects_read_allowed(d->commands,addr,size) || d->gpa_unknown)return 0;
    for(uint32_t i=0;i<d->gpa_count;i++)
        if(addr<d->gpa_effects[i].addr+d->gpa_effects[i].size && d->gpa_effects[i].addr<addr+size)return 0;
    return 1;
}
static void effect_validate_command_images(EffectDeclaration *d) {
    for(uint32_t i=0;i<d->image_count;i++) {
        const EffectImageCapture *read=&d->images[i];
        if(read->written || !read->image.image || !read->size)continue;
        for(uint32_t j=0;j<d->image_count;j++) {
            const EffectImageCapture *write=&d->images[j];
            if(!write->written || !write->image.image || !write->size || read->image.image==write->image.image)continue;
            if(read->size<=UINT64_MAX-read->image.addr && write->size<=UINT64_MAX-write->image.addr &&
               (read->image.addr>=write->image.addr+write->size || write->image.addr>=read->image.addr+read->size))continue;
            // A later stage detached a writable alias after an earlier stage captured its readonly peer. Replay's
            // whole-pipeline writable-first preparation must select these together; retain that compatibility path.
            for(int st=0;st<8;st++){d->shader[st]=NULL;if(d->capture[st])d->capture[st]->narrowed=0;}
            d->image_count=0;d->gpa_unknown=1;effect_opaque(d);effect_stats.revoked_inputs++;return;
        }
    }
}
static void effect_validate_command_inputs(EffectDeclaration *d) {
    int compatible=1;
    for(int st=0;st<8;st++) {
        EffectInputCapture *c=d->capture[st];if(!c || !c->narrowed)continue;
        for(uint32_t i=0;i<c->storage_count;i++) {
            EffectStorageCapture *v=&c->storage[i];
            if(v->immutable && !effect_command_input_clear(d,v->addr,v->descriptor.range))compatible=0;
        }
    }
    if(d->index_captured && !effect_command_input_clear(d,d->index_addr,d->indices.range))compatible=0;
    if(compatible)return;
    effect_stats.revoked_inputs++;
    // Every stage shares one command memory model. A later-declared stage can alias another stage's captured input;
    // revoke all substitutions together and restore conservative output authority before sealing this command.
    for(int st=0;st<8;st++)if(d->capture[st])d->capture[st]->narrowed=0;
    effect_emit(d,0,UINT64_MAX,RC_REGISTRY_BUFFER);
    if(d->gpa_declared || d->gpa_count)d->gpa_unknown=1;
}
enum {
    OPAQUE_SHADER_OR_COMPAT = 1u << 0,
    OPAQUE_NATIVE_DECLARATION = 1u << 1,
    OPAQUE_COMPANION_CLAIM = 1u << 2,
    OPAQUE_GPA_INVENTORY = 1u << 3,
    OPAQUE_GPA_PROJECTION = 1u << 4,
    OPAQUE_FALLBACK = 1u << 5,
    OPAQUE_GPA_COMPANION = 1u << 6,
    OPAQUE_LINEAR_HAZARD = 1u << 7,
};

static int declare_canonical_image_effects(ResourceCommandEffects *commands, const VkNativeEffectSet *effects,
                                           int *companion_claim_failed) {
    int exact = !effects->unknown && effects->topology == vk_native_effect_topology();
    for (uint32_t i = 0; i < effects->count; ++i) {
        const VkNativeEffectExtent *extent = &effects->extents[i];
        RcInterval interval = {extent->address, extent->mapping, extent->range};
        if (!interval.mapping ||
            resource_effects_add_intervals(commands, &interval, 1, &interval, 1, extent->kind) != RC_REGISTRY_OK) {
            if (extent->observed_roles != VN_OUT_OBS_GPA) *companion_claim_failed = 1;
            exact = 0;
        }
    }
    if (!exact && resource_effects_opaque_intervals(commands, NULL) != RC_REGISTRY_OK)
        rc_registry_fail_closed(rc_registry_runtime());
    return exact;
}

void *vk_exec_effects_declare(VkExec *ex,uint32_t opcode,const void *payload,RcRegistryPosition position) {
    int graphics=0,compute=0,xfer=0;
    switch(opcode) {
    case OP_DRAW:case OP_DRAW_IDX:case OP_DRAW_IDX_IND:case OP_DRAW_MESH:case OP_DRAW_MESH_IND:graphics=1;break;
    case OP_DISPATCH:case OP_DISPATCH_IND:compute=1;break;
    case OP_CLEAR_COLOR:case OP_CLEAR_DS:break;
    case OP_COPY_B2B:case OP_COPY_B2T:case OP_COPY_T2B:case OP_COPY_T2T:case OP_CLEAR_TEX:
    case OP_CLEAR_BUF:case OP_UPDATE_UB:case OP_REPORT_COUNTER:case OP_SIGNAL_EVENT:xfer=1;break;
    default:return NULL;
    }
    EffectDeclaration *d=calloc(1,sizeof *d);
    if(!d)rt_fatal("resource effects: declaration allocation failed");
    VkNativeEffectOrigins origins = {.count = 0};
    VkNativeEffectSet native_effects = {.origins = &origins, .topology = vk_native_effect_topology(),
                                       .observed_opcode = opcode};
    d->native_effects = &native_effects;
    d->position=position;d->opcode=opcode;d->commands=resource_effects_create(position);
    d->program=ex->prog;d->program_serial=ex->prog?ex->prog->serial:0;effect_stats.commands++;
    // Front preparation can be nested while a serial command helps older workers. Never consume the caller's pins.
    EffectDeclaration *old=effect_current;effect_current=NULL;
    ResourceCommandEffects *previous=resource_effects_enter(NULL);
    if(xfer) {
        if(!vk_exec_xfer_effects(ex,opcode,payload,effect_emit,d)) {
            effect_trace_whole_image(ex, d, "transfer-unresolved", -1);
            effect_emit(d,0,UINT64_MAX,RC_REGISTRY_BUFFER);effect_emit(d,0,UINT64_MAX,RC_REGISTRY_IMAGE);
        }
    } else if(graphics || opcode==OP_CLEAR_COLOR || opcode==OP_CLEAR_DS) {
        if(opcode==OP_CLEAR_COLOR) {
            int i=((const p_clear_color *)payload)->index;
            if(i>=0 && i<ex->rt.n && i<8)effect_texture(d,ex->rt.color[i]);
        } else if(opcode==OP_CLEAR_DS)effect_texture(d,ex->rt.depth);
        else if (!ex->dc || !effect_target_projection(d, ex)) {
            for(int i=0;i<ex->rt.n && i<8;i++)effect_texture(d,ex->rt.color[i]);
            effect_texture(d,ex->rt.depth);
        }
    }
    if(ex->prog && (graphics || compute)) {
        if(compute) {
            if(native_tensor(ex))effect_stage(d,ex,NVN_STAGE_CS,opcode,payload);
            else {
                effect_stats.tensor_fallbacks++;
                if(effect_tensor_outputs(d,ex))effect_stats.tensor_precise++;
                else {
                    effect_stats.tensor_broad++;
                    effect_trace_whole_image(ex, d, "tensor-output-unresolved", NVN_STAGE_CS);
                    effect_emit(d,0,UINT64_MAX,RC_REGISTRY_IMAGE);effect_emit(d,0,UINT64_MAX,RC_REGISTRY_BUFFER);
                }
            }
        } else {
            if(opcode==OP_DRAW_MESH || opcode==OP_DRAW_MESH_IND) {
                effect_stage(d,ex,NVN_STAGE_TASK,opcode,payload);effect_stage(d,ex,NVN_STAGE_MESH,opcode,payload);
            } else effect_stage(d,ex,NVN_STAGE_VS,opcode,payload);
            effect_stage(d,ex,NVN_STAGE_FS,opcode,payload);
        }
    }
    effect_validate_command_images(d);
    effect_validate_command_inputs(d);
    if (resource_effects_is_opaque(d->commands)) d->opaque_reasons |= OPAQUE_SHADER_OR_COMPAT;
    if (native_effects.unknown) d->opaque_reasons |= OPAQUE_NATIVE_DECLARATION;
    if (d->gpa_unknown) d->opaque_reasons |= OPAQUE_GPA_INVENTORY;
    if (d->fallback) d->opaque_reasons |= OPAQUE_FALLBACK;
    if (d->gpa_count && d->companion_writes) d->opaque_reasons |= OPAQUE_GPA_COMPANION;
    d->gpa_effect_topology = native_effects.topology;
    if(d->gpa_unknown)effect_stats.unknown_gpa_commands++;
    if(d->gpa_unknown || d->gpa_count || d->gpa_declared) d->gpa=vk_gpa_write_begin_at(d->gpa_effects,d->gpa_count,!d->gpa_unknown,position);
    if (d->gpa_unknown) native_effects.unknown = 1;
    for (uint32_t i = 0; i < d->gpa_count; ++i)
        vk_native_effect_note_observed(&native_effects, d->gpa_effects[i].addr, d->gpa_effects[i].size, VK_NULL_HANDLE, 0, VN_OUT_OBS_GPA);
    int companion_claim_failed = 0;
    const int exact = declare_canonical_image_effects(d->commands, &native_effects, &companion_claim_failed);
    if (companion_claim_failed) d->opaque_reasons |= OPAQUE_COMPANION_CLAIM;
    // A normalized companion claim does not prove which native bytes its emitted writer can reach.
    // Only a shader-only dispatch with no other authored native output can use a GPA-only exclusion.
    if (d->gpa_count) {
        unsigned non_gpa_output = !compute;
        for (uint32_t i = 0; i < native_effects.count; ++i)
            non_gpa_output |= native_effects.extents[i].observed_roles != VN_OUT_OBS_GPA;
        if (non_gpa_output) d->opaque_reasons |= OPAQUE_GPA_COMPANION;
    }
    if (!exact && d->gpa_count && !d->opaque_reasons) {
        d->opaque_gpa_only = 1;
        d->opaque_reasons |= OPAQUE_GPA_PROJECTION;
    }
    d->possible_linear_writes |= d->gpa_unknown || d->gpa_declared || d->gpa_count || d->fallback ||
        (xfer && opcode != OP_COPY_B2T && opcode != OP_COPY_T2T && opcode != OP_CLEAR_TEX);
    if (d->possible_linear_writes && !d->opaque_gpa_only) d->opaque_reasons |= OPAQUE_LINEAR_HAZARD;
    vk_native_effect_publish(position, &native_effects);
    d->native_effects = NULL;
    resource_effects_leave(previous);effect_current=old;return d;
}
void *vk_exec_effects_enter(void *declaration) {
    EffectDeclaration *old=effect_current;effect_current=declaration;
    if(effect_current && effect_capture_enabled())for(int i=0;i<8;i++) {
        EffectInputCapture *c=effect_current->capture[i];
        if(c && !c->narrowed)c->uniforms=0;
    }
    resource_effects_enter(effect_current?effect_current->commands:NULL);return old;
}
int vk_exec_effects_prefix_unrecorded(void) {
    return effect_current && resource_effects_unrecorded(effect_current->commands) && !effect_current->gpa_recorded;
}
void vk_exec_effects_leave(void *previous) {
    effect_current=previous;resource_effects_leave(effect_current?effect_current->commands:NULL);
}
static int gpa_effect_disjoint(const void *opaque, uint64_t memory, uint64_t offset, uint64_t bytes) {
    return vk_gpa_footprint_query(opaque, (VkDeviceMemory)(uintptr_t)memory, offset, bytes, 1) ==
        VK_GPA_FOOTPRINT_DISJOINT;
}

static uint32_t gpa_effect_proof_count(const void *opaque) {
    return vk_gpa_footprint_count(opaque);
}

static int gpa_effect_proof_range(const void *opaque, uint32_t index, RcRegistryPhysicalRange *out) {
    VkGpaNativeRange range;
    if (!vk_gpa_footprint_range(opaque, index, &range)) return 0;
    *out = (RcRegistryPhysicalRange){(uint64_t)(uintptr_t)range.memory, range.offset, range.size, range.external};
    return 1;
}

static void gpa_effect_proof_release(void *opaque) {
    vk_gpa_footprint_release(opaque);
}

#include "vk_native_writer_set.inc"

static void attach_explicit_buffer_scope(const EffectDeclaration *d, uint64_t part) {
    const VkGpaNativeRange range = d->explicit_buffer;
    const VkGpaNativeFootprint *scope = vk_gpa_footprint_from_buffer(range);
    RcRegistryResult status = RC_REGISTRY_CAPACITY;
    if (scope) {
        status = resource_effects_attach_explicit_buffer(d->explicit_buffer_address, range.size,
            (RcRegistryPhysicalWriter){.owner = (void *)scope, .disjoint = gpa_effect_disjoint,
                .release = gpa_effect_proof_release, .count = gpa_effect_proof_count, .range = gpa_effect_proof_range});
        if (status != RC_REGISTRY_OK) vk_gpa_footprint_release(scope);
    }
    if (rt_knob("EFFECT_ORIGIN_TRACE", "0")) {
        static unsigned sampled[2][2];
        const unsigned world = frame_step_world_us() >= 0;
        const int attached = status == RC_REGISTRY_OK;
        if (__atomic_fetch_add(&sampled[world][attached], 1, __ATOMIC_RELAXED) < 12)
            rt_log("resource-core opaque-origin explicit-buffer world=%u scene=%llu ordinal=%llu part=%llu "
                   "opcode=%u memory=%p offset=%llu bytes=%llu external=%d attached=%d result=%d",
                   world, (unsigned long long)d->position.scene, (unsigned long long)d->position.ordinal,
                   (unsigned long long)part, d->opcode, (void *)range.memory, (unsigned long long)range.offset,
                   (unsigned long long)range.size, range.external, attached, status);
    }
}

void vk_exec_effects_recorded(void *declaration, int emitted) {
    EffectDeclaration *d=declaration;
    if (!d) return;
    resource_effects_recorded(d->commands, emitted);
    if (resource_effects_is_opaque(d->commands))
        resource_effects_origin(d->commands, d->opcode, d->program_serial, d->opaque_reasons, d->gpa_count,
                                frame_step_world_us() >= 0);
    const ResourceNativeEmission emitted_native = resource_effects_native_emission(d->commands);
    int scoped_shader_write = 0;
    const uint64_t active_part = emitted_native.recording.part ? vk_regular_buffer_current_part(d->position.scene) : 0;
    const int exact_command = emitted_native.emissions && !emitted_native.untracked && !emitted_native.mixed &&
        emitted_native.recording.part == active_part && active_part &&
        emitted_native.epoch == vk_sync_graphics_queue_epoch() &&
        emitted_native.recording.command == vk_exec_recording_command();
    if (d == effect_current && (resource_effects_need_part_disposition(d->commands) || (d->gpa_recorded && exact_command))) {
        const uint64_t part = vk_texture_retain_effect_part(vk_exec_recording_fence());
        if (part && exact_command && part == active_part) {
            if (d->opcode == OP_CLEAR_BUF || d->opcode == OP_UPDATE_UB)
                resource_effects_record_buffer_part(d->commands);
            const int physical_recorded = d->physical_writes && d->physical_writer_part == part &&
                attach_reflected_writer_scope(d);
            scoped_shader_write = physical_recorded;
            if (!physical_recorded) {
                resource_effects_record_opaque_part(emitted_native.recording, d->possible_linear_writes);
                if (d->explicit_buffer.memory && emitted_native.emissions == 1)
                    attach_explicit_buffer_scope(d, part);
            }
            if (!physical_recorded && d->opaque_gpa_only && d->gpa_recorded && d->gpa_binding_part == part) {
                const VkGpaNativeFootprint *scope = vk_gpa_write_footprint(d->gpa);
                if (scope) {
                    vk_gpa_footprint_retain(scope);
                    RcRegistryResult status = resource_effects_attach_physical((RcRegistryPhysicalWriter){
                        .owner = (void *)scope, .disjoint = gpa_effect_disjoint, .release = gpa_effect_proof_release,
                        .count = gpa_effect_proof_count, .range = gpa_effect_proof_range});
                    if (status != RC_REGISTRY_OK) vk_gpa_footprint_release(scope);
                    else scoped_shader_write = 1;
                    if (rt_knob("EFFECT_ORIGIN_TRACE", "0")) {
                        static unsigned sampled[2][2];
                        const unsigned world = frame_step_world_us() >= 0;
                        const int attached = status == RC_REGISTRY_OK;
                        if (__atomic_fetch_add(&sampled[world][attached], 1, __ATOMIC_RELAXED) < 12)
                            rt_log("resource-core opaque-origin finite-gpa world=%u scene=%llu ordinal=%llu part=%llu "
                                   "native_ranges=%u attached=%d result=%d", world, (unsigned long long)d->position.scene,
                                   (unsigned long long)d->position.ordinal, (unsigned long long)part,
                                   vk_gpa_footprint_count(scope), status == RC_REGISTRY_OK, status);
                    }
                }
            }
            if (d->gpa_recorded) {
                d->gpa_part = part;
                if (rt_knob("REPLAY_PART_TRACE", "0")) d->gpa_world = frame_step_world_us() >= 0;
            }
        }
    }
    if (d == effect_current && resource_effects_was_emitted(d->commands)) {
        const int shader = d->opcode == OP_DRAW || d->opcode == OP_DRAW_IDX || d->opcode == OP_DRAW_IDX_IND ||
            d->opcode == OP_DRAW_MESH || d->opcode == OP_DRAW_MESH_IND ||
            d->opcode == OP_DISPATCH || d->opcode == OP_DISPATCH_IND;
        if (shader && d->program_serial && d->possible_linear_writes && !scoped_shader_write &&
            resource_effects_is_opaque(d->commands) && fallback_report_enabled()) {
            const int dispatch = d->opcode == OP_DISPATCH || d->opcode == OP_DISPATCH_IND;
            VkWriterScopeGate gate = d->writer_scope_gate;
            if (!gate)
                gate = d->fallback ? VK_WRITER_GATE_COMPATIBILITY :
                    d->gpa_unknown ? VK_WRITER_GATE_UNKNOWN_INVENTORY :
                    !dispatch ? VK_WRITER_GATE_GRAPHICS : VK_WRITER_GATE_PART;
            VkFallbackSite site = {.kind=VK_FALLBACK_WRITER_SCOPE,.program=d->program_serial,
                .operation=d->opcode,.reason=d->opaque_reasons,.writer_gate=gate,
                .set=d->writer_scope_has_binding ? d->writer_scope_set : UINT32_MAX,
                .binding=d->writer_scope_has_binding ? d->writer_scope_binding : UINT32_MAX,
                .shader_stage=d->fallback_shader_priority ? d->fallback_shader_stage : UINT32_MAX,
                .shader_status=d->fallback_shader_status};
            if (d->fallback_shader) {
                const uint8_t *key = gfx_shader_key(d->fallback_shader);
                if (key) memcpy(site.shader_key, key, sizeof site.shader_key);
                else site.shader_status = VK_FALLBACK_SHADER_UNKEYED;
            }
            vk_fallback_report_note(site,d->position.scene,d->position.ordinal);
        }
        vk_exec_continuation_issued(d->position, d->opcode);
    }
    if (vk_gpu_output_observer_on() && vk_native_output_reason_record_needed(d->position))
        vk_native_output_reason_record(d->position, vk_texture_output_observe_part(d->position.scene),
                                       resource_effects_was_emitted(d->commands));
}
int vk_exec_effects_read_allowed(uint64_t addr,uint64_t size) {
    EffectDeclaration *d=effect_current;
    if(!d)return 1;
    if(!resource_effects_read_allowed(d->commands,addr,size) || d->gpa_unknown) return 0;
    for(uint32_t i=0;i<d->gpa_count;i++)
        if(addr<d->gpa_effects[i].addr+d->gpa_effects[i].size && d->gpa_effects[i].addr<addr+size)return 0;
    return 1;
}
static int named_table_visit_write_ranges(void (*visit)(RcSourceRange, void *), void *context) {
    const EffectDeclaration *effect = effect_current;
    if (!effect) return 1;
    if (effect->gpa_unknown) return 0;
    resource_effects_visit_guest_write_ranges(effect->commands, visit, context);
    for (uint32_t i = 0; i < effect->gpa_count; ++i)
        visit((RcSourceRange){RC_GUEST_COMPATIBILITY_BACKING, effect->gpa_effects[i].addr,
            effect->gpa_effects[i].size}, context);
    return 1;
}
static void effect_gpa_trace(const EffectDeclaration *d, const char *disposition) {
    if (!d->gpa_part || !rt_knob("REPLAY_PART_TRACE", "0")) return;
    static uint32_t reported[2];
    if (__atomic_fetch_add(&reported[d->gpa_world], 1, __ATOMIC_RELAXED) >= 24) return;
    rt_log("resource-core replay-effect settled role=gpa scene=%llu ordinal=%llu part=%llu opcode=%u "
           "disposition=%s world=%u",
           (unsigned long long)d->position.scene, (unsigned long long)d->position.ordinal,
           (unsigned long long)d->gpa_part, d->opcode, disposition, d->gpa_world);
}
static void effect_gpa_completed(void *arg) {
    EffectDeclaration *d=arg;
    vk_gpa_write_complete(d->gpa,d->position.scene);
    effect_gpa_trace(d, "completed");
    free(d);
}
static void effect_gpa_canceled(void *arg,int may_have_executed) {
    EffectDeclaration *d=arg;
    vk_gpa_write_abandon(d->gpa,may_have_executed);
    effect_gpa_trace(d, may_have_executed ? "unresolved" : "canceled");
    free(d);
}
void vk_exec_effects_release(void *declaration) {
    EffectDeclaration *d=declaration;if(!d)return;
    vk_gpa_footprint_release(d->physical_writes);
    d->physical_writes = NULL;
    ResourceCommandEffects *commands = d->commands;
    resolved_inputs_release(d);
    mesh_argument_drop(d->mesh_argument);
    for(int st=0;st<8;st++)if(d->capture[st]) {
        EffectInputCapture *capture = d->capture[st];
        for (uint32_t i = 0; i < capture->storage_count; ++i) shader_buffer_release(capture->storage[i].native);
        free(capture->storage);
        free(capture);
    }
    free(d->gpa_effects);free(d->images);free(d->fallback);
    if (d->gpa && d->gpa_recorded) {
        if (d->gpa_part) resource_effects_own_recorded(commands, d, effect_gpa_completed, effect_gpa_canceled);
        else vk_completion_add_owned(d->position.scene, effect_gpa_completed, effect_gpa_canceled, d);
    } else {
        if (d->gpa) vk_gpa_write_cancel(d->gpa);
        free(d);
    }
    resource_effects_release(commands);
}

static int effect_capture_enabled(void) {
    const char *dir=cfg_get("NX2NAVI_EFFECT_CAPTURE_DIR");
    int enabled=dir && *dir;static int logged;
    if(enabled && !__atomic_exchange_n(&logged,1,__ATOMIC_RELAXED))
        rt_log("resource effects: diagnostic EFFCAP01 capture enabled; CS effect evaluation skipped, conservative authority retained; max4 per key,64MiB total; not a performance run");
    return enabled;
}
static void effect_uniform_record(VkExec *ex,int st,int slot,VkDescriptorBufferInfo descriptor,const uint8_t *bytes) {
    EffectDeclaration *d=effect_current;
    if(!d || !effect_capture_enabled() || !d->gpa || st<0 || st>=8 || slot<0 || slot>=32 || !bytes ||
       ex->prog!=d->program || ex->dc->mo_ovr_on || ex->dc->sf_mvprev)return;
    EffectInputCapture *c=d->capture[st];
    if(!c || c->narrowed || (slot==0 && st==NVN_STAGE_CS && !c->direct_dispatch))return;
    c->uniform[slot]=descriptor;c->uniform_bytes[slot]=bytes;c->uniforms|=1u<<slot;
}
static uint64_t effect_hash_bytes(uint64_t h,const void *p,size_t size) {
    const uint8_t *b=p;for(size_t i=0;i<size;i++)h=(h^b[i])*1099511628211ull;return h;
}
static void effect_capture_dump(void) {
    EffectDeclaration *d=effect_current;
    if(!d || !d->gpa || !effect_capture_enabled())return;
    static PlatMutex capture_lock=PLAT_MUTEX_INIT;
    static struct {uint8_t key[32];uint64_t hashes[4];uint32_t count;} saved[64];
    static uint32_t saved_count;static uint64_t total_bytes;
    plat_mutex_lock(&capture_lock);
    for(int st=0;st<8;st++) {
        EffectInputCapture *c=d->capture[st];if(!c)continue;
        const GfxShaderRes *ss;int ns=gfx_shader_resources(c->shader,GFX_RES_SSBO,&ss),gpa=0;
        for(int i=0;i<ns;i++)gpa|=ss[i].cbuf_slot==VK_GPA_CB_SLOT && (ss[i].flags&1);
        if(!gpa)continue;
        const uint8_t *key=gfx_shader_key(c->shader);if(!key)continue;
        uint32_t slot=0;for(;slot<saved_count;slot++)if(!memcmp(saved[slot].key,key,32))break;
        if(slot==saved_count) {if(saved_count==64)continue;memcpy(saved[slot].key,key,32);saved_count++;}
        if(saved[slot].count==4)continue;
        uint64_t words;const uint32_t *spirv=gfx_shader_spirv(c->shader,&words);if(!spirv)continue;
        uint32_t meta[13]={(uint32_t)st,(uint32_t)c->direct_dispatch,c->groups[0],c->groups[1],c->groups[2]};
        gfx_shader_local_size(c->shader,meta+5);
        meta[8]=(uint32_t)c->vertices_known;meta[9]=c->vertex_lo;meta[10]=c->vertex_hi;
        meta[11]=c->instance_lo;meta[12]=c->instance_hi;
        uint64_t hash=effect_hash_bytes(1469598103934665603ull,meta,sizeof meta),bytes=8+32+sizeof meta+8+4+words*4;
        uint32_t count=0;const GfxShaderRes *ub;int nu=gfx_shader_resources(c->shader,GFX_RES_UBO,&ub);
        for(int i=0;i<nu;i++) {
            int k=ub[i].slot;if(k<0 || k>=32 || !(c->uniforms&(1u<<k)))continue;
            uint32_t identity[3]={0,ub[i].set,ub[i].binding};uint64_t n=c->uniform[k].range;
            if(!c->uniform_bytes[k] || !n || n>CHUNK_BYTES)continue;
            hash=effect_hash_bytes(hash,identity,sizeof identity);hash=effect_hash_bytes(hash,&n,8);
            hash=effect_hash_bytes(hash,c->uniform_bytes[k],(size_t)n);bytes+=20+n;count++;
        }
        for(uint32_t i=0;i<c->storage_count;i++)if(c->narrowed && c->storage[i].immutable) {
            EffectStorageCapture *v=&c->storage[i];uint32_t identity[3]={1,v->set,v->binding};uint64_t n=v->descriptor.range;
            hash=effect_hash_bytes(hash,identity,sizeof identity);hash=effect_hash_bytes(hash,&n,8);
            hash=effect_hash_bytes(hash,v->bytes,(size_t)n);bytes+=20+n;count++;
        }
        int duplicate=0;for(uint32_t i=0;i<saved[slot].count;i++)duplicate|=saved[slot].hashes[i]==hash;
        if(duplicate || !count || bytes>(64ull<<20)-total_bytes)continue;
        char hex[65],path[2048];for(int i=0;i<32;i++)snprintf(hex+i*2,3,"%02x",key[i]);
        snprintf(path,sizeof path,"%s/%s-%u-worker.effect",cfg_get("NX2NAVI_EFFECT_CAPTURE_DIR"),hex,saved[slot].count);
        FILE *file=fopen(path,"wb");if(!file)continue;
        int ok=fwrite("EFFCAP01",1,8,file)==8 && fwrite(key,1,32,file)==32 &&
            fwrite(meta,1,sizeof meta,file)==sizeof meta && fwrite(&words,1,8,file)==8 && fwrite(&count,1,4,file)==4 &&
            fwrite(spirv,4,(size_t)words,file)==words;
        for(int i=0;i<nu && ok;i++) {
            int k=ub[i].slot;if(k<0 || k>=32 || !(c->uniforms&(1u<<k)))continue;
            uint32_t identity[3]={0,ub[i].set,ub[i].binding};uint64_t n=c->uniform[k].range;
            if(!c->uniform_bytes[k] || !n || n>CHUNK_BYTES)continue;
            ok=fwrite(identity,1,12,file)==12 && fwrite(&n,1,8,file)==8 && fwrite(c->uniform_bytes[k],1,(size_t)n,file)==n;
        }
        for(uint32_t i=0;i<c->storage_count && ok;i++)if(c->narrowed && c->storage[i].immutable) {
            EffectStorageCapture *v=&c->storage[i];uint32_t identity[3]={1,v->set,v->binding};uint64_t n=v->descriptor.range;
            ok=fwrite(identity,1,12,file)==12 && fwrite(&n,1,8,file)==8 && fwrite(v->bytes,1,(size_t)n,file)==n;
        }
        if(fclose(file))ok=0;
        if(ok) {saved[slot].hashes[saved[slot].count++]=hash;total_bytes+=bytes;}
        else remove(path);
    }
    plat_mutex_unlock(&capture_lock);
}

static void effect_stats_collect(void) {
    fallback_report_frame(__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED));
    static uint64_t logged;uint64_t frame=__atomic_load_n(&gfx_counters.frames,__ATOMIC_RELAXED);
    if(frame/60==logged)return;logged=frame/60;
    if(rt_trace&RT_TRACE_PERF)rt_log("resource effects: frame %llu commands %llu shader_known %llu shader_unknown %llu "
        "complete %llu unknown %llu input_reads_refused %llu gpa_known %llu gpa_unknown %llu "
        "evaluation_calls %llu evaluation_ns %llu capture_cs_skipped %llu readonly_stages %llu memo_hits %llu memo_misses %llu opaque_stages %llu "
        "shader_pending %llu shader_answers_deferred %llu shader_failed %llu metadata_unavailable %llu unknown_gpa_commands %llu revoked_inputs %llu tensor_fallbacks %llu tensor_precise %llu tensor_broad %llu",
        (unsigned long long)frame,(unsigned long long)effect_stats.commands,(unsigned long long)effect_stats.shader_known,
        (unsigned long long)effect_stats.shader_unknown,(unsigned long long)effect_stats.effect_complete,
        (unsigned long long)effect_stats.effect_unknown,(unsigned long long)effect_stats.input_refused,
        (unsigned long long)effect_stats.gpa_known,(unsigned long long)effect_stats.gpa_unknown,
        (unsigned long long)effect_stats.evaluation_calls,(unsigned long long)effect_stats.evaluation_ns,
        (unsigned long long)effect_stats.capture_skipped,(unsigned long long)effect_stats.readonly_stages,
        (unsigned long long)effect_stats.memo_hits,(unsigned long long)effect_stats.memo_misses,(unsigned long long)effect_stats.opaque_stages,
        (unsigned long long)effect_stats.shader_pending,(unsigned long long)effect_stats.shader_answers_deferred,
        (unsigned long long)effect_stats.shader_failed,(unsigned long long)__atomic_exchange_n(&effect_metadata_unavailable,0,__ATOMIC_RELAXED),(unsigned long long)effect_stats.unknown_gpa_commands,
        (unsigned long long)effect_stats.revoked_inputs,(unsigned long long)effect_stats.tensor_fallbacks,
        (unsigned long long)effect_stats.tensor_precise,(unsigned long long)effect_stats.tensor_broad);
    if(rt_trace&RT_TRACE_PERF) {
        vk_gpa_effects_report(frame);resource_effects_report(frame);
        plat_mutex_lock(&pool_mt);
#if NX2NAVI_REPLAY_WORK && NX2NAVI_REPLAY_WORK_POOL
        // Existing clocks are cumulative. These interval deltas overlap: entries includes freshness/full/dirty
        // walks, and excludes set selection and final publication. Whole-unit regions report that missing work.
        static uint64_t pool_timer_previous[7];
        uint64_t pool_timer_now[7] = {PL.sync_ns, PL.catch_ns, PL.full_ns, PL.ep_ns,
                                     PL.walk_ns[0], PL.walk_ns[1], PL.switches}, pool_timer_delta[7];
        for (unsigned i = 0; i < 7; i++) {
            pool_timer_delta[i] = pool_timer_now[i] >= pool_timer_previous[i] ?
                pool_timer_now[i] - pool_timer_previous[i] : pool_timer_now[i];
            pool_timer_previous[i] = pool_timer_now[i];
        }
        rt_log("resource pool timing: frame %llu interval entries %.3f ms catch-up %.3f ms full %.3f ms "
               "freshness %.3f ms dirty-start %.3f ms dirty-within %.3f ms switches %llu; overlapping existing clocks",
               (unsigned long long)frame, pool_timer_delta[0]/1e6, pool_timer_delta[1]/1e6,
               pool_timer_delta[2]/1e6, pool_timer_delta[3]/1e6, pool_timer_delta[4]/1e6,
               pool_timer_delta[5]/1e6, (unsigned long long)pool_timer_delta[6]);
#endif
        rt_log("resource pool receipts: frame %llu member_hits %llu member_checks %llu boundary_refills %llu frontier_rebuilds %llu frontier_due %llu source_events %llu slot_events %llu",
            (unsigned long long)frame,(unsigned long long)pool_member_hits,(unsigned long long)pool_member_checks,
            (unsigned long long)pool_member_refills,(unsigned long long)pool_frontier_rebuilds,(unsigned long long)pool_frontier_due,
            (unsigned long long)pool_frontier_source_invalidations,(unsigned long long)pool_frontier_slot_invalidations);
        pool_member_hits=pool_member_checks=pool_member_refills=pool_frontier_rebuilds=pool_frontier_due=0;
        pool_frontier_source_invalidations=pool_frontier_slot_invalidations=0;
        rt_log("resource pool group validation: frame %llu token_invalidations %llu grouped %llu after_same_refresh_skip %llu cache_replacements %llu; "
               "refill_attempts %llu fills %llu unchanged %llu changed %llu incomplete %llu; after_skip_attempts %llu fills %llu unchanged %llu changed %llu",
            (unsigned long long)frame,(unsigned long long)pool_diag.invalidated,(unsigned long long)pool_diag.grouped,
            (unsigned long long)pool_diag.after_skip,(unsigned long long)pool_diag.cache_replaced,
            (unsigned long long)pool_diag.attempts,(unsigned long long)pool_diag.fills,(unsigned long long)pool_diag.unchanged,
            (unsigned long long)pool_diag.changed,(unsigned long long)pool_diag.incomplete,
            (unsigned long long)pool_diag.skip_attempts,(unsigned long long)pool_diag.skip_fills,
            (unsigned long long)pool_diag.skip_unchanged,(unsigned long long)pool_diag.skip_changed);
        memset(&pool_diag,0,sizeof pool_diag);
        rt_log("resource pool associations: created %llu renewed %llu changed %llu installed_aliases %llu",
            (unsigned long long)pool_association_created,(unsigned long long)pool_association_renewed,
            (unsigned long long)pool_association_changed,(unsigned long long)pool_association_installed);
        pool_association_created=pool_association_renewed=pool_association_changed=pool_association_installed=0;
        rt_log("resource pool invalidation: mapping %llu protection %llu epoch %llu sampler/kind %llu scene %llu backwards %llu count %llu history %llu",
            (unsigned long long)pool_frontier_reason[0],(unsigned long long)pool_frontier_reason[1],
            (unsigned long long)pool_frontier_reason[2],(unsigned long long)pool_frontier_reason[3],
            (unsigned long long)pool_frontier_reason[4],(unsigned long long)pool_frontier_reason[5],
            (unsigned long long)pool_frontier_reason[6],(unsigned long long)pool_frontier_reason[7]);
        rt_log("resource pool reclamation: retired_sets %llu wanted_sweeps %llu",
            (unsigned long long)pool_reclaim_sets, (unsigned long long)pool_reclaim_sweeps);
        pool_reclaim_sets = pool_reclaim_sweeps = 0;
        memset(pool_frontier_reason,0,sizeof pool_frontier_reason);
        plat_mutex_unlock(&pool_mt);
    }
    memset(&effect_stats,0,sizeof effect_stats);
}
