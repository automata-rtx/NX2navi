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
#include "texture_resource.h"

#ifndef NX2NAVI_TONEMAP_STANDIN
#define NX2NAVI_TONEMAP_STANDIN 1   // vk_tonemap.c, see untranslated_dispatch_fallback
#endif
#include "vk_exec.h"
#include "vk_bind_recipe.h"
#include "vk_pool_retry.h"
#include "resource_prep.h"
#include "resource_core_registry.h"
#include "resource_core_vma.h"
#include "resource_core_effects.h"
#include "resource_image_write.h"
#include "resource_host_write.h"
#include "resource_command_effects.h"
#include "vk_texture_lifetime.h"
#include "vk_gpa.h"
#include "mesh_fb.h"
#include "vk_mesh_fb.h"
#include "platform/platform.h"
#include "vk_dlaa.h"
#include "vk_prep_cost.h"
#include "replay_work_trace.h"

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
static _Thread_local VkExecDispatch *dispatch_current;
static VkExecBufferScratchReceipt *buffer_scratch_recording(const VkExec *ex);
static const GfxShader *effect_selected_shader(VkExec *,int);
static int effect_uniform_descriptor(VkExec *,int,int,VkDescriptorBufferInfo *);
static int effect_storage_descriptor(VkExec *,int,const GfxShaderRes *,int,VkDescriptorBufferInfo *);
static int effect_gpa_prepare(VkExec *, int stage, const GfxShaderRes *);
static void effect_gpa_commit(void);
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

typedef struct {
    VkBuffer buf;
    VmaAllocation alloc;
    uint8_t *map;
    uint64_t size, used;
    RcAdmissionVector native_cost; // observed footprint for selecting completed chunks under pressure
} Chunk;
typedef struct UpdateSlab {
    struct UpdateSlab *next;
    Chunk chunk;
    uint32_t memory_type;
    int suballocated;
} UpdateSlab;
typedef struct CbRes CbRes;
enum { GRAPHICS_PAYLOAD_SUPPORT = 8, GRAPHICS_PAYLOAD_SLOTS };
typedef struct {
    VkDeviceSize alignment, bytes, offsets[GRAPHICS_PAYLOAD_SLOTS];
    uint32_t slots;
} GraphicsPayloadDemand;

struct VkExecBufferScratchReceipt {
    GraphicsPayloadDemand demand;
    Chunk chunk;
    RcBudgetTicket host;
    CbRes *borrowed;
    UpdateSlab *borrowed_slab;
    int borrowed_index;
    VkDeviceSize start, prior;
    RcRegistryPosition read;
    const VkPipeInfo *info;
    const GfxShader *shader;
    const prog_t *program;
    const void *payload;
    uint64_t program_serial;
    uint32_t opcode, indirect_offset;
    float support_input[3];
    int exposed, support_ready;
};

struct VkExecGraphicsScratch {
    GraphicsPayloadDemand demand;
    CbRes *owner;
    UpdateSlab *slab;
    const VkPipeInfo *info;
    const GfxShader *shader[GRAPHICS_PAYLOAD_SUPPORT];
    uint64_t ordinal, start, prior_used;
    uint32_t opcode;
    const p_draw_idx *widen_draw;
    VkDeviceSize widen_offset, widen_bytes;
    uint8_t widen_restart, widen_consumed;
    float support_input[3];
    int fresh, exposed, support_ready, stage_override;
    VkExecGraphicsScratch *cohort;
};

struct VkDrawScratchCredit {
    CbRes *owner;
    VmaAllocationCreateInfo placement;
    uint64_t incarnation, bytes;
    int ready;
};
struct VkDrawScratchUpdate {
    CbRes *owner;
    const void *payload;
    UpdateSlab *slab;
    uint64_t fence, ordinal, dst, bytes, offset, aligned;
    uint32_t opcode;
    int fresh, protected_span, declared;
    VkExecUpdateDestination destination;
};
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
    ResourceHostWrite host;
    void *provider;
    VkBuffer buffer;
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
struct CbRes {
    Chunk *chunks;
    int nchunks, cchunks;
    UpdateSlab *update_slabs;
    struct VkDrawScratchUpdate update_pending;
    CbRes *update_prev, *update_next;
    VkDrawScratchCredit *update_credit;
    UpdateSlab *graphics_slabs;    // published references can survive an inline scratch prefix cut
    CbRes *graphics_prev, *graphics_next;
    VkDescriptorPool *pools;
    int npools, cpools;
    VkMemInputProvider *input_providers; // native allocations referenced by recorded vertex/index bindings
    int ninput_providers, cinput_providers;
    Range *written;
    int nwritten, cwritten, committed_written;
    uint64_t fence;
    VkGpaWriteScope *gpa_writes;
    int committed_gpa;
    struct TwinUse *compare_uses;
    TextureImagePublication *images; // exact sampled images retained by this descriptor-packet completion owner
    PacketBlock *packets;
    uint32_t packet_bytes;
};

// Descriptor pools and full-size transient chunks go back to these lists when their command buffer completes, instead
// of being destroyed and created again for the next one: each creation is a driver memory allocation (on Windows an
// allocation, a map and a paging-fence wait on the CPU), about ten of them per frame inside the replay.
#define SPARE_POOLS 64
#define SPARE_CHUNKS 16
static PlatMutex spare_lock = PLAT_MUTEX_INIT;
static VkDescriptorPool spare_pool[SPARE_POOLS];
static Chunk spare_chunk[SPARE_CHUNKS];
static int nspare_pool, nspare_chunk;
static PlatCond scratch_idle = PLAT_COND_INIT;
static unsigned scratch_retiring;
static int scratch_stopped;
static CbRes *update_head, *update_tail; // owners of committed inline slabs, in scene order, under spare_lock
static CbRes *graphics_head, *graphics_tail; // final-scene descriptor owners, under spare_lock
// A single protected native allocation can satisfy several queued receipts. Only its current recording or
// submitted scene may write new bytes into it. All slot and borrower transitions hold spare_lock.
static struct {
    Chunk chunk;
    CbRes *borrower;
    uint64_t capacity, incarnation;
    unsigned receipts;
} scratch_credit;
static uint64_t scratch_credit_incarnation;
static PlatOnce scratch_reclaimer_once = PLAT_ONCE_INIT;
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
    uint32_t vlegacy;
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
    int res_valid;                       // native binding state is invalidated before resource preparation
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

typedef struct { int cls, use; uint64_t bytes; } RsCount;

// Types of the context's caches and memos; each is described where it is used.
#define STAGEM_N 512                     // find_stage
#define SLOTM_N 4096                     // slot_mask_of
#define PB_N 8                           // per-binding descriptor reuse (pb_take)
#define PB_DESC 192
#define PB_G 18
typedef struct {
    uint64_t tex[32], img[32], ttok[32], itok[32];
    uint64_t texture_pool, registration_scope;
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
    PbCount cnt[PB_DESC];       // what its resolution counted for the census
} PbEntry;
typedef struct {
    const prog_t *prog;
    uint64_t serial, texture_pool, registration_scope;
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
// Retained prepared image permissions; native ownership lives in the exact instance manifest.
typedef struct {
    uint64_t h, tok, authority, pool;
    uint32_t gen, ep, sg;
    uint16_t type;
    uint8_t separate, valid;
    VkImage image;
    VkTextureReadKey selected;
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
    uint64_t texture_pool, registrations;
    const dpool_t *sampler_pool;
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
    TextureImagePublication *images;    // selected exact instances, independent of native packet installation
    VkCommandBuffer cb;
    uint64_t fence, incarnation, capture;
    uint32_t capacity, changed_sets, index;
    uint32_t dormant_index;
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

typedef struct {
    const GfxShaderRes *resource;
    uint64_t handle;
    VkDescriptorImageInfo descriptor;
    VkImage image;
} BindingImageSelection;

#define PREP_RESIDENCY_COUNTERS(X) \
    X(lookups) X(hits) X(same_epoch) X(stale_epoch) X(promotions) X(demotions) X(drops) X(admission_failed) \
    X(promoted_valid_groups) X(promoted_skipped) X(promoted_resolved)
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
// the command buffer holds (B), native descriptor signatures (DS) and retained buffer results (PB), the
// previous draw's shaders and pipeline (SM, PM), the shader lookup's caches (AC, stagem, slotm) and the submission's
// transient resources (res). A thread reaches the one it records with through dc; every thread starts with dc_main,
// the replay's, which is the only one while the replay records on a single thread. Shared tables (image views,
// shaders, descriptor lists, the texture pool sets, the stand-ins) stay file statics.
typedef struct DrawCtx {
    int flat3d_pool_ready;              // this operation preflighted all reachable 3D pool sources
    CbRes *res;                          // transient resources of the submission being recorded (cb_res)
    uint64_t res_fence;                  // the submission they belong to
    CbState B;
    DsSig DS[2];
    uint32_t c0_dim[3], c0_binst;        // the dispatch size and base instance of the draw or dispatch being bound
    uint64_t bind_gen;                   // bumped by every bind op that writes ex->prog, ubo, ssbo, tex or img
    AcSlots AC[8];                       // answers_for: texture and image types per stage
    StageMemo stagem[STAGEM_N];          // find_stage: the shader serving each NVN stage, per program serial
    SlotMask slotm[SLOTM_N];             // slot_mask_of: the slots a (program, stage) translation reads
    int sf_mvprev;                       // shader_for asks for the vertex shader's previous-frame variant (motion)
    int mfb_stage;                       // the mesh fallback binds this NVN stage's resources (nvn_stage_of)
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
    uint32_t ma_brk;                     // ... vk_exec_brk_now when they were filled
    VkWriteDescriptorSet bind_w[MAX_BINDINGS];   // bind_resources: write structs, packed descriptors, texel views
    VkDescSlot bind_d[MAX_DESC];
    TextureImagePublication *bind_manifest; // reusable command selection builder, independent of native owner
    VkBufferView bind_bv[MAX_DESC];
    VkDescriptorBufferInfo storage_buffers[MAX_BINDINGS]; // writable bindings resolved before any sampled bindings
    BindingImageSelection storage_images[MAX_DESC];
    uint32_t n_storage_images;          // writable-first selections consumed by both descriptor paths
    struct { VkImage image; uint64_t addr; const VkPinnedTextureWrite *pinned; } storage_writes[MAX_DESC];
    uint32_t n_storage_writes;           // prepared write intents; consumed only after a command is emitted
    uint64_t prep_incarnation;
    PreparedBindings prep[PREP_N];
    PreparedBindings *prep_hot[PREP_N]; // logical watch slots; objects swap with the dormant directory
    PreparedBindings *prep_dormant[PREP_DORMANT_N];
    uint64_t prep_dormant_lookup[PREP_BUCKETS];
    uint32_t prep_metadata_bytes;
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
    VkUsnapLease *prep_capture;          // ubo_info publishes the proof only when it used a submit snapshot
    RcEffectMemo *effect_memo[16];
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

void vk_exec_draw_prepared_stats_flush(VkExec *ex) {
    prepared_stats_flush(ex->dc ? ex->dc : dc);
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
static PlatMutex rs_lock = PLAT_MUTEX_INIT;       // immutable binding recipe directory
static PlatMutex pool_mt = PLAT_MUTEX_INIT;       // pool_sync from a chunk

// spare_lock held. Only the completion owner can make a chunk visible here. Observed footprints bound
// selection in each domain; the budget service resamples after destruction to measure any actual relief.
static unsigned scratch_detach_spares(const RcAdmissionVector *deficit, Chunk detached[SPARE_CHUNKS]) {
    RcAdmissionVector remaining = deficit ? *deficit : (RcAdmissionVector){{0}};
    unsigned count = 0;
    for (int i = nspare_chunk - 1; i >= 0; i--) {
        const RcAdmissionVector *cost = &spare_chunk[i].native_cost;
        if (deficit) {
            int relevant = 0;
            for (unsigned d = 0; d < RC_ADMISSION_MAX_DOMAINS; d++)
                relevant |= remaining.amount[d] && cost->amount[d];
            if (!relevant) continue;
            for (unsigned d = 0; d < RC_ADMISSION_MAX_DOMAINS; d++)
                remaining.amount[d] = remaining.amount[d] > cost->amount[d] ? remaining.amount[d] - cost->amount[d] : 0;
        }
        detached[count++] = spare_chunk[i];
        spare_chunk[i] = spare_chunk[--nspare_chunk];
    }
    if (count) scratch_retiring++;
    return count;
}

static void scratch_destroy_detached(const Chunk detached[SPARE_CHUNKS], unsigned count) {
    if (!count) return;
    VmaAllocator allocator = vk_ctx()->vma;
    for (unsigned i = 0; i < count; i++)
        resource_core_vma_destroy_buffer(allocator, detached[i].buf, detached[i].alloc);
    plat_mutex_lock(&spare_lock);
    if (!--scratch_retiring) plat_cond_broadcast(&scratch_idle);
    plat_mutex_unlock(&spare_lock);
}

static unsigned scratch_reclaim(void *context, const RcAdmissionVector *deficit) {
    (void)context;
    Chunk detached[SPARE_CHUNKS];
    plat_mutex_lock(&spare_lock);
    unsigned count = scratch_stopped ? 0 : scratch_detach_spares(deficit, detached);
    plat_mutex_unlock(&spare_lock);
    scratch_destroy_detached(detached, count);
    return count ? RC_BUDGET_RECLAIM_DESTROYED : RC_BUDGET_RECLAIM_NONE;
}

static void scratch_register_reclaimer(void *unused) {
    (void)unused;
    uint32_t domains = ((1u << RC_ADMISSION_MAX_DOMAINS) - 1) & ~(1u << RC_BUDGET_STAGING);
    if (resource_core_budget_register_reclaimer(RC_BUDGET_BUFFER, domains, scratch_reclaim, NULL) != RC_ADMISSION_OK)
        rt_fatal("vk: could not register transient draw chunk reclaim");
}

static int scratch_take_spare(uint64_t size, Chunk *out) {
    plat_once(&scratch_reclaimer_once, scratch_register_reclaimer, NULL);
    plat_mutex_lock(&spare_lock);
    int stopped = scratch_stopped;
    int found = !stopped && size == CHUNK_BYTES && nspare_chunk;
    if (found) *out = spare_chunk[--nspare_chunk];
    plat_mutex_unlock(&spare_lock);
    if (stopped) rt_fatal("vk: draw scratch acquired after shutdown");
    return found;
}

static void scratch_chunk_specs(uint64_t size, VkBufferCreateInfo *bi, VmaAllocationCreateInfo *ai) {
    *bi = (VkBufferCreateInfo){.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
        .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    // Host-cached memory on some devices is not coherent. The CPU fills these chunks without flushing.
    *ai = (VmaAllocationCreateInfo){.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
        .requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
}

static void scratch_return_chunk(VmaAllocator allocator, const Chunk *chunk) {
    plat_mutex_lock(&spare_lock);
    int kept = !scratch_stopped && chunk->size == CHUNK_BYTES && nspare_chunk < SPARE_CHUNKS;
    if (kept) spare_chunk[nspare_chunk++] = *chunk;
    plat_mutex_unlock(&spare_lock);
    if (!kept) resource_core_vma_destroy_buffer(allocator, chunk->buf, chunk->alloc);
}

static void scratch_complete(CbRes *r) {
    if (!r->nchunks) return;
    VmaAllocator allocator = vk_ctx()->vma;
    for (int i = 0; i < r->nchunks; i++) scratch_return_chunk(allocator, &r->chunks[i]);
    resource_core_budget_progress();
}

static UpdateSlab *update_detach(CbRes *r) {
    plat_mutex_lock(&spare_lock);
    UpdateSlab *slabs = r->update_slabs;
    if (slabs) {
        if (r->update_prev) r->update_prev->update_next = r->update_next;
        else update_head = r->update_next;
        if (r->update_next) r->update_next->update_prev = r->update_prev;
        else update_tail = r->update_prev;
        r->update_slabs = NULL;
        r->update_prev = r->update_next = NULL;
    }
    plat_mutex_unlock(&spare_lock);
    return slabs;
}

static void update_release(UpdateSlab *slabs) {
    if (!slabs) return;
    VmaAllocator allocator = vk_ctx()->vma;
    while (slabs) {
        UpdateSlab *next = slabs->next;
        scratch_return_chunk(allocator, &slabs->chunk);
        free(slabs);
        slabs = next;
    }
    resource_core_budget_progress();
}

// spare_lock protects the active final-scene owners and their slab lists. Native destruction happens after detach.
static void graphics_unlink_owner(CbRes *r) {
    if (r->graphics_prev) r->graphics_prev->graphics_next = r->graphics_next;
    else {
        if (graphics_head != r) rt_fatal("vk: graphics scratch has the wrong first scene owner");
        graphics_head = r->graphics_next;
    }
    if (r->graphics_next) r->graphics_next->graphics_prev = r->graphics_prev;
    else {
        if (graphics_tail != r) rt_fatal("vk: graphics scratch has the wrong last scene owner");
        graphics_tail = r->graphics_prev;
    }
    r->graphics_prev = r->graphics_next = NULL;
}

static UpdateSlab *graphics_detach(CbRes *r) {
    plat_mutex_lock(&spare_lock);
    UpdateSlab *slabs = r->graphics_slabs;
    if (slabs) graphics_unlink_owner(r);
    r->graphics_slabs = NULL;
    plat_mutex_unlock(&spare_lock);
    return slabs;
}

static void update_cancel_pending(CbRes *r) {
    UpdateSlab *unused = r->update_pending.fresh ? r->update_pending.slab : NULL;
    vk_exec_draw_update_drop(&r->update_pending.destination);
    r->update_pending = (struct VkDrawScratchUpdate){0};
    update_release(unused);
}

static void update_credit_drop(VkDrawScratchCredit *credit, CbRes *owner) {
    if (!credit) return;
    Chunk returned = {0};
    plat_mutex_lock(&spare_lock);
    int valid = scratch_credit.receipts && scratch_credit.incarnation == credit->incarnation && credit->owner == owner;
    if (valid && scratch_credit.receipts == 1 && scratch_credit.borrower && scratch_credit.borrower != owner)
        valid = 0;
    if (!valid) {
        plat_mutex_unlock(&spare_lock);
        rt_fatal("vk: inline update credit has the wrong owner or incarnation");
    }
    int borrower_released = owner && scratch_credit.borrower == owner;
    if (borrower_released) {
        scratch_credit.borrower = NULL;
        scratch_credit.chunk.used = 0;
    }
    int slot_released = !--scratch_credit.receipts;
    if (slot_released) {
        returned = scratch_credit.chunk;
        scratch_credit.chunk = (Chunk){0};
        scratch_credit.capacity = 0;
    }
    plat_mutex_unlock(&spare_lock);
    if (returned.alloc) scratch_return_chunk(vk_ctx()->vma, &returned);
    free(credit);
    if (borrower_released || slot_released) resource_core_budget_progress();
}

void vk_exec_draw_scratch_shutdown(void) {
    Chunk detached[SPARE_CHUNKS];
    plat_mutex_lock(&spare_lock);
    scratch_stopped = 1;
    while (scratch_retiring) plat_cond_wait(&scratch_idle, &spare_lock);
    if (scratch_credit.receipts || scratch_credit.borrower) {
        plat_mutex_unlock(&spare_lock);
        rt_fatal("vk: draw scratch shut down with live inline update credit");
    }
    unsigned count = scratch_detach_spares(NULL, detached);
    plat_mutex_unlock(&spare_lock);
    scratch_destroy_detached(detached, count);
}

static void twin_use_release(struct TwinUse *use);

static void cb_finish(CbRes *r, int completed, int may_have_executed) {
    RWT_COMPLETION(work_completion,r->fence);
    RWT_CHAIN(work_cleanup,RWT_REGION_COMPLETION);
    VkCtx *c = vk_ctx();
    if (r->gpa_writes) {
        if (!completed) vk_gpa_write_abandon(r->gpa_writes, may_have_executed && r->committed_gpa);
        else if (r->committed_gpa) vk_gpa_write_complete(r->gpa_writes, r->fence);
        else vk_gpa_write_cancel(r->gpa_writes);
    }
    for (int i = 0; i < r->nwritten; i++) {
        Range *w = &r->written[i];
        int recorded = i < r->committed_written;
        resource_host_write_dispose(&w->host, completed && recorded ? r->fence : 0,
                                    may_have_executed && recorded, w->cpu_visible);
        if (!completed) {
            if (w->authority.id) rc_registry_write_abandon(rc_registry_runtime(), w->authority,
                may_have_executed && i < r->committed_written);
            vk_mem_recorded_provider_release(w->provider);
            continue;
        }
        if (i >= r->committed_written) {
            if (w->authority.id) rc_registry_write_cancel(rc_registry_runtime(), w->authority);
            vk_mem_recorded_provider_release(w->provider);
            continue;
        }
        if (w->authority.id) {
            // Recording alone is cancelable. This callback proves the owning batch reached completion.
            rc_registry_write_submit(rc_registry_runtime(), w->authority, r->fence);
            // Mirror writeback may still be lazy, or followed by a shadow writeback callback. Only the memory
            // adapter may reconcile these ranges after proving guest visibility; a fence alone is not that proof.
            rc_registry_write_complete(rc_registry_runtime(), w->authority, w->cpu_visible);
        }
        vk_mem_buffer_write_completed(w->provider, w->buffer, w->addr, w->size, w->back);
        vk_mem_recorded_provider_release(w->provider);
    }
    for (int i = 0; i < r->npools; i++) {
        vkResetDescriptorPool(c->device, r->pools[i], 0);
        plat_mutex_lock(&spare_lock);
        int kept = nspare_pool < SPARE_POOLS;
        if (kept) spare_pool[nspare_pool++] = r->pools[i];
        plat_mutex_unlock(&spare_lock);
        if (!kept) vkDestroyDescriptorPool(c->device, r->pools[i], NULL);
    }
    update_cancel_pending(r);
    update_release(update_detach(r));
    update_credit_drop(r->update_credit, r);
    update_release(graphics_detach(r));
    scratch_complete(r);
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
    twin_use_release(r->compare_uses);
    vk_texture_publication_release(r->images);
    for (int i = 0; i < r->ninput_providers; i++) vk_mem_input_provider_release(r->input_providers[i]);
    free(r->input_providers);
    free(r->written), free(r->pools), free(r->chunks), free(r);
}

static void cb_done(void *arg) { cb_finish(arg, 1, 1); }
static void cb_cancel(void *arg, int may_have_executed) { cb_finish(arg, 0, may_have_executed); }

void vk_exec_draw_new_cb(void) {
    prepared_stats_flush(dc);
    memset(&dc->B, 0, sizeof dc->B);
    dc->prep_incarnation++;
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

static uint8_t *buffer_scratch_view(const VkExecBufferScratchReceipt *receipt, unsigned slot,
                                    VkDescriptorBufferInfo *info) {
    if (!receipt || slot >= GRAPHICS_PAYLOAD_SLOTS || !(receipt->demand.slots & (1u << slot))) return NULL;
    VkDeviceSize offset = receipt->start + receipt->demand.offsets[slot];
    VkDeviceSize bytes = slot == GRAPHICS_PAYLOAD_SUPPORT ? SUPPORT_BYTES : VK_C0_BYTES;
    *info = (VkDescriptorBufferInfo){receipt->chunk.buf, offset, bytes};
    return receipt->chunk.map + offset;
}

static Chunk *buffer_scratch_borrowed(const VkExecBufferScratchReceipt *receipt) {
    if (!receipt->borrowed) return NULL;
    if (receipt->borrowed_slab) return &receipt->borrowed_slab->chunk;
    return &receipt->borrowed->chunks[receipt->borrowed_index];
}

static void buffer_scratch_expose(VkExec *ex, VkExecBufferScratchReceipt *receipt) {
    if (receipt->exposed) return;
    CbRes *owner = cb_res(ex);
    if (receipt->borrowed) {
        if (receipt->borrowed != owner) rt_fatal("vk: compute scratch changed its recording owner");
    } else {
        if (owner->nchunks == owner->cchunks)
            owner->chunks = grow(owner->chunks, &owner->cchunks, sizeof *owner->chunks);
        receipt->chunk.used = receipt->start + receipt->demand.bytes;
        owner->chunks[owner->nchunks++] = receipt->chunk;
    }
    receipt->exposed = 1;
}

static void buffer_scratch_cancel(VkExecBufferScratchReceipt **scratch_receipt) {
    VkExecBufferScratchReceipt *receipt = *scratch_receipt;
    if (!receipt) return;
    *scratch_receipt = NULL;
    if (!receipt->exposed) {
        Chunk *borrowed = buffer_scratch_borrowed(receipt);
        if (!borrowed) scratch_return_chunk(vk_ctx()->vma, &receipt->chunk);
        else if (borrowed->used == receipt->start + receipt->demand.bytes) borrowed->used = receipt->prior;
    }
    RcBudgetTicket host = receipt->host;
    if (resource_core_budget_retire(&host) != RC_ADMISSION_OK)
        rt_fatal("vk: compute scratch lost its retained host charge");
    free(receipt);
    if (resource_core_budget_destroyed(&host) != RC_ADMISSION_OK)
        rt_fatal("vk: compute scratch lost its host charge");
}

static VkExecBufferScratchReceipt *buffer_scratch_adopt(VkExecBufferScratchReceipt **scratch_receipt,
    const VkExec *ex, uint32_t opcode, const void *payload, const GfxShader *shader, RcRegistryPosition position) {
    VkExecBufferScratchReceipt *receipt = *scratch_receipt;
    if (!receipt) return NULL;
    if (receipt->read.scene != position.scene || receipt->read.ordinal != position.ordinal - 1 ||
        receipt->read.scene != ex->fence || receipt->read.ordinal != ex->resource_op * 2 ||
        receipt->opcode != opcode || receipt->payload != payload || receipt->shader != shader ||
        receipt->program != ex->prog || !ex->prog || receipt->program_serial != ex->prog->serial)
        rt_fatal("vk: dispatch declaration changed its compute scratch inputs");
    *scratch_receipt = NULL;
    return receipt;
}

static uint8_t *scratch(VkExec *ex, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    CbRes *r = cb_res(ex);
    size = (size + 255) & ~255ull;
    Chunk *c = r->nchunks ? &r->chunks[r->nchunks - 1] : NULL;
    if (!c || c->used + size > c->size) {
        if (r->nchunks == r->cchunks) r->chunks = grow(r->chunks, &r->cchunks, sizeof *r->chunks);
        c = &r->chunks[r->nchunks];
        uint64_t n = size > CHUNK_BYTES ? size : CHUNK_BYTES;
        if (scratch_take_spare(n, c)) {
            r->nchunks++;
            *buf = c->buf;
            *off = 0;
            c->used = size;
            return c->map;
        }
        VkBufferCreateInfo bi;
        VmaAllocationCreateInfo ai;
        scratch_chunk_specs(n, &bi, &ai);
        VmaAllocationInfo info;
        VkResult res = vmaCreateBuffer(vk_ctx()->vma, &bi, &ai, &c->buf, &c->alloc, &info);
        if (res == VK_ERROR_OUT_OF_DEVICE_MEMORY || res == VK_ERROR_OUT_OF_HOST_MEMORY) {   // once more after a give-back
            uint64_t freed = vk_mem_give_back();
            VkResult again = vmaCreateBuffer(vk_ctx()->vma, &bi, &ai, &c->buf, &c->alloc, &info);
            static volatile int32_t told;
            if (plat_inc32(&told) <= 16)
                rt_log("vk: transient buffer of %llu bytes refused (%d): %.1f MiB given back, %s", (unsigned long long)n,
                       (int)res, freed / 1048576.0, again == VK_SUCCESS ? "made at the second try" : "refused again");
            res = again;
        }
        if (res != VK_SUCCESS) rt_fatal("vk: transient buffer of %llu bytes failed (%d)", (unsigned long long)n, (int)res);
        c->map = info.pMappedData, c->size = n, c->used = 0;
        // Raw growth remains in use until recording can handle admission refusal. Unknown placements can
        // still be reused or destroyed at shutdown; they do not qualify for directed reclaim.
        if (resource_core_vma_native_footprint(&info, RC_BUDGET_BUFFER, &c->native_cost) != RC_ADMISSION_OK)
            c->native_cost = (RcAdmissionVector){{0}};
        r->nchunks++;
    }
    *buf = c->buf;
    *off = c->used;
    uint8_t *p = c->map + c->used;
    c->used += size;
    return p;
}

static void note_buffer_written(VkExec *ex, uint64_t addr, uint64_t size, const VkMemSpan *span,
                                int visible, const RcInterval *captured, uint32_t captured_count) {
    CbRes *r = cb_res(ex);
    int declared = resource_effects_buffer_prepare(addr, size, visible);
    int canonical = !nvn_gpu_only(addr) || (span && span->alloc);
    void *provider = span ? span->pool : NULL;
    VkBuffer buffer = span ? span->buffer : VK_NULL_HANDLE;
    RcInterval *intervals = NULL;
    uint32_t count = captured ? captured_count : canonical ? vk_mem_writer_intervals(span, addr, size, &intervals) : 0;
    int canonical_declared = count &&
        resource_effects_buffer_prepare_intervals(captured ? captured : intervals, count, visible);
    for (int i = 0; i < r->nwritten; i++) {
        Range *w = &r->written[i];
        if (w->addr != addr || w->size != size || w->provider != provider || w->buffer != buffer) continue;
        if (captured && (!declared || !canonical_declared)) continue;
        if ((!declared && !w->authority.id) ||
            (canonical && !canonical_declared && !w->host.tickets && !w->host.guard.id)) continue;
        w->cpu_visible &= visible;
        free(intervals);
        return;
    }
    if (r->nwritten == r->cwritten) r->written = grow(r->written, &r->cwritten, sizeof *r->written);
    Range *w = &r->written[r->nwritten++];
    *w = (Range){.addr = addr, .size = size, .back = vk_mem_recorded_write_mirrored(span), .cpu_visible = visible,
                 .provider = vk_mem_recorded_provider_acquire(span), .buffer = buffer};
    // Both observers need exclusion before Vulkan command emission. The canonical ticket names the recorded
    // native import's original host mapping, so remapping the address cannot redirect its completion.
    if (captured && !canonical_declared) {
        intervals = calloc(count, sizeof *intervals);
        if (intervals) memcpy(intervals, captured, count * sizeof *intervals);
        else count = 0;
    }
    if (canonical && (!captured || !canonical_declared))
        w->host = resource_host_write_prepare(intervals, count, RC_REGISTRY_BUFFER, canonical_declared);
    if (!declared)
        rc_registry_write_begin(rc_registry_runtime(), (RcSourceRange){1, addr, size}, RC_REGISTRY_BUFFER, &w->authority);
    if (captured) vk_mem_gpu_pending_span(span, addr, size);
    else vk_mem_gpu_pending(addr, size);
}

static void note_written(VkExec *ex, uint64_t addr, uint64_t size, const VkMemSpan *span) {
    note_buffer_written(ex, addr, size, span, vk_mem_cpu_visible_span(span, addr, size), NULL, 0);
}

static void cancel_unrecorded_writes(VkExec *ex) {
    CbRes *r = ex->dc->res;
    if (!r || ex->dc->res_fence != ex->fence) return;
    while (r->nwritten > r->committed_written) {
        Range *w = &r->written[--r->nwritten];
        resource_host_write_dispose(&w->host, 0, 0, 0);
        vk_mem_recorded_provider_release(w->provider);
        if (w->authority.id) rc_registry_write_cancel(rc_registry_runtime(), w->authority);
    }
    if (r->gpa_writes && !r->committed_gpa) {
        vk_gpa_write_cancel(r->gpa_writes);
        r->gpa_writes = NULL;
    }
}

void vk_exec_draw_cancel_unrecorded(VkExec *ex) {
    if (ex->dc) cancel_unrecorded_writes(ex);
}

static void commit_recorded_writes(VkExec *ex) {
    resource_effects_buffers_commit();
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

typedef struct {
    VkImage image;
    VmaAllocation alloc;
    VkImageView view, sview;
} DrawDummyImage;

typedef struct {
    VkBuffer zbuf;
    VmaAllocation zalloc;
    VkBufferView zview;
    VkBuffer sink;                       // ssbo_info: an unresolved storage buffer a shader writes (zbuf stays zero)
    VmaAllocation sink_alloc;
    VkSampler samp, samp_shadow;
    DrawDummyImage img[DV_COUNT];
} FixedDrawResources;

static FixedDrawResources Z;
static PlatMutex fixed_lock = PLAT_MUTEX_INIT;
static PlatCond fixed_idle = PLAT_COND_INIT;
enum { FIXED_IDLE, FIXED_PREPARING, FIXED_PUBLISHED, FIXED_UNPROVEN, FIXED_RETIRING };
static int fixed_state, fixed_ready;
static uint64_t fixed_upload_sequence;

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

static VkImageCreateInfo dummy_image_info(int i, VkFormat fmt) {
    return (VkImageCreateInfo){.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = dinfo[i].f, .imageType = dinfo[i].t,
                            .format = fmt, .extent = {1, 1, 1}, .mipLevels = 1, .arrayLayers = dinfo[i].layers,
                            .samples = dinfo[i].s, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                     (dinfo[i].s == VK_SAMPLE_COUNT_1_BIT ? VK_IMAGE_USAGE_STORAGE_BIT : 0),
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
}

static VkResult dummy_image_views(VkCtx *c, int i, VkFormat fmt, VkImage image, VkImageView *view, VkImageView *sview) {
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
                                .viewType = dinfo[i].vt, .format = fmt,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, dinfo[i].layers}};
    VkImageView made = VK_NULL_HANDLE;
    VkResult result = vkCreateImageView(c->device, &vi, NULL, &made);
    if (result != VK_SUCCESS) return result;
    if (!made) return VK_ERROR_INITIALIZATION_FAILED;
    *view = made;
    *sview = *view;
    if (dinfo[i].f & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) {
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        made = VK_NULL_HANDLE;
        result = vkCreateImageView(c->device, &vi, NULL, &made);
        if (result != VK_SUCCESS) return result;
        if (!made) return VK_ERROR_INITIALIZATION_FAILED;
        *sview = made;
    }
    return VK_SUCCESS;
}

static void dummy_image_clear(VkCommandBuffer cb, int i, VkImage image, const VkClearColorValue *clear) {
    VkImageMemoryBarrier2 bar = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                 .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                 .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                 .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                 .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                 .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, dinfo[i].layers}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &bar};
    bar.dstStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT, bar.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier2(cb, &di);
    vkCmdClearColorImage(cb, image, VK_IMAGE_LAYOUT_GENERAL, clear, 1, &bar.subresourceRange);
    bar.srcStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT, bar.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    bar.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    bar.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    bar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    vkCmdPipelineBarrier2(cb, &di);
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
static int fixed_peak_add(RcAdmissionVector *total, const RcAdmissionVector *part) {
    for (unsigned d = 0; d < RC_ADMISSION_MAX_DOMAINS; d++) {
        if (part->amount[d] > UINT64_MAX - total->amount[d]) return 0;
        total->amount[d] += part->amount[d];
    }
    return 1;
}

static VkImageViewType res_view_type(uint16_t type);
static int dummy_index(VkImageViewType type, int ms);

#define SD_FORMATS (sizeof tex_format / sizeof *tex_format)
typedef struct {
    uint8_t shape, format;
} StorageStandinKey;
typedef struct {
    StorageStandinKey key;
    DrawDummyImage native;
} StorageStandinItem;
typedef struct {
    StorageStandinItem items[DV_COUNT * SD_FORMATS];
    unsigned count;
    VkResult result;
    RcVmaDependency dependency;
} StorageStandinPlan;

// These are device-lifetime descriptors. No image is replaced while a native set can still contain its view.
// Inspect/publish under the texture lock. Planning and native materialization use the exclusive parked recorder.
static DrawDummyImage SD[DV_COUNT][SD_FORMATS];
static StorageStandinItem storage_unproven[DV_COUNT * SD_FORMATS];
static unsigned storage_unproven_count;
static uint64_t storage_unproven_sequence;

static int storage_standin_key(int shape, int code, StorageStandinKey *key) {
    if (shape < 0 || shape >= DV_COUNT || code < 0 || (unsigned)code >= SD_FORMATS) return 0;
    // Fixed single-sample RGBA views have storage usage. The sampled-MS fixed image does not.
    if (tex_format[code] == VK_FORMAT_R8G8B8A8_UNORM)
        code = dinfo[shape].s == VK_SAMPLE_COUNT_1_BIT ? 0 : 25;
    *key = (StorageStandinKey){(uint8_t)shape, (uint8_t)code};
    return 1;
}

static VkImageView storage_dummy(int shape, int code) {
    StorageStandinKey key;
    if (!storage_standin_key(shape, code, &key)) return VK_NULL_HANDLE;
    return key.format ? SD[key.shape][key.format].sview : Z.img[key.shape].sview;
}

static void storage_standin_destroy(VkCtx *c, DrawDummyImage *image) {
    if (image->sview && image->sview != image->view) vkDestroyImageView(c->device, image->sview, NULL);
    if (image->view) vkDestroyImageView(c->device, image->view, NULL);
    if (image->image || image->alloc) resource_core_vma_destroy_image(c->vma, image->image, image->alloc);
    *image = (DrawDummyImage){0};
}

static VkResult storage_standins_materialize(VkCtx *c, StorageStandinPlan *plan) {
    const VmaAllocationCreateInfo device = {
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT,
    };
    RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = 1};
    VkImageCreateInfo images[DV_COUNT * SD_FORMATS];
    VmaAllocationCreateInfo placement[DV_COUNT * SD_FORMATS];
    RcAdmissionVector total = {{0}};
    plan->dependency = (RcVmaDependency){0};
    for (unsigned i = 0; i < plan->count; i++) {
        StorageStandinKey key = plan->items[i].key;
        VkImageCreateInfo image = dummy_image_info(key.shape, tex_format[key.format]);
        image.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VkImageFormatProperties support;
        VkResult result = vkGetPhysicalDeviceImageFormatProperties(c->phys, image.format, image.imageType,
            image.tiling, image.usage, image.flags, &support);
        if (result != VK_SUCCESS) return result;
        if (!(support.sampleCounts & image.samples) || support.maxArrayLayers < image.arrayLayers)
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        images[i] = image;
        RcAdmissionVector peak;
        result = resource_core_vma_image_peak(&request, &images[i], &device, &placement[i], &peak);
        if (result != VK_SUCCESS) return result;
        if (!fixed_peak_add(&total, &peak)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    RcBudgetTicket reservation = {0};
    resource_core_budget_readiness(1, &plan->dependency.before);
    plan->dependency.selected = 1;
    plan->dependency.peak = total;
    RcAdmissionStatus admitted = resource_core_budget_reserve(request.producer, 1, &total, &reservation);
    if (admitted == RC_ADMISSION_REFUSED || admitted == RC_ADMISSION_NO_RECORDS) return VK_NOT_READY;
    if (admitted != RC_ADMISSION_OK) return VK_ERROR_FEATURE_NOT_PRESENT;
    request.peak_ticket = &reservation;
    RcVmaDependency failed_placement = {0};
    request.dependency = &failed_placement;
    VkResult result = VK_SUCCESS;
    for (unsigned i = 0; i < plan->count && result == VK_SUCCESS; i++) {
        StorageStandinItem *item = &plan->items[i];
        DrawDummyImage *image = &item->native;
        result = resource_core_vma_create_image(&request, c->vma, &images[i], &placement[i],
                                                &image->image, &image->alloc, NULL, NULL);
        if (result == VK_SUCCESS && (!image->image || !image->alloc)) result = VK_ERROR_INITIALIZATION_FAILED;
        if (result == VK_SUCCESS) {
            unsigned shape = item->key.shape;
            VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .image = image->image, .format = images[i].format,
                .viewType = dinfo[shape].f ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : dinfo[shape].vt,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, dinfo[shape].layers}};
            result = vkCreateImageView(c->device, &view, NULL, &image->view);
            if (result == VK_SUCCESS && !image->view) result = VK_ERROR_INITIALIZATION_FAILED;
            if (result == VK_SUCCESS) image->sview = image->view;
        }
    }
    plan->dependency.owner_full = failed_placement.owner_full;
    if (resource_core_budget_cancel(&reservation) != RC_ADMISSION_OK)
        rt_fatal("vk: typed storage stand-ins lost their allocation reservation");
    return result;
}

static int storage_standins_parked(void *opaque) {
    StorageStandinPlan *plan = opaque;
    VkCtx *c = vk_ctx();
    if (storage_unproven_count || !c) {
        plan->result = VK_ERROR_INITIALIZATION_FAILED;
        return 1;
    }
    plan->result = storage_standins_materialize(c, plan);
    uint64_t sequence = 0, completed = 0;
    if (plan->result == VK_SUCCESS && !vk_sync_stopping() && !vk_device_is_lost()) {
        VkCommandBuffer cb = vk_upload_begin();
        if (cb) sequence = vk_upload_recording_sequence(cb);
        if (sequence)
            for (unsigned i = 0; i < plan->count; i++)
                dummy_image_clear(cb, plan->items[i].key.shape, plan->items[i].native.image, &DUMMY_STORAGE);
        vk_upload_end();
        if (sequence && vk_upload_flush(1) >= sequence) vk_upload_progress(NULL, &completed);
        if (!sequence || completed < sequence) plan->result = VK_ERROR_INITIALIZATION_FAILED;
    }
    if (vk_device_is_lost() || vk_sync_stopping()) plan->result = VK_ERROR_DEVICE_LOST;
    if (plan->result != VK_SUCCESS) {
        if (sequence && completed < sequence) {
            memcpy(storage_unproven, plan->items, plan->count * sizeof *plan->items);
            storage_unproven_count = plan->count;
            storage_unproven_sequence = sequence;
        } else for (unsigned i = 0; i < plan->count; i++)
            storage_standin_destroy(c, &plan->items[i].native);
    }
    return 1;
}

VkResult vk_exec_draw_storage_standins_prepare(VkExec *ex, const VkPipeInfo *selected, int allow_ordered) {
    // Existing fully selected recipes are lookup-only. A required cold set has one transaction for every missing key.
    uint8_t needed[DV_COUNT][SD_FORMATS] = {{0}};
    unsigned count = 0;
    int locked = 0;
    for (uint32_t i = 0; i < selected->n_bindings; i++) {
        const VkPipeBinding *binding = &selected->bindings[i];
        if (binding->kind != GFX_RES_IMG || binding->type != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) continue;
        if (!locked) {
            vk_texture_lock();
            locked = 1;
        }
        const GfxShaderRes *r = binding->res;
        StorageStandinKey key;
        if (!storage_standin_key(dummy_index(res_view_type(r->type), (r->type & 0x200) != 0), r->format, &key)) {
            vk_texture_unlock();
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
        if (key.format && !SD[key.shape][key.format].sview && !needed[key.shape][key.format]) {
            needed[key.shape][key.format] = 1;
            count++;
        }
    }
    if (locked) vk_texture_unlock();
    if (!count) return VK_SUCCESS;
    if (!allow_ordered) return VK_NOT_READY;

    StorageStandinPlan plan = {0};
    for (int shape = 0; shape < DV_COUNT; shape++)
        for (unsigned format = 1; format < SD_FORMATS; format++)
            if (needed[shape][format])
                plan.items[plan.count++].key = (StorageStandinKey){(uint8_t)shape, (uint8_t)format};
    uint64_t observed_prior = 0;
    for (;;) {
        VkSyncProgressResult progress = vk_exec_graphics_progress_prepare(ex, storage_standins_parked, &plan);
        if (progress == VK_SYNC_PROGRESS_UNAVAILABLE) return VK_NOT_READY;
        if (progress == VK_SYNC_PROGRESS_STOPPED || progress == VK_SYNC_PROGRESS_STOPPED_AFTER_CUT) {
            // A cleared but unpublished set can be destroyed once its upload is known complete.
            if (plan.result == VK_SUCCESS)
                for (unsigned i = 0; i < plan.count; i++) storage_standin_destroy(vk_ctx(), &plan.items[i].native);
            return VK_ERROR_DEVICE_LOST;
        }
        if (plan.result == VK_SUCCESS) {
            vk_texture_lock();
            for (unsigned i = 0; i < plan.count; i++) {
                StorageStandinItem *item = &plan.items[i];
                DrawDummyImage *entry = &SD[item->key.shape][item->key.format];
                if (entry->image || !item->native.sview) rt_fatal("vk: typed storage stand-in publication changed during prepare");
                *entry = item->native;
            }
            vk_texture_unlock();
            return VK_SUCCESS;
        }
        progress = vk_exec_texture_capacity(ex, &plan.dependency, plan.result, NULL, NULL, &observed_prior);
        if (progress != VK_SYNC_PROGRESS_COMPLETE)
            return progress == VK_SYNC_PROGRESS_STOPPED ? VK_ERROR_DEVICE_LOST : plan.result;
    }
}

static void storage_standins_shutdown(VkCtx *c) {
    uint64_t completed = 0;
    if (storage_unproven_count) vk_upload_progress(NULL, &completed);
    if (storage_unproven_count && completed < storage_unproven_sequence)
        rt_fatal("vk: cannot retire typed storage stand-ins without actual upload completion");
    for (unsigned i = 0; i < storage_unproven_count; i++)
        storage_standin_destroy(c, &storage_unproven[i].native);
    storage_unproven_count = 0;
    storage_unproven_sequence = 0;
    for (int shape = 0; shape < DV_COUNT; shape++)
        for (unsigned format = 1; format < SD_FORMATS; format++)
            storage_standin_destroy(c, &SD[shape][format]);
}

static void fixed_draw_destroy(VkCtx *c, const FixedDrawResources *resources) {
    for (int i = 0; i < DV_COUNT; i++) {
        const DrawDummyImage *img = &resources->img[i];
        if (img->sview && img->sview != img->view) vkDestroyImageView(c->device, img->sview, NULL);
        if (img->view) vkDestroyImageView(c->device, img->view, NULL);
        if (img->image || img->alloc) resource_core_vma_destroy_image(c->vma, img->image, img->alloc);
    }
    if (resources->zview) vkDestroyBufferView(c->device, resources->zview, NULL);
    if (resources->zbuf || resources->zalloc)
        resource_core_vma_destroy_buffer(c->vma, resources->zbuf, resources->zalloc);
    if (resources->sink || resources->sink_alloc)
        resource_core_vma_destroy_buffer(c->vma, resources->sink, resources->sink_alloc);
}

static VkResult fixed_draw_materialize(VkCtx *c, FixedDrawResources *resources, RcAdmissionVector *peak) {
    const VkBufferCreateInfo buffers[] = {
        {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = ZERO_BYTES,
                             .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT},
        {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = ZERO_BYTES,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT}
    };
    // Each fixed resource is long-lived. Pin its dedicated requirements instead of repeatedly reserving a
    // default VMA block for the same small boot bundle.
    const VmaAllocationCreateInfo device = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT};
    const VmaAllocationCreateInfo mapped = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
        .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT |
                 VMA_ALLOCATION_CREATE_MAPPED_BIT,
        .requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
    const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    VmaAllocationCreateInfo buffer_placement[2], image_placement[DV_COUNT];
    VkImageCreateInfo images[DV_COUNT];
    RcVmaRequest request = {.producer = RC_BUDGET_BUFFER, .required = 1};
    RcAdmissionVector total = {{0}}, part;
    for (int i = 0; i < 2; i++) {
        VkResult result = resource_core_vma_buffer_peak(&request, &buffers[i], i ? &device : &mapped,
                                                       &buffer_placement[i], &part);
        if (result != VK_SUCCESS) return result;
        if (!fixed_peak_add(&total, &part)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    for (int i = 0; i < DV_COUNT; i++) {
        images[i] = dummy_image_info(i, format);
        VkResult result = resource_core_vma_image_peak(&request, &images[i], &device, &image_placement[i], &part);
        if (result != VK_SUCCESS) return result;
        if (!fixed_peak_add(&total, &part)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    *peak = total;
    RcBudgetTicket joint = {0};
    RcAdmissionStatus admitted = resource_core_budget_reserve(request.producer, request.required, peak, &joint);
    if (admitted == RC_ADMISSION_REFUSED || admitted == RC_ADMISSION_NO_RECORDS) return VK_NOT_READY;
    if (admitted == RC_ADMISSION_UNSUPPORTED) return VK_ERROR_FEATURE_NOT_PRESENT;
    if (admitted != RC_ADMISSION_OK) return VK_ERROR_INITIALIZATION_FAILED;
    request.peak_ticket = &joint;

    VmaAllocationInfo info = {0};
    VkResult result = resource_core_vma_create_buffer(&request, c->vma, &buffers[0], &buffer_placement[0],
                                                      &resources->zbuf, &resources->zalloc, &info, NULL);
    if (result == VK_SUCCESS && (!resources->zbuf || !resources->zalloc || !info.pMappedData))
        result = VK_ERROR_MEMORY_MAP_FAILED;
    if (result == VK_SUCCESS) {
        memset(info.pMappedData, 0, ZERO_BYTES);
        VkBufferViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = resources->zbuf,
                                       .format = VK_FORMAT_R32G32B32A32_SFLOAT, .range = ZERO_BYTES};
        VkBufferView made = VK_NULL_HANDLE;
        result = vkCreateBufferView(c->device, &view, NULL, &made);
        if (result == VK_SUCCESS) {
            resources->zview = made;
            if (!made) result = VK_ERROR_INITIALIZATION_FAILED;
        }
    }
    if (result == VK_SUCCESS)
        result = resource_core_vma_create_buffer(&request, c->vma, &buffers[1], &buffer_placement[1],
                                                 &resources->sink, &resources->sink_alloc, NULL, NULL);
    if (result == VK_SUCCESS && (!resources->sink || !resources->sink_alloc)) result = VK_ERROR_INITIALIZATION_FAILED;
    for (int i = 0; result == VK_SUCCESS && i < DV_COUNT; i++) {
        DrawDummyImage *img = &resources->img[i];
        result = resource_core_vma_create_image(&request, c->vma, &images[i], &image_placement[i],
                                                &img->image, &img->alloc, NULL, NULL);
        if (result == VK_SUCCESS && (!img->image || !img->alloc)) result = VK_ERROR_INITIALIZATION_FAILED;
        if (result == VK_SUCCESS) result = dummy_image_views(c, i, format, img->image, &img->view, &img->sview);
    }
    if (resource_core_budget_cancel(&joint) != RC_ADMISSION_OK)
        rt_fatal("vk: fixed draw resources lost their capacity reservation");
    if (result != VK_SUCCESS) return result;

    samp_par sp;
    memset(&sp, 0, sizeof sp);
    sp.lod_max = 1000.0f;
    resources->samp = vk_sampler_for(&sp);
    sp.cmp_mode = 1, sp.cmp_func = NVN_DEPTH_FUNC_ALWAYS;
    resources->samp_shadow = vk_sampler_for(&sp);
    return resources->samp && resources->samp_shadow ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
}

int vk_exec_draw_fixed_ready(void) {
    return __atomic_load_n(&fixed_ready, __ATOMIC_ACQUIRE);
}

static void fixed_require(void) {
    if (!vk_exec_draw_fixed_ready()) rt_fatal("vk: fixed draw resources were not prepared before recording");
}

VkResult vk_exec_draw_fixed_prepare(RcAdmissionVector *peak) {
    if (!peak) return VK_ERROR_INITIALIZATION_FAILED;
    *peak = (RcAdmissionVector){{0}};
    if (vk_device_is_lost()) return VK_ERROR_DEVICE_LOST;
    plat_mutex_lock(&fixed_lock);
    while (fixed_state == FIXED_PREPARING || fixed_state == FIXED_RETIRING)
        plat_cond_wait(&fixed_idle, &fixed_lock);
    VkResult result = vk_device_is_lost() ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
    if (result != VK_SUCCESS || fixed_state == FIXED_PUBLISHED || fixed_state == FIXED_UNPROVEN) {
        if (result == VK_SUCCESS && fixed_state == FIXED_UNPROVEN) result = VK_ERROR_INITIALIZATION_FAILED;
        plat_mutex_unlock(&fixed_lock);
        return result;
    }
    fixed_state = FIXED_PREPARING;
    plat_mutex_unlock(&fixed_lock);

    VkCtx *c = vk_ctx();
    FixedDrawResources pending = {0};
    uint64_t sequence = 0;
    result = c ? fixed_draw_materialize(c, &pending, peak) : VK_ERROR_INITIALIZATION_FAILED;
    if (vk_device_is_lost()) result = VK_ERROR_DEVICE_LOST;
    if (result == VK_SUCCESS) {
        VkCommandBuffer cb = vk_upload_begin();
        if (cb) sequence = vk_upload_recording_sequence(cb);
        if (sequence)
            for (int i = 0; i < DV_COUNT; i++) dummy_image_clear(cb, i, pending.img[i].image, &DUMMY_SAMPLED);
        vk_upload_end();
        uint64_t flushed = sequence ? vk_upload_flush(1) : 0, completed = 0;
        if (flushed >= sequence && sequence) vk_upload_progress(NULL, &completed);
        if (vk_device_is_lost()) result = VK_ERROR_DEVICE_LOST;
        else if (!sequence || completed < sequence) result = VK_ERROR_INITIALIZATION_FAILED;
    }
    if (result != VK_SUCCESS && !sequence && c) fixed_draw_destroy(c, &pending);

    plat_mutex_lock(&fixed_lock);
    if (sequence) {
        Z = pending;
        fixed_upload_sequence = sequence;
        fixed_state = result == VK_SUCCESS ? FIXED_PUBLISHED : FIXED_UNPROVEN;
        if (result == VK_SUCCESS) __atomic_store_n(&fixed_ready, 1, __ATOMIC_RELEASE);
    } else fixed_state = FIXED_IDLE;
    plat_cond_broadcast(&fixed_idle);
    plat_mutex_unlock(&fixed_lock);
    return result;
}

void vk_exec_draw_fixed_shutdown(void) {
    if (vk_device_is_lost()) return;
    plat_mutex_lock(&fixed_lock);
    while (fixed_state == FIXED_PREPARING || fixed_state == FIXED_RETIRING)
        plat_cond_wait(&fixed_idle, &fixed_lock);
    VkCtx *c = vk_ctx();
    if (!c || fixed_state == FIXED_IDLE || vk_device_is_lost()) {
        plat_mutex_unlock(&fixed_lock);
        return;
    }
    int published = fixed_state == FIXED_PUBLISHED;
    uint64_t sequence = fixed_upload_sequence;
    fixed_state = FIXED_RETIRING;
    __atomic_store_n(&fixed_ready, 0, __ATOMIC_RELEASE);
    plat_mutex_unlock(&fixed_lock);

    uint64_t completed = 0;
    if (!published) vk_upload_progress(NULL, &completed);
    int releasable = !vk_device_is_lost() && (published || completed >= sequence);
    if (releasable) fixed_draw_destroy(c, &Z);

    plat_mutex_lock(&fixed_lock);
    if (releasable) {
        Z = (FixedDrawResources){0};
        fixed_upload_sequence = 0;
    }
    fixed_state = releasable ? FIXED_IDLE : FIXED_UNPROVEN;
    plat_cond_broadcast(&fixed_idle);
    plat_mutex_unlock(&fixed_lock);
}

static void twins_release(VkCtx *c);
static void fallback_scratch_shutdown(VkCtx *c);

void vk_exec_draw_fallback_shutdown(void) {
    VkCtx *c = vk_ctx();
    if (!c || vk_device_is_lost()) return;
    twins_release(c);
    storage_standins_shutdown(c);
    fallback_scratch_shutdown(c);
}

// The draw-local resources are released after an idle probe. Fixed stand-ins belong to the device shutdown.
static void mesh_ring_release(VkCtx *c);
static void pool_marks_release(VkCtx *c);
static void pool_requirement_reset(void);
void vk_exec_texture_publications_clear(void);

static void player_mesh_shutdown(void);

void vk_exec_draw_shutdown(void) {
    vk_exec_texture_publications_clear();
    player_mesh_shutdown();
    // Shutdown already requires that no context is recording. The worker shells persist, but no prepared entry
    // may retain a recipe or a CbRes association after their backing tables are destroyed below.
    plat_mutex_lock(&prepared_context_lock);
    prepared_dispose(&dc_main);
    effect_memo_release(&dc_main);
    free(dc_main.effect_read_workspace);dc_main.effect_read_workspace=NULL;dc_main.effect_read_workspace_bytes=0;
    free(dc_main.effect_workspace); dc_main.effect_workspace = NULL; dc_main.effect_workspace_bytes = 0;
    for (DrawCtx *ctx = prepared_contexts; ctx; ctx = ctx->prep_next_context) {
        prepared_dispose(ctx);
        effect_memo_release(ctx);
        free(ctx->effect_read_workspace);ctx->effect_read_workspace=NULL;ctx->effect_read_workspace_bytes=0;
        free(ctx->effect_workspace); ctx->effect_workspace = NULL; ctx->effect_workspace_bytes = 0;
    }
    plat_mutex_unlock(&prepared_context_lock);
    vk_gpu_passes_stop_capture();
    if (vk_ctx()) mesh_ring_release(vk_ctx()), pool_marks_release(vk_ctx());   // made without the stand-ins below too
    VkCtx *c = vk_ctx();
    if (!c) return;
    vk_exec_draw_fallback_shutdown();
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
    for (int i = 0; i < nspare_pool; i++) vkDestroyDescriptorPool(c->device, spare_pool[i], NULL);
    nspare_pool = 0;
    while (spare_packets) {
        PacketBlock *next = spare_packets->next;
        free(spare_packets), spare_packets = next;
    }
    nspare_packets = 0;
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
typedef struct ViewNode { struct ViewNode *next; ViewKey k; VkImageView view; } ViewNode;
static nvn_hmap view_of;                 // ViewKey -> VkImageView
static nvn_hmap views_by_image;          // VkImage -> its first ViewNode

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
static _Thread_local int flat3d_pool_consuming;
static int texture_view_key(const VkTexImage *img, const view_t *v, int hv, uint16_t rtype, int storage, ViewKey *out) {
    VkImageViewType vt = res_view_type(rtype);
    int ms = (rtype & 0x200) != 0;
    if ((img->samples > 1) != ms || (storage && ms)) return 0;
    if (storage && !(img->usage & VK_IMAGE_USAGE_STORAGE_BIT)) return 0;
    int cube = vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    int ok = 0;
    switch (vt) {
    case VK_IMAGE_VIEW_TYPE_1D:
    case VK_IMAGE_VIEW_TYPE_1D_ARRAY: ok = img->type == VK_IMAGE_TYPE_1D; break;
    case VK_IMAGE_VIEW_TYPE_3D: ok = img->type == VK_IMAGE_TYPE_3D; break;
    case VK_IMAGE_VIEW_TYPE_CUBE:
    case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
        ok = img->type == VK_IMAGE_TYPE_2D && (img->view_type == VK_IMAGE_VIEW_TYPE_CUBE || img->view_type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY);
        break;
    default: ok = img->type == VK_IMAGE_TYPE_2D; break;
    }
    if (!ok) return 0;
    uint32_t l0 = hv && v->set_levels ? v->base_level : 0;
    uint32_t nl;
    if (img->skip) {
        // Texture detail (vk_texture.c): the image was made without the game's top img->skip levels, so the view's
        // levels [l0, end) of the game are the image's [l0 - skip, end - skip). A view that names only levels the image
        // lacks shows the first one it has: the nearest content, where a stand-in would show none.
        uint32_t sk = img->skip, all = img->levels + sk;
        if (l0 >= all) return 0;
        uint32_t end = hv && v->set_levels && v->nlevels ? l0 + v->nlevels : all;
        if (end > all) end = all;
        l0 = l0 > sk ? l0 - sk : 0;
        end = end > sk ? end - sk : 1;
        nl = end > l0 ? end - l0 : 1;
    } else {
        if (l0 >= img->levels) return 0;
        nl = hv && v->set_levels && v->nlevels ? v->nlevels : img->levels - l0;
        if (l0 + nl > img->levels) nl = img->levels - l0;
    }
    if (storage) nl = 1;
    uint32_t y0 = 0, ny = 1;
    if (vt != VK_IMAGE_VIEW_TYPE_3D) {
        y0 = hv && v->set_layers ? v->min_layer : 0;
        if (y0 >= img->layers) return 0;
        uint32_t rest = hv && v->set_layers && v->nlayers ? v->nlayers : img->layers - y0;
        if (y0 + rest > img->layers) rest = img->layers - y0;
        if (vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_2D) ny = 1;
        else if (vt == VK_IMAGE_VIEW_TYPE_CUBE) ny = 6;
        else if (vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) ny = rest / 6 * 6;
        else ny = rest;
        if (!ny || y0 + ny > img->layers) return 0;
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
    *out = (ViewKey){img->image, vf, vt, aspect, l0, nl, y0, ny, swz};
    return 1;
}

static VkImageView get_view_actual(VkExec *ex, const VkTexImage *img, const view_t *v, int hv, uint16_t rtype, int storage,
                                   VkImage *actual, int required, VkTextureReadKey key) {
    if (actual) *actual = VK_NULL_HANDLE;
    if (!storage && !(rtype & 0x200) && img->samples <= 1 && img->type == VK_IMAGE_TYPE_2D &&
        res_view_type(rtype) == VK_IMAGE_VIEW_TYPE_3D) {
        img = vk_texture_flat3d_selected_locked(img, key, hv && v->set_layers ? v->min_layer : 0, VK_NULL_HANDLE, required);
        if (!img) return VK_NULL_HANDLE;
    }
    ViewKey k;
    if (!texture_view_key(img, v, hv, rtype, storage, &k)) return VK_NULL_HANDLE;
    if (actual) *actual = k.image;
    if (!view_of.klen) nvn_hm_init(&view_of, sizeof(ViewKey)), nvn_hm_init(&views_by_image, sizeof(VkImage));
    VkImageView found = img->gone ? VK_NULL_HANDLE : (VkImageView)nvn_hm_get(&view_of, &k);
    if (found) return found;
    VkImageViewCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = k.image, .viewType = k.type,
                                .format = k.format,
                                .components = {swz_of(k.swz & 0xff), swz_of(k.swz >> 8 & 0xff),
                                               swz_of(k.swz >> 16 & 0xff), swz_of(k.swz >> 24)},
                                .subresourceRange = {k.aspect, k.level0, k.levels, k.layer0, k.layers}};
    VkImageViewUsageCreateInfo use = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
                                      .usage = VK_IMAGE_USAGE_SAMPLED_BIT};
    if (img->block_views) ci.pNext = &use;   // the image's COLOR_ATTACHMENT usage is its block views' (vk_texture.c)
    VkImageView view;
    if (vkCreateImageView(vk_ctx()->device, &ci, NULL, &view) != VK_SUCCESS) return VK_NULL_HANDLE;
    // Captured instances may outlive their logical owner and its cache purge. Their scene holds keep the image
    // alive, but newly created views must follow that scene instead of reintroducing a retired cache key.
    if (img->gone) { vk_defer_view(view); return view; }
    ViewNode *n = malloc(sizeof *n);
    if (!n) rt_fatal("vk: out of memory");
    *n = (ViewNode){nvn_hm_get(&views_by_image, &img->image), k, view};
    nvn_hm_put(&views_by_image, &img->image, n);
    nvn_hm_put(&view_of, &k, (void *)view);
    return view;
}

static VkImageView alias_sample_view_locked(VkTextureAliasRead *alias, const VkTexImage *image, const view_t *view,
                                            int has_view, uint16_t type) {
    ViewKey key;
    if (!texture_view_key(image, view, has_view, type, 0, &key)) return VK_NULL_HANDLE;
    const VkImageViewCreateInfo create = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = key.image, .viewType = key.type, .format = key.format,
        .components = {swz_of(key.swz & 0xff), swz_of(key.swz >> 8 & 0xff),
                       swz_of(key.swz >> 16 & 0xff), swz_of(key.swz >> 24)},
        .subresourceRange = {key.aspect, key.level0, key.levels, key.layer0, key.layers}};
    return vk_texture_alias_read_view_locked(alias, &create);
}

// Callers without substitution-sensitive ownership use the ordinary image-view result.
static VkImageView get_view(VkExec *ex, const VkTexImage *img, const view_t *v, int hv, uint16_t rtype, int storage) {
    return get_view_actual(ex, img, v, hv, rtype, storage, NULL, 0, (VkTextureReadKey){0});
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
    VkImageView view = img->gone ? VK_NULL_HANDLE : (VkImageView)nvn_hm_get(&view_of, &k);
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
        ViewNode *n = malloc(sizeof *n);
        if (!n) rt_fatal("vk: out of memory");
        *n = (ViewNode){nvn_hm_get(&views_by_image, &img->image), k, view};
        nvn_hm_put(&views_by_image, &img->image, n);
        nvn_hm_put(&view_of, &k, (void *)view);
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
static uint64_t token_of(uint64_t h) { return h ? vk_texture_pool_slot_token(vk_exec_texture_pool(), NVN_HANDLE_TEX(h)) : 1; }

static int registered_slot_locked(int logical) {
    return vk_texture_pool_slot_locked(vk_exec_texture_pool(), logical);
}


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
static int answer_of_handle(uint64_t h,int image,uint8_t *type,uint8_t *format,int metadata_only) {
    view_t v={0};VkTexImage metadata={0};int hv=0;
    *type=*format=0;
    int resolved=h?vk_texture_metadata_locked((int)(h&0xfffff),&metadata,&v,&hv):0;
    if(resolved<0){
        if(metadata_only)return 0;
        // Only ambiguous metadata takes the compatibility resolver. Preserve its ordered retry signal, including
        // mandatory compute dispatches that must not mistake an unavailable answer for an untranslated shader.
        __atomic_add_fetch(&effect_metadata_unavailable,1,__ATOMIC_RELAXED);
        const VkTexImage *actual=vk_texture_current_registration_locked(NVN_HANDLE_TEX(h),&v,&hv);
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
    uint64_t scope = vk_texture_registration_scope_token();
    if (c->texture_pool != ex->tex_pool || c->registration_scope != scope) {
        memset(c, 0, sizeof *c);
        c->texture_pool = ex->tex_pool;
        c->registration_scope = scope;
    }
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
        if(!answer_of_handle(h,image,&next,&fmt,0)) { *tok=0;return 0; }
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
static void shader_answer_local(const uint8_t *ctl,GfxShaderAnswers *a) {
    for(int k=0;k<3;k++) {
        uint32_t size;
        memcpy(&size,ctl_local(ctl)+4*k,4);
        a->local[k]=(uint16_t)(size?size:1);
    }
}

static int answers_for(VkExec *ex, int st, const uint8_t *ctl, uint32_t mask, GfxShaderAnswers *a) {
    memset(a, 0, sizeof *a);
    if (st == NVN_STAGE_VS) vk_pipeline_answers(&ex->pipe, a, NULL);
    else if (st == NVN_STAGE_FS) vk_pipeline_answers(&ex->pipe, NULL, a);
    else shader_answer_local(ctl,a);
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
static const GfxShader *shader_for_resolve_answers_mode(VkExec *ex, int st, int *present, int *pending, uint32_t await_ms,
                                                  const GfxShaderAnswers *captured_answers, int lookup_only) {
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
    if (lookup_only) { if (pending) *pending = 1; return NULL; }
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
static const GfxShader *shader_for_resolve_answers(VkExec *ex, int st, int *present, int *pending, uint32_t await_ms,
                                                  const GfxShaderAnswers *captured_answers) {
    return shader_for_resolve_answers_mode(ex, st, present, pending, await_ms, captured_answers, 0);
}
static const GfxShader *shader_for_resolve(VkExec *ex,int st,int *present,int *pending,uint32_t await_ms) {
    return shader_for_resolve_answers(ex,st,present,pending,await_ms,NULL);
}

#include "vk_shader_packet.h"

// ---- descriptors

static _Thread_local VkExecGraphicsScratch *graphics_payload_current, *graphics_payload_bound;

// The mesh fallback (below, "mesh fallback") runs a program's task and mesh stages as compute modules: while it binds
// one's resources, a compute module's bindings are those of this NVN stage (6 task, 7 mesh), not of the compute stage
// (DrawCtx.mfb_stage).

static int nvn_stage_of(int gfx_stage) {
    if (gfx_stage == GFX_STAGE_CS && dc->mfb_stage) return dc->mfb_stage;
    return gfx_stage == GFX_STAGE_VS ? NVN_STAGE_VS : gfx_stage == GFX_STAGE_FS ? NVN_STAGE_FS
         : gfx_stage == GFX_STAGE_TS ? NVN_STAGE_TASK : gfx_stage == GFX_STAGE_MS ? NVN_STAGE_MESH : NVN_STAGE_CS;
}

static int graphics_payload_align(VkDeviceSize value, VkDeviceSize alignment, VkDeviceSize *out) {
    VkDeviceSize mask = alignment - 1;
    if (value > UINT64_MAX - mask) return 0;
    *out = (value + mask) & ~mask;
    return 1;
}

static int graphics_payload_demand_at(const VkPipeInfo *info, VkDeviceSize alignment, int c0_enabled,
                                      int stage_override, GraphicsPayloadDemand *out) {
    VkPipelineBindPoint point = stage_override ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
    if (!info || info->bind_point != point || info->n_bindings > MAX_BINDINGS ||
        info->n_sets > 2 || (info->n_bindings && !info->bindings) || !alignment || (alignment & (alignment - 1)))
        return 0;

    GraphicsPayloadDemand plan = {.alignment = alignment < 256 ? 256 : alignment};
    for (uint32_t i = 0; i < info->n_bindings; i++) {
        const VkPipeBinding *b = &info->bindings[i];
        if (b->kind != VK_PIPE_SUPPORT && b->kind != GFX_RES_UBO) continue;
        if (b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) return 0;
        if (b->kind == VK_PIPE_SUPPORT) {
            if (b->count > 1) return 0;
            plan.slots |= 1u << GRAPHICS_PAYLOAD_SUPPORT;
        } else {
            if (!b->res || (stage_override ? b->stage != GFX_STAGE_CS :
                b->stage != GFX_STAGE_VS && b->stage != GFX_STAGE_FS &&
                b->stage != GFX_STAGE_TS && b->stage != GFX_STAGE_MS)) return 0;
            int first = b->res->slot, count = b->count ? b->count : 1;
            unsigned stage = stage_override ? stage_override : nvn_stage_of(b->stage);
            if (c0_enabled && first <= 0 && first + count > 0) plan.slots |= 1u << stage;
        }
    }
    for (unsigned slot = 0; slot < GRAPHICS_PAYLOAD_SLOTS; slot++) {
        if (!(plan.slots & (1u << slot))) continue;
        VkDeviceSize bytes = slot == GRAPHICS_PAYLOAD_SUPPORT ? SUPPORT_BYTES : VK_C0_BYTES, stride;
        if (!graphics_payload_align(bytes, plan.alignment, &stride) || plan.bytes > UINT64_MAX - stride) return 0;
        plan.offsets[slot] = plan.bytes;
        plan.bytes += stride;
    }
    *out = plan;
    return 1;
}

static int graphics_payload_demand(const VkPipeInfo *info, VkDeviceSize alignment, int c0_enabled,
                                   GraphicsPayloadDemand *out) {
    return graphics_payload_demand_at(info, alignment, c0_enabled, 0, out);
}

static int graphics_payload_fit(const GraphicsPayloadDemand *demand, const Chunk *chunk, VkDeviceSize *start) {
    VkDeviceSize aligned;
    if (!graphics_payload_align(chunk->used, demand->alignment, &aligned) || aligned > chunk->size ||
        demand->bytes > chunk->size - aligned) return 0;
    *start = aligned;
    return 1;
}

static uint8_t *graphics_payload_view(const VkExecGraphicsScratch *grant, unsigned slot,
                                     VkDescriptorBufferInfo *view) {
    if (!grant || slot >= GRAPHICS_PAYLOAD_SLOTS || !(grant->demand.slots & (1u << slot))) return NULL;
    const Chunk *chunk = &grant->slab->chunk;
    VkDeviceSize offset = grant->start + grant->demand.offsets[slot];
    VkDeviceSize bytes = slot == GRAPHICS_PAYLOAD_SUPPORT ? SUPPORT_BYTES : VK_C0_BYTES;
    *view = (VkDescriptorBufferInfo){chunk->buf, offset, bytes};
    return chunk->map + offset;
}

static void graphics_payload_bind_restore(VkExecGraphicsScratch **prior) {
    graphics_payload_bound = *prior;
}

static VkDescriptorBufferInfo zero_info(uint64_t max) {
    return (VkDescriptorBufferInfo){Z.zbuf, 0, max < ZERO_BYTES ? max : ZERO_BYTES};
}

// Per-binding descriptor reuse (bind_resources, PB): while a descriptor that may be kept resolves, pb_cap is where its
// census count goes, so a later reuse counts the same bytes again; pb_spoiled is set when the resolution copied guest
// bytes into transient memory or counted more than once, and such a descriptor is not kept (both in DrawCtx).

// vk_mem_count, with the retained buffer result's census contribution when one is being built.
static void count_use(DrawCtx *cx, int cls, int use, uint64_t n) {
    vk_mem_count(cls, use, n);
    if (cx->pb_cap) {
        if (cx->pb_cap->has) cx->pb_spoiled = 1;
        else *cx->pb_cap = (PbCount){cls, use, 1, n};
    }

}

// A buffer descriptor for [addr, addr+size) of guest memory: its backing (a pool's VRAM mirror when it has one) when
// aligned, or a transient copy for reads from an unaligned host offset. Stores require the actual backing so that
// subsequent GPU consumers see them and the memory adapter can reconcile mirror or shadow contents with the guest.
static int bind_range(VkExec *ex, uint64_t addr, uint64_t size, uint64_t align, uint64_t max, int use, int written,
                      VkDescriptorBufferInfo *out) {
    VkMemSpan sp;
    if (!addr || !vk_mem_resolve(addr, 1, &sp)) return 0;
    uint64_t n = size && size < sp.avail ? size : sp.avail;
    if (n > max) n = max;
    if (!n) return 0;
    if (sp.offset % align == 0) {
        VK_MEM_USE(sp);
        *out = (VkDescriptorBufferInfo){sp.buffer, sp.offset, n};
        if (written) {
            note_written(ex, addr, n, &sp);
            vk_mem_gpu_wrote_shader(&sp, n);
            vk_usnap_drop(addr, n);
        }
        count_use(ex->dc, sp.cls, use, n);
        VK_MEM_BOUND(sp);
        return 1;
    }
    if (written) {
        vk_exec_required_graphics_unavailable(ex, 0, "storage write has no aligned native destination");
        return 0;
    }
    if (sp.alloc) return 0;
    VkBuffer b;
    VkDeviceSize o;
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
    const VkCtx *c = vk_ctx();
    const VkPhysicalDeviceLimits *l = &c->props.limits;
    LIM.ubo_align = l->minUniformBufferOffsetAlignment, LIM.sbo_max = l->maxStorageBufferRange;
    // vk_caps_init may raise the cached limit to force guest address rounding in translated shaders.
    // The original device limit still determines whether the selected buffer offset is legal in Vulkan.
    VkPhysicalDeviceProperties native;
    vkGetPhysicalDeviceProperties(c->phys, &native);
    LIM.sbo_align = native.limits.minStorageBufferOffsetAlignment;
    __atomic_store_n(&LIM.ubo_max, l->maxUniformBufferRange, __ATOMIC_RELEASE);
}

static int uniform_native_descriptor(VkExec *ex, uint64_t addr, uint64_t size, uint64_t alignment,
                                     RcRegistryPosition read, int use, VkDescriptorBufferInfo *out) {
    VkMemSpan span;
    VkMemSpanCapture *capture = NULL;
    if (vk_mem_span_native_input(addr, size, 0, &span, &capture) != RC_REGISTRY_OK) return 0;
    VkDescriptorBufferInfo snapshot;
    if (!span.buffer || span.avail != size || span.offset % alignment ||
        vk_usnap_resolve_at(addr, size, alignment, read, &snapshot, NULL) != VK_USNAP_RESOLVE_NATIVE_ONLY ||
        !vk_mem_span_record_input(capture, &span)) {
        vk_mem_span_capture_release(&capture);
        return 0;
    }
    vk_exec_record_native_input_provider(ex, &capture);
    *out = (VkDescriptorBufferInfo){span.buffer, span.offset, size};
    count_use(ex->dc, span.cls, use, size);
    VK_MEM_BOUND(span);
    return 1;
}

static int uniform_native_update_descriptor(VkExec *ex, uint64_t addr, uint64_t size, uint64_t alignment,
                                            RcRegistryPosition read, int use, VkDescriptorBufferInfo *out) {
    if (read.scene != ex->fence) return 0;
    VkMemSpan span;
    VkMemSpanCapture *capture = NULL;
    if (vk_mem_span_native_input(addr, size, 0, &span, &capture) != RC_REGISTRY_OK) return 0;
    int valid = span.buffer && span.avail >= size && span.offset % alignment == 0 &&
        vk_exec_uniform_update_native(ex, addr, size, &span, capture) == VK_EXEC_UNIFORM_UPDATE_READY &&
        vk_mem_span_record_input(capture, &span);
    if (valid) {
        vk_exec_record_native_input_provider(ex, &capture);
        *out = (VkDescriptorBufferInfo){span.buffer, span.offset, size};
        count_use(ex->dc, span.cls, use, size);
        VK_MEM_BOUND(span);
    }
    vk_mem_span_capture_release(&capture);
    return valid;
}

static void uniform_input_refused(VkExec *ex, int required, VkUsnapResolveResult status) {
    ex->dc->pb_spoiled = 1;
    if (!required) return;
    static volatile int32_t logged;
    if (plat_inc32(&logged) <= 16)
        rt_log("vk: required uniform input refused (%d) at scene %llu operation %llu",
               (int)status, (unsigned long long)ex->fence, (unsigned long long)ex->resource_op);
    vk_exec_required_graphics_unavailable(ex, 0, "required uniform input has no usable capture or native provider");
}

static int uniform_buffer_descriptor(VkExec *ex, uint64_t addr, uint64_t size, uint64_t alignment,
                                     int required, int use, VkDescriptorBufferInfo *out, const uint8_t **bytes) {
    DrawCtx *const cx = ex->dc;
    *out = (VkDescriptorBufferInfo){0};
    if (bytes) *bytes = NULL;
    if (vk_exec_recording_failed()) {
        cx->pb_spoiled = 1;
        return 0;
    }
    if (!size || size > UINT64_MAX - addr || !alignment) {
        uniform_input_refused(ex, required, VK_USNAP_RESOLVE_UNAVAILABLE);
        return 0;
    }
    RcRegistryPosition read = vk_exec_resource_position();
    VkUsnapLease lease;
    VkDescriptorBufferInfo captured;
    VkUsnapResolveResult status = vk_usnap_resolve_at(addr, size, alignment, read, &captured, &lease);
    if (status == VK_USNAP_RESOLVE_READY) {
        if (cx->prep_capture) *cx->prep_capture = lease;
        else cx->pb_spoiled = 1; // Legacy per-binding memos cannot retain a finite snapshot lease.
        count_use(cx, VK_MCLS_SCRATCH, use, captured.range);
        const uint8_t *map = bytes ? vk_usnap_map() : NULL;
        if (map) *bytes = map + captured.offset;
        *out = captured;
        return 1;
    }
    cx->pb_spoiled = 1;
    if (status == VK_USNAP_RESOLVE_NATIVE_ONLY && uniform_native_descriptor(ex, addr, size, alignment, read, use, out))
        return 1;
    if ((status == VK_USNAP_RESOLVE_ORDERED_PRODUCER || status == VK_USNAP_RESOLVE_SOURCE_ADVANCED) &&
        uniform_native_update_descriptor(ex, addr, size, alignment, read, use, out)) return 1;
    // An earlier producer classification does not prove this particular native provider has the whole input.
    uniform_input_refused(ex, required, status);
    return 0;
}

// Per-object motion (section at the end): while it records a draw again, these replace the uniform bindings of the
// vertex stage's slots 18-20 (last frame's camera, bones and place) and the fragment stage's slot 3 (its parameters)
// (DrawCtx.mo_ovr).

static int pool_index_bind_active(const VkExec *);
static int pool_index_bind_layout(VkExec *, const VkPipeInfo *);
static int pool_index_bind_input(VkExec *, int stage, int slot, const GfxShaderRes *, VkDescriptorBufferInfo *);
static VkDescriptorBufferInfo ubo_info_for(VkExec *ex, int st, int slot, int required) {
    DrawCtx *const cx = ex->dc;
    if (cx->mo_ovr_on && (st == NVN_STAGE_VS || st == NVN_STAGE_FS) && slot >= 0 && slot < 32 &&
        cx->mo_ovr[st][slot].buffer)
        return cx->mo_ovr[st][slot];
    VkDescriptorBufferInfo captured;
    if (slot == 0 && c0_on() && graphics_payload_bound) {
        const uint8_t *bytes = graphics_payload_view(graphics_payload_bound, (unsigned)st, &captured);
        if (!bytes) rt_fatal("vk: selected graphics layout has no C0 scratch span for stage %d", st);
        graphics_payload_bound->exposed = 1;
        effect_uniform_record(ex, st, 0, captured, bytes);
        return captured;
    }
    if (slot == 0 && st == NVN_STAGE_CS && c0_on()) {
        VkExecBufferScratchReceipt *receipt = buffer_scratch_recording(ex);
        const uint8_t *bytes = buffer_scratch_view(receipt, NVN_STAGE_CS, &captured);
        if (bytes) {
            buffer_scratch_expose(ex, receipt);
            effect_uniform_record(ex, st, slot, captured, bytes);
            return captured;
        }
    }
    if (required && pool_index_bind_input(ex, st, slot, NULL, &captured)) return captured;
    if (required && effect_uniform_descriptor(ex, st, slot, &captured)) {
        if (slot >= 3) cx->pb_spoiled = 1;
        return captured;
    }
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
            if (c1 < len && bind_range(ex, (uint64_t)(uintptr_t)code + c1, len - c1, align, max, VK_MUSE_UBO, 0, &bi)) {
                effect_uniform_record(ex,st,1,bi,code+c1);return bi;
            }
        }
    } else if (slot >= 3 && slot - 3 < 18) {
        const p_bind_buf *b = &ex->ubo[st][slot - 3];
        if (!b->addr) return zero_info(max);
        uint64_t size = b->size < max ? b->size : max;
        const uint8_t *bytes;
        if (!uniform_buffer_descriptor(ex, b->addr, size, align, required, VK_MUSE_UBO, &bi, &bytes))
            return (VkDescriptorBufferInfo){0};
        if (required && bytes) effect_uniform_record(ex, st, slot, bi, bytes);
        return bi;
    }
    return zero_info(max);
}

static VkDescriptorBufferInfo ubo_info(VkExec *ex, int st, int slot) {
    return ubo_info_for(ex, st, slot, !ex->dc->mo_ovr_on);
}

typedef struct {
    uint32_t set,binding;
    uint64_t addr,size,authority_size;
    VkDescriptorBufferInfo descriptor;
    VkMemSpan span;
    const uint8_t *bytes;
    const GfxShaderRes *resource;
    VkMemSpanCapture *native;
    RcInterval *mapped;
    uint32_t mapped_count;
    int immutable,written,visible,recorded;
} EffectStorageCapture;
typedef struct {
    const GfxShaderRes *resource;
    VkMemSpan span;
    VkMemSpanCapture *capture;
    RcInterval *ranges;
    RcRegistryPosition read;
    uint64_t value;
    uint32_t count;
    int stage;
    p_bind_buf binding;
    int prepared;
    EffectStorageCapture output;
} DeviceStoragePointer;

typedef struct {
    VkExec *ex;
    const GfxShader *shader;
    int stage;
    uint32_t groups[3], base_instance;
    uint8_t c0[VK_C0_BYTES];
    int c0_ready;
    VkUsnapLease lease[32];
    uint32_t leased;
    VkDescriptorBufferInfo uniform[32];
    const uint8_t *uniform_bytes[32];
    uint32_t uniforms;
    EffectStorageCapture *storage;
    uint32_t storage_count,storage_capacity,native_storage;
    const DeviceStoragePointer *pointer_sources;
    uint32_t pointer_count;
    RcRegistryPosition read_position;
    int narrowed;
    uint32_t vertex_lo,vertex_hi,instance_lo,instance_hi;
    int vertices_known,direct_dispatch,read_proof_active,native_bindings;
    uint64_t input_refused;
    VkExecBufferScratchReceipt *buffer_scratch;
} EffectInputCapture;

typedef struct {
    const GfxShaderRes *resource;
    uint64_t handle,size;
    int stage,slot,written,has_view,owns_write,sampled,phase_seen;
    VkTextureWriteTarget *write_target;
    VkTexturePresentSource *read_hold;
    view_t view;
    VkTexImage image;
    VkDescriptorImageInfo descriptor;
    VkPinnedTextureWrite pinned;
} EffectImageCapture;
struct VkExecDispatchImages {
    EffectImageCapture *images;
    uint32_t count;
    VkTextureWritePlan write_plan;
    DeviceStoragePointer *pointer_sources;
    uint32_t pointer_count;
};

typedef struct {
    VkExecStoragePhaseInput input;
    uint32_t first, end;
    int entered, begun, recorded;
} StoragePhaseUse;

struct VkExecStoragePhase {
    VkExecDispatchImages bindings;
    const prog_t *program;
    uint64_t program_serial, registration, texture_pool;
    RcRegistryPosition read;
    uint32_t tex_serial, opcode, count;
    StoragePhaseUse phases[3];
};

static _Thread_local VkExecStoragePhase *storage_phase_current;
static _Thread_local uint32_t storage_phase_index;

static const void *storage_probe_cancel_payload;
static uint32_t storage_probe_canceled;

void vk_exec_probe_mfb_storage_cancel_final(const void *payload) {
    __atomic_store_n(&storage_probe_cancel_payload, payload, __ATOMIC_RELEASE);
}

uint32_t vk_exec_probe_mfb_storage_canceled(void) {
    return __atomic_load_n(&storage_probe_canceled, __ATOMIC_ACQUIRE);
}

static int storage_probe_cancel_mfb_final(const void *payload, const VkExecStoragePhase *storage) {
    if (__atomic_load_n(&storage_probe_cancel_payload, __ATOMIC_ACQUIRE) != payload) return 0;
    if (!storage || storage->count != 3 || !storage->phases[0].recorded || !storage->phases[1].recorded ||
        !storage->phases[2].input.info || storage->phases[2].begun)
        rt_fatal("probe-meshfb: final cancellation did not follow two exact issued storage phases");
    const StoragePhaseUse *final = &storage->phases[2];
    int pending = 0;
    for (uint32_t i = final->first; i < final->end; ++i) {
        VkTextureWriteTarget *target = storage->bindings.images[i].write_target;
        pending |= target && vk_texture_write_target_needs_allocation(target);
    }
    if (!pending) rt_fatal("probe-meshfb: final phase has no independent unissued storage placement");
    __atomic_store_n(&storage_probe_cancel_payload, NULL, __ATOMIC_RELEASE);
    __atomic_fetch_add(&storage_probe_canceled, 1, __ATOMIC_ACQ_REL);
    return 1;
}
typedef struct {
    VkTexImage output;
    uint64_t size;
    VkDlaaSceneEffects scene;
} EffectFallbackCapture;
struct EffectDeclaration {
    ResourceCommandEffects *commands;
    VkExecStoragePhase *storage_phase;
    VkExecBufferTransfer *buffer_transfer;
    const void *buffer_payload;
    VkExecBufferScratchReceipt *buffer_scratch;
    RcRegistryPosition position;
    const prog_t *program;
    uint64_t program_serial;
    VkDescriptorBufferInfo indices;
    uint32_t vertex_lo,vertex_hi;
    int index_captured;
    uint64_t index_addr;
    RcInterval *index_mapping;
    uint32_t index_extents;
    const GfxShader *shader[8];
    EffectInputCapture *capture[8];
    EffectImageCapture *images;
    EffectFallbackCapture *fallback;
    VkTextureWritePlan write_plan;
    DeviceStoragePointer *pointer_sources;
    uint32_t pointer_count;
    int pointer_sources_borrowed;
    uint32_t image_count;
    VkGpaWriteScope *gpa;
    VkGpaEffectRange *gpa_effects;
    const GfxShaderRes *gpa_binding;
    uint32_t gpa_count;
    uint32_t opcode, gpa_stage;
    int gpa_unknown,gpa_declared,gpa_prepared,gpa_recorded,native_bindings;
};
static VkExecBufferScratchReceipt *buffer_scratch_recording(const VkExec *ex) {
    VkExecBufferScratchReceipt *receipt = effect_current ? effect_current->buffer_scratch : NULL;
    if (!receipt) return NULL;
    const VkExecDispatch *dispatch = dispatch_current;
    if (!dispatch || receipt->info != dispatch->info || receipt->shader != dispatch->shader ||
        receipt->opcode != dispatch->opcode || receipt->payload != dispatch->payload ||
        receipt->read.scene != ex->fence || receipt->read.ordinal != ex->resource_op * 2 ||
        rc_registry_position_compare(receipt->read, dispatch->read_position) ||
        receipt->program != ex->prog || !ex->prog || receipt->program_serial != ex->prog->serial)
        rt_fatal("vk: recording no longer matches its compute scratch receipt");
    return receipt;
}

static int effect_storage_input_read(EffectInputCapture *,uint32_t,uint32_t,uint64_t,size_t,void *);
static int effect_input_builtin(void *,uint32_t,uint32_t,uint64_t *,uint64_t *);
static int effect_capture_uniform(EffectInputCapture *capture,int slot) {
    if (slot<0 || slot>=32) return 0;
    if(capture->uniforms & (1u<<slot)) return 1;
    VkExec *ex=capture->ex;
    if(slot==0 && c0_on()) {
        if (capture->stage == NVN_STAGE_CS && capture->buffer_scratch) {
            if (!capture->direct_dispatch) return 0;
            capture->uniform_bytes[0] = buffer_scratch_view(capture->buffer_scratch, NVN_STAGE_CS,
                                                           &capture->uniform[0]);
            if (!capture->uniform_bytes[0]) return 0;
            capture->uniforms |= 1u;
            capture->c0_ready = 1;
            return 1;
        }
        VkExecGraphicsScratch *grant = graphics_payload_current;
        if (grant && grant->owner->fence == capture->read_position.scene &&
            grant->ordinal * 2 == capture->read_position.ordinal && capture->stage != NVN_STAGE_CS) {
            if ((unsigned)capture->stage >= GRAPHICS_PAYLOAD_SUPPORT ||
                grant->shader[capture->stage] != capture->shader) return 0;
            const uint8_t *bytes = graphics_payload_view(grant, (unsigned)capture->stage, &capture->uniform[0]);
            if (!bytes) return 0;
            capture->uniform_bytes[0] = bytes;
            capture->c0_ready = 1;
        } else {
            if(capture->stage==NVN_STAGE_CS && !capture->direct_dispatch)return 0;
            const uint8_t *ctl=NULL,*code;uint32_t len;
            int nvn2=capture->stage==NVN_STAGE_CS && ex->prog &&
                find_stage(ex->dc,ex->prog,capture->stage,&ctl,&code,&len) && ctl_nvn2(ctl);
            c0_capture_bytes(capture->c0,ex,capture->stage,capture->groups,capture->base_instance,nvn2,ctl);
            capture->uniform_bytes[0]=capture->c0;capture->c0_ready=1;
            capture->uniform[0].range=VK_C0_BYTES;
        }
    } else {
        if(slot<3 || slot-3>=18) return 0;
        if(!__atomic_load_n(&LIM.ubo_max,__ATOMIC_ACQUIRE)) limits_init();
        const p_bind_buf *b=&ex->ubo[capture->stage][slot-3];
        uint64_t n=b->size<LIM.ubo_max?b->size:LIM.ubo_max;
        if(!b->addr || !n) return 0;
        VkUsnapLease lease;VkDescriptorBufferInfo descriptor;
        if (vk_usnap_resolve_at(b->addr, n, LIM.ubo_align, capture->read_position, &descriptor, &lease) !=
            VK_USNAP_RESOLVE_READY) return 0;
        const uint8_t *bytes=vk_usnap_map();
        if(!bytes || !vk_usnap_lease_valid_at(&lease,capture->read_position)) return 0;
        capture->lease[slot]=lease;capture->leased|=1u<<slot;
        capture->uniform[slot]=descriptor;capture->uniform_bytes[slot]=bytes+descriptor.offset;
    }
    capture->uniforms|=1u<<slot;return 1;
}

static int effect_input_current(const EffectInputCapture *capture) {
    for (uint32_t bits = capture->leased; bits; bits &= bits - 1)
        if (!vk_usnap_lease_valid_at(&capture->lease[(unsigned)__builtin_ctz(bits)],capture->read_position)) return 0;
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
        if(!effect_capture_uniform(capture,slot)) return 0;
        uint64_t length=capture->uniform[slot].range;
        if(offset>length || size>length-offset) return 0;
        memcpy(destination,capture->uniform_bytes[slot]+offset,size);return 1;
    }
    return effect_storage_input_read(capture,set,binding,offset,size,destination);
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

// Each pointer-read payload names a native inline producer already recorded by this scene. Store the
// selected backing-relative writes and actual buffer offset until the last CPU consumer finishes recording.
#define UPD_N 4096
typedef struct {
    const void *commands;
    uint64_t bytes;
    uint32_t refs;
    int active;
} UpdateCommandOwner;
typedef struct {
    uint64_t lo, hi;
    const uint8_t *data; // borrowed from the active recording, independent of mapped scratch retirement
    VkMemSpan span;
    RcInterval *writes;
    uint32_t count;
    RcRegistryPosition written;
    UpdateCommandOwner *command_owner;
} InlineUpdate;
static struct {
    uint64_t fence;
    uint32_t n;
    int watched;
    UpdateCommandOwner command_owners[UPD_N];
    InlineUpdate u[UPD_N];
} UPD;

static void upd_begin(const VkExec *ex) {
    if (!UPD.fence) UPD.fence = ex->fence;
    if (UPD.fence != ex->fence) rt_fatal("vk: inline uniform history still names an earlier recorder");
}

void vk_exec_draw_update_history_end(uint64_t scene) {
    if (!UPD.fence) return;
    if (UPD.fence != scene) rt_fatal("vk: closing a different inline uniform recorder");
    if (UPD.watched && rc_registry_produced_scene_end(rc_registry_runtime(), scene) != RC_REGISTRY_OK)
        rt_fatal("vk: inline uniform producer history lost its recorder");
    uint32_t count = UPD.n < UPD_N ? UPD.n : UPD_N;
    for (uint32_t i = 0; i < count; i++) {
        free(UPD.u[i].writes);
        if (UPD.u[i].command_owner) {
            UpdateCommandOwner *owner = UPD.u[i].command_owner;
            if (!owner->active || !owner->refs) rt_fatal("vk: inline uniform command owner underflow");
            if (!--owner->refs) {
                free((void *)owner->commands);
                *owner = (UpdateCommandOwner){0};
            }
        }
        UPD.u[i] = (InlineUpdate){0};
    }
    for (uint32_t i = 0; i < UPD_N; i++)
        if (UPD.command_owners[i].active) rt_fatal("vk: inline uniform command owner survived its journal");
    UPD.fence = 0;
    UPD.n = 0;
    UPD.watched = 0;
}

int vk_exec_draw_update_history_defer(const void *commands, uint64_t bytes) {
    if (!commands || !bytes || bytes > UINTPTR_MAX - (uintptr_t)commands || !UPD.fence || !UPD.n) return 0;
    uintptr_t lo = (uintptr_t)commands, hi = lo + (uintptr_t)bytes;
    uint32_t top = vk_exec_upd_top(UPD.n), first = top > UPD_N ? top - UPD_N : 0;
    uint32_t refs = 0;
    for (uint32_t i = first; i < top; i++) {
        const InlineUpdate *entry = &UPD.u[i % UPD_N];
        uintptr_t data = (uintptr_t)entry->data;
        if (entry->data && data >= lo && data < hi && entry->hi - entry->lo <= hi - data) refs++;
    }
    if (!refs) return 0;
    for (uint32_t i = 0; i < UPD_N; i++)
        if (UPD.command_owners[i].active && UPD.command_owners[i].commands == commands) return 1;
    for (uint32_t i = 0; i < UPD_N; i++) {
        UpdateCommandOwner *owner = &UPD.command_owners[i];
        if (!owner->active) {
            *owner = (UpdateCommandOwner){commands, bytes, refs, 1};
            for (uint32_t j = first; j < top; j++) {
                InlineUpdate *entry = &UPD.u[j % UPD_N];
                uintptr_t data = (uintptr_t)entry->data;
                if (entry->data && data >= lo && data < hi && entry->hi - entry->lo <= hi - data)
                    entry->command_owner = owner;
            }
            return 1;
        }
    }
    rt_fatal("vk: inline uniform command owner table exhausted");
}

static void upd_entry_release(InlineUpdate *entry) {
    free(entry->writes);
    if (entry->command_owner) {
        UpdateCommandOwner *owner = entry->command_owner;
        if (!owner->active || !owner->refs) rt_fatal("vk: inline uniform command owner underflow");
        if (!--owner->refs) {
            free((void *)owner->commands);
            *owner = (UpdateCommandOwner){0};
        }
    }
    *entry = (InlineUpdate){0};
}

static void upd_note(const VkExec *ex, const p_update_ub *op, VkMemSpan span,
                     VkExecUpdateDestination *destination) {
    if (UPD.n == UINT32_MAX) rt_fatal("vk: inline uniform order exhausted");
    InlineUpdate *entry = &UPD.u[UPD.n++ % UPD_N];
    upd_entry_release(entry);
    *entry = (InlineUpdate){.lo = op->dst, .hi = op->dst + op->size, .data = op->data,
        .span = span, .writes = destination->writes, .count = destination->count,
        .written = {ex->fence, ex->resource_op * 2 + 1}};
    destination->writes = NULL;
}

// The native buffer must have consumed these exact backing bytes. Aliases through another guest VA can match;
// a different native mirror of the same host memory requires its own ordered visibility proof.
static VkExecUniformUpdateRead upd_match(const InlineUpdate *entry, const VkMemSpan *selected, const RcInterval *ranges,
                     uint32_t count, uint64_t address, uint64_t size, uint64_t *base) {
    int intersects = 0, complete = count != 0;
    uint64_t offset = selected->offset >= entry->span.offset ? selected->offset - entry->span.offset : UINT64_MAX;
    uint64_t length = entry->hi - entry->lo;
    for (uint32_t i = 0; i < count; i++) {
        const RcInterval *read = &ranges[i];
        uint64_t consumed = 0;
        for (uint32_t j = 0; j < entry->count; j++) {
            const RcInterval *write = &entry->writes[j];
            if (!rc_range_overlap(write->range, read->range)) continue;
            intersects = 1;
            uint64_t start = read->range.offset + consumed;
            if (offset >= length || write->range.offset > start ||
                write->range.offset + write->range.size <= start) continue;
            uint64_t from = write->address - entry->lo + start - write->range.offset;
            if (from < offset || from - offset != read->address - address + consumed) continue;
            uint64_t bytes = write->range.offset + write->range.size - start;
            if (bytes > read->range.size - consumed) bytes = read->range.size - consumed;
            consumed += bytes;
        }
        complete &= consumed == read->range.size;
    }
    if (!intersects) return VK_EXEC_UNIFORM_UPDATE_NONE;
    if (!complete || entry->span.buffer != selected->buffer || offset >= length || size > length - offset)
        return VK_EXEC_UNIFORM_UPDATE_STALE;
    *base = offset;
    return VK_EXEC_UNIFORM_UPDATE_READY;
}

static VkExecUniformUpdateRead upd_resolve(const VkExec *ex, uint64_t address, uint64_t bytes,
                                         const VkMemSpan *span, const VkMemSpanCapture *hold, void *out) {
    if (UPD.fence != ex->fence || !UPD.n || !bytes || bytes > UINT64_MAX - address) return VK_EXEC_UNIFORM_UPDATE_NONE;
    uint32_t top = vk_exec_upd_top(UPD.n);
    RcInterval *ranges = NULL;
    uint32_t count = span && hold ? vk_mem_span_input_intervals(hold, address, bytes, &ranges) : 0;
    VkExecUniformUpdateRead result = VK_EXEC_UNIFORM_UPDATE_NONE;
    for (uint32_t i = top, end = top > UPD_N ? top - UPD_N : 0; i-- > end;) {
        const InlineUpdate *entry = &UPD.u[i % UPD_N];
        uint64_t offset = 0;
        if (!entry->count || !count) {
            if (address >= entry->hi || address + bytes <= entry->lo) continue;
            result = VK_EXEC_UNIFORM_UPDATE_STALE;
            break;
        }
        result = upd_match(entry, span, ranges, count, address, bytes, &offset);
        if (result == VK_EXEC_UNIFORM_UPDATE_NONE) continue;
        if (result == VK_EXEC_UNIFORM_UPDATE_READY) {
            RcRegistryPosition read = vk_exec_resource_position();
            if (!UPD.watched || !vk_mem_span_capture_current(hold, span) ||
                rc_registry_read_produced_at(rc_registry_runtime(), ranges, count, entry->written, read) != RC_REGISTRY_OK ||
                !vk_mem_span_capture_current(hold, span)) result = VK_EXEC_UNIFORM_UPDATE_STALE;
            else if (out) memcpy(out, entry->data + offset, (size_t)bytes);
        }
        break;
    }
    free(ranges);
    return result;
}

VkExecUniformUpdateRead upd_read_uniform(const VkExec *ex, uint64_t address, uint64_t bytes, void *out) {
    if (UPD.fence != ex->fence || !UPD.n || !bytes || bytes > UINT64_MAX - address) return VK_EXEC_UNIFORM_UPDATE_NONE;
    VkMemSpan span = {0};
    VkMemSpanCapture *hold = NULL;
    vk_mem_span_native_input(address, bytes, 0, &span, &hold);
    VkExecUniformUpdateRead result = upd_resolve(ex, address, bytes, &span, hold, out);
    vk_mem_span_capture_release(&hold);
    return result;
}

VkExecUniformUpdateRead vk_exec_uniform_update_native(const VkExec *ex, uint64_t address, uint64_t bytes,
                                                      const VkMemSpan *span, const VkMemSpanCapture *hold) {
    return upd_resolve(ex, address, bytes, span, hold, NULL);
}

static int uniform_pointer_value(const VkExec *ex, const p_bind_buf *binding, uint64_t offset, uint64_t *out) {
    *out = 0;
    if (!binding->addr) return 1;
    uint64_t size = binding->size;
    if (size > UINT64_MAX - binding->addr || offset > size || sizeof *out > size - offset) return 0;
    RcRegistryPosition read = vk_exec_resource_position();
    VkUsnapLease lease;
    VkDescriptorBufferInfo descriptor;
    VkUsnapResolveResult status = vk_usnap_resolve_at(binding->addr, size, 1, read, &descriptor, &lease);
    if (status == VK_USNAP_RESOLVE_READY) {
        const uint8_t *map = vk_usnap_map();
        if (!map) return 0;
        uint64_t value;
        memcpy(&value, map + descriptor.offset + offset, sizeof value);
        if (!vk_usnap_lease_valid_at(&lease, read)) return 0;
        *out = value;
        return 1;
    }
    if (status != VK_USNAP_RESOLVE_NATIVE_ONLY || read.scene != ex->fence) return 0;

    VkMemSpan span;
    VkMemSpanCapture *capture = NULL;
    if (vk_mem_span_native_input(binding->addr, size, 0, &span, &capture) != RC_REGISTRY_OK) return 0;
    if (vk_usnap_resolve_at(binding->addr, size, 1, read, &descriptor, NULL) != VK_USNAP_RESOLVE_NATIVE_ONLY) {
        vk_mem_span_capture_release(&capture);
        return 0;
    }
    VkExecHostInputRead owned = {0};
    VkExecHostInputResult proof = vk_exec_host_input_begin(capture, &span, binding->addr, size, read, &owned);
    uint64_t value = 0;
    if (proof == VK_EXEC_HOST_INPUT_READY) {
        if (owned.bytes) {
            memcpy(&value, owned.bytes + offset, sizeof value);
            proof = vk_exec_host_input_finish(&owned);
        } else {
            vk_exec_host_input_cancel(&owned);
            proof = VK_EXEC_HOST_INPUT_UNSUPPORTED;
        }
    }
    vk_mem_span_capture_release(&capture);
    if (proof != VK_EXEC_HOST_INPUT_READY) return 0;
    *out = value;
    return 1;
}

static int ubo_ptr(const VkExec *ex, int st, const GfxShaderRes *r, uint64_t *out) {
    const p_bind_buf *binding = &ex->ubo[st][r->cbuf_slot - 3];
    uint64_t offset = (uint64_t)r->handle * 4;
    *out = 0;
    if (!binding->addr) return 1;
    if (binding->size > UINT64_MAX - binding->addr || offset > binding->size ||
        sizeof *out > binding->size - offset) return 0;
    uint64_t value;
    VkExecUniformUpdateRead update = upd_read_uniform(ex, binding->addr + offset, sizeof value, &value);
    if (update == VK_EXEC_UNIFORM_UPDATE_READY) {
        *out = value;
        return 1;
    }
    return update == VK_EXEC_UNIFORM_UPDATE_NONE && uniform_pointer_value(ex, binding, offset, out);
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
static int push_ptr(const VkExec *ex, int st, const GfxShaderRes *r, p_bind_buf *out, int *ubo) {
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
        *ubo = t < nu;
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
static const p_bind_buf *ssbo_direct_checked(const VkExec *ex, int st, const GfxShaderRes *r, int *ubo,
                                          p_bind_buf *tmp, int *uniform_refused) {
    int slot = ssbo_slot(r, st, ubo);
    *tmp = (p_bind_buf){0};
    if (slot >= 0 && slot < 16) return *ubo ? &ex->ubo[st][slot] : &ex->ssbo[st][slot];
    if (ubo_ptr_res(r)) {
        *uniform_refused = !ubo_ptr(ex, st, r, &tmp->addr);
        return *uniform_refused ? NULL : tmp;
    }
    return push_ptr(ex, st, r, tmp, ubo) ? tmp : NULL;
}

static const p_bind_buf *ssbo_direct(const VkExec *ex, int st, const GfxShaderRes *r, int *ubo, p_bind_buf *tmp) {
    int uniform_refused = 0;
    return ssbo_direct_checked(ex, st, r, ubo, tmp, &uniform_refused);
}

static const DeviceStoragePointer *device_storage_pointer(const DeviceStoragePointer *sources, uint32_t count,
                                                          int stage, const GfxShaderRes *resource) {
    for (uint32_t i = 0; i < count; i++)
        if (sources[i].stage == stage && sources[i].resource == resource) return &sources[i];
    return NULL;
}

static int device_storage_pointer_current(const DeviceStoragePointer *pointer) {
    return !rc_registry_position_compare(pointer->read, vk_exec_resource_position()) &&
        vk_mem_span_capture_current(pointer->capture, &pointer->span) &&
        rc_registry_read_device_buffer_at(rc_registry_runtime(), pointer->ranges, pointer->count, pointer->read) == RC_REGISTRY_OK;
}

static int device_shader_pointers_current(const DeviceStoragePointer *sources, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        const DeviceStoragePointer *pointer = &sources[i];
        if (!device_storage_pointer_current(pointer) ||
            (pointer->output.native && !vk_mem_span_capture_current(pointer->output.native, &pointer->output.span)))
            return 0;
    }
    return 1;
}

static void device_storage_pointers_free(DeviceStoragePointer *sources, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        vk_mem_span_capture_release(&sources[i].capture);
        free(sources[i].ranges);
        vk_mem_span_capture_release(&sources[i].output.native);
        free(sources[i].output.mapped);
    }
    free(sources);
}

// The address of a storage resource read through a pointer table (GfxShaderRes.ptr): the u64 at offset ptr - 1 of the
// buffer it names, as that buffer holds it at this point of the replay (like ubo_ptr); 0 when the buffer is unbound,
// too short or not backed. Ocarina binds such a table as NVN storage slot 1 of most stages (five pointers at 0-0x20)
// and its vertex, pixel and mesh shaders read their instance and light data through them (PORT-HANDOFF.md 7.17).
static int ptr_addr_checked(const VkExec *ex, int st, const GfxShaderRes *r, uint64_t *out) {
    const EffectDeclaration *effect = effect_current;
    const DeviceStoragePointer *pointer = effect ?
        device_storage_pointer(effect->pointer_sources, effect->pointer_count, st, r) : NULL;
    if (pointer) {
        if (!device_storage_pointer_current(pointer)) return 0;
        *out = pointer->value;
        return 1;
    }
    p_bind_buf tmp;
    int ubo, refused = 0;
    *out = 0;
    const p_bind_buf *b = ssbo_direct_checked(ex, st, r, &ubo, &tmp, &refused);
    if (refused) return 0;
    uint64_t offset = r->ptr - 1u;
    if (!b || !b->addr || (b->size && b->size < offset + sizeof *out)) return 1;
    if (offset + sizeof *out > UINT64_MAX - b->addr) return 0;
    uint64_t address = b->addr + offset;
    VkExecUniformUpdateRead update = upd_read_uniform(ex, address, sizeof *out, out);
    if (update == VK_EXEC_UNIFORM_UPDATE_STALE) return 0;
    if (update == VK_EXEC_UNIFORM_UPDATE_READY) return 1;
    if (ubo) return uniform_pointer_value(ex, b, offset, out);
    VkExecHostInputResult proof = vk_exec_host_pointer_read(address, vk_exec_resource_position(), out);
    return proof == VK_EXEC_HOST_INPUT_READY || proof == VK_EXEC_HOST_INPUT_ABSENT;
}

static uint64_t ptr_addr(const VkExec *ex, int st, const GfxShaderRes *r) {
    uint64_t address;
    ptr_addr_checked(ex, st, r, &address);
    return address;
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
static int effect_binding_address(EffectInputCapture *c,const GfxShaderRes *r,p_bind_buf *out,int *uniform_source) {
    const DeviceStoragePointer *pointer = device_storage_pointer(c->pointer_sources, c->pointer_count, c->stage, r);
    if (pointer) {
        *out = (p_bind_buf){.addr = pointer->value};
        *uniform_source = 0;
        return out->addr && device_storage_pointer_current(pointer);
    }
    int ubo=0,slot=ssbo_slot(r,c->stage,&ubo);
    if(slot>=0 && slot<16) *out=ubo?c->ex->ubo[c->stage][slot]:c->ex->ssbo[c->stage][slot];
    else if(ubo_ptr_res(r)) {
        int cs=r->cbuf_slot;uint64_t off=(uint64_t)r->handle*4;
        if(!effect_capture_uniform(c,cs) || off>c->uniform[cs].range || 8>c->uniform[cs].range-off) return 0;
        *out=(p_bind_buf){0};memcpy(&out->addr,c->uniform_bytes[cs]+off,8);
    } else if (!push_ptr(c->ex, c->stage, r, out, &ubo)) return 0;
    if(r->ptr) {
        // A pointer table must itself be captured, not dereferenced from live guest memory.
        uint64_t off=r->ptr-1,addr=0;VkDescriptorBufferInfo bi;VkUsnapLease lease;
        if(!out->size || off>out->size || 8>out->size-off ||
           !vk_usnap_find_lease_at(out->addr,out->size,1,c->read_position,&bi,&lease) || !vk_usnap_map()) return 0;
        memcpy(&addr,vk_usnap_map()+bi.offset+off,8);
        if(!vk_usnap_lease_valid_at(&lease,c->read_position)) return 0;
        out->addr=addr;out->size=0;
    }
    *uniform_source = ubo && !r->ptr;
    return out->addr != 0;
}
static EffectStorageCapture *effect_storage_find(EffectInputCapture *c,uint32_t set,uint32_t binding) {
    for(uint32_t i=0;i<c->storage_count;i++)
        if(c->storage[i].set==set && c->storage[i].binding==binding) return &c->storage[i];
    return NULL;
}
static const p_bind_buf *effect_storage_fixed(const VkExec *ex, int stage, const GfxShaderRes *resource) {
    if (resource->ptr || resource->cbuf_slot != 0 || resource->count > 1) return NULL;
    int uniform;
    int slot = ssbo_slot(resource, stage, &uniform);
    if (slot < 0 || slot >= 16 || uniform) return NULL;
    const p_bind_buf *binding = &ex->ssbo[stage][slot];
    return binding->addr && binding->size ? binding : NULL;
}

static EffectStorageCapture *effect_storage_new(EffectInputCapture *capture) {
    if (capture->storage_count == capture->storage_capacity) {
        uint32_t capacity = capture->storage_capacity ? 2 * capture->storage_capacity : 8;
        void *next = realloc(capture->storage, (size_t)capacity * sizeof *capture->storage);
        if (!next) return NULL;
        capture->storage = next;
        capture->storage_capacity = capacity;
    }
    return &capture->storage[capture->storage_count++];
}

static int effect_storage_capture_span(const GfxShaderRes *resource, uint64_t start, uint64_t bytes,
                                       VkMemMirrorInputPolicy policy, EffectStorageCapture *out) {
    if (!__atomic_load_n(&LIM.ubo_max, __ATOMIC_ACQUIRE)) limits_init();
    uint64_t lead = vk_caps.sbuf_align ? start & (vk_caps.sbuf_align - 1) : 0;
    uint64_t address = start - lead;
    if (!address || bytes > UINT64_MAX - lead) return 0;
    uint64_t limit = bytes ? bytes + lead : LIM.sbo_max;
    if (limit > LIM.sbo_max) limit = LIM.sbo_max;
    if (!limit) return 0;
    int written = !!(resource->flags & 1);
    uint64_t alignment = written ? vk_caps.storage_write_alignment : 1;
    if (!alignment || (alignment & (alignment - 1)) || limit > UINT64_MAX - (alignment - 1)) return 0;
    uint64_t aperture = (limit + alignment - 1) & ~(alignment - 1);
    VkMemSpan selected;
    VkMemSpanCapture *native = NULL;
    RcRegistryResult result = policy == VK_MEM_MIRROR_EXISTING ?
        vk_mem_span_native_input(address, aperture, 1, &selected, &native) :
        vk_mem_span_prepare_native_input(address, aperture, 1, policy, &selected, &native);
    if (result != RC_REGISTRY_OK) return 0;
    uint64_t size = limit < selected.avail ? limit : selected.avail;
    uint64_t authority = (size + alignment - 1) & ~(alignment - 1);
    RcInterval *mapped = NULL;
    uint32_t count = size && selected.offset % LIM.sbo_align == 0 && selected.offset % alignment == 0 &&
        authority <= selected.avail ? vk_mem_span_input_intervals(native, address, authority, &mapped) : 0;
    if (!count) {
        free(mapped);
        vk_mem_span_capture_release(&native);
        return 0;
    }
    *out = (EffectStorageCapture){.set = resource->set, .binding = resource->binding, .addr = address, .size = size,
        .authority_size = authority, .descriptor = {selected.buffer, selected.offset, size}, .span = selected,
        .resource = resource, .native = native, .mapped = mapped, .mapped_count = count, .written = written,
        .visible = vk_mem_span_input_cpu_visible(native)};
    return 1;
}

static EffectStorageCapture *effect_storage_move(EffectInputCapture *capture, EffectStorageCapture *storage) {
    EffectStorageCapture *out = effect_storage_new(capture);
    if (!out) return NULL;
    *out = *storage;
    *storage = (EffectStorageCapture){0};
    capture->native_storage++;
    return out;
}

static EffectStorageCapture *effect_storage_native(EffectInputCapture *capture, const GfxShaderRes *resource) {
    const p_bind_buf *binding = effect_storage_fixed(capture->ex, capture->stage, resource);
    EffectStorageCapture storage;
    if (!binding || !effect_storage_capture_span(resource, binding->addr, binding->size, VK_MEM_MIRROR_EXISTING, &storage))
        return NULL;
    EffectStorageCapture *out = effect_storage_move(capture, &storage);
    if (!out) {
        vk_mem_span_capture_release(&storage.native);
        free(storage.mapped);
    }
    return out;
}

static EffectStorageCapture *effect_storage_bind(EffectInputCapture *c,const GfxShaderRes *r) {
    EffectStorageCapture *old=effect_storage_find(c,r->set,r->binding);
    if(old) return old;
    if(r->cbuf_slot==VK_GPA_CB_SLOT || r->count>1 ||
       (r->cbuf_slot>=MESHFB_CB_TASK && r->cbuf_slot<=MESHFB_CB_LIST)) return NULL;
    if (c->native_bindings) {
        EffectStorageCapture *native = effect_storage_native(c, r);
        if (native) return native;
    }
    if(!__atomic_load_n(&LIM.ubo_max,__ATOMIC_ACQUIRE)) limits_init();
    p_bind_buf b={0};VkMemSpan sp;
    int uniform_source;
    if (!effect_binding_address(c, r, &b, &uniform_source) || (uniform_source && !(r->flags & 1))) return NULL;
    uint64_t lead=vk_caps.sbuf_align?b.addr&(vk_caps.sbuf_align-1):0;
    uint64_t addr=b.addr-lead;
    if(!vk_mem_resolve(addr,1,&sp) || sp.offset%LIM.sbo_align) return NULL;
    uint64_t n=b.size && b.size<=UINT64_MAX-lead && b.size+lead<sp.avail?b.size+lead:sp.avail;
    if(n>LIM.sbo_max)n=LIM.sbo_max;
    if(!n || n>UINT64_MAX-addr) return NULL;
    EffectStorageCapture *v = effect_storage_new(c);
    if (!v) return NULL;
    VK_MEM_USE(sp);
    *v=(EffectStorageCapture){.set=r->set,.binding=r->binding,.addr=addr,.size=n,.authority_size=n,
        .descriptor={sp.buffer,sp.offset,n},.span=sp,.written=!!(r->flags&1)};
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
        int snapped=vk_usnap_find_lease_at(v->addr,capture_size,1,c->read_position,&old,&lease);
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
        int valid=snapped?vk_usnap_lease_valid_at(&lease,c->read_position):
            mem_mapping_range_unchanged(v->addr,capture_size,mapping) &&
            mem_protection_range_unchanged(v->addr,capture_size,protection);
        if(held) mem_read_release();
        if(!valid || authority!=rc_registry_authority_epoch(rc_registry_runtime()) ||
           rc_registry_read_range_at(rc_registry_runtime(),range,c->read_position)!=RC_REGISTRY_OK) return 0;
        v->descriptor=(VkDescriptorBufferInfo){buffer,offset,capture_size};v->bytes=copy;v->immutable=1;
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
static EffectInputCapture *effect_scope_capture(VkExec *ex, int stage) {
    EffectDeclaration *d = effect_current;
    if (!d || stage < 0 || stage >= 8 || ex->prog != d->program || !ex->prog ||
        ex->prog->serial != d->program_serial || ex->dc->mo_ovr_on || ex->dc->sf_mvprev) return NULL;
    return d->capture[stage];
}

static EffectInputCapture *effect_active_capture(VkExec *ex,int st) {
    EffectInputCapture *capture = effect_scope_capture(ex, st);
    return capture && capture->narrowed ? capture : NULL;
}
static const GfxShader *effect_selected_shader(VkExec *ex,int st) {
    EffectDeclaration *d=effect_current;
    if(!d || st<0 || st>=8 || ex->prog!=d->program || !ex->prog ||
       ex->prog->serial!=d->program_serial || ex->dc->mo_ovr_on || ex->dc->sf_mvprev) return NULL;
    return d->shader[st];
}
static int effect_uniform_descriptor(VkExec *ex,int st,int slot,VkDescriptorBufferInfo *out) {
    EffectInputCapture *c=effect_active_capture(ex,st);
    if(!c || slot<0 || slot>=32 || !(c->uniforms&(1u<<slot))) return 0;
    if ((c->leased & (1u << slot)) && !vk_usnap_lease_valid_at(&c->lease[slot], vk_exec_resource_position())) {
        uniform_input_refused(ex, 1, VK_USNAP_RESOLVE_MAPPING_STALE);
        *out = (VkDescriptorBufferInfo){0};
        return 1;
    }
    *out = c->uniform[slot];
    return out->buffer != VK_NULL_HANDLE;
}
static int effect_storage_descriptor(VkExec *ex,int st,const GfxShaderRes *r,int written,VkDescriptorBufferInfo *out) {
    EffectInputCapture *c = effect_scope_capture(ex, st);
    EffectStorageCapture *v = c ? effect_storage_find(c, r->set, r->binding) : NULL;
    if (!v) return 0;
    int exact = v->mapped_count && c->native_bindings;
    if (!exact && !c->narrowed) return 0;
    const DeviceStoragePointer *pointer = device_storage_pointer(c->pointer_sources, c->pointer_count, st, r);
    if (pointer && !device_storage_pointer_current(pointer)) {
        vk_exec_required_graphics_unavailable(ex, effect_current->opcode, "retained device pointer table changed");
        *out = (VkDescriptorBufferInfo){0};
        return 1;
    }
    if (exact) {
        if (v->resource != r || v->written != !!written ||
            rc_registry_position_compare(c->read_position, vk_exec_resource_position()) ||
            (!v->recorded && !vk_mem_span_record_input(v->native, &v->span))) {
            vk_exec_required_graphics_unavailable(ex, effect_current->opcode, "retained storage buffer input changed");
            *out = (VkDescriptorBufferInfo){0};
            return 1;
        }
        if (!v->recorded) {
            vk_exec_record_native_input_provider(ex, &v->native);
            v->recorded = 1;
        }
        *out = c->narrowed ? v->descriptor : (VkDescriptorBufferInfo){v->span.buffer, v->span.offset, v->size};
    } else *out = v->descriptor;
    if (written) {
        if (exact) note_buffer_written(ex, v->addr, v->authority_size, &v->span, v->visible, v->mapped, v->mapped_count);
        else note_written(ex, v->addr, v->authority_size, &v->span);
        vk_mem_gpu_wrote_shader(&v->span, v->authority_size);
        vk_usnap_drop(v->addr, v->authority_size);
    }
    return 1;
}
static int effect_gpa_prepare(VkExec *ex, int stage, const GfxShaderRes *binding) {
    EffectDeclaration *d=effect_current;
    if(!d || !d->gpa || d->position.scene!=ex->fence) return 0;
    if (!d->gpa_prepared) d->gpa_binding = binding, d->gpa_stage = (uint32_t)stage;
    d->gpa_prepared=1;return 1;
}
static void effect_gpa_commit(void) {
    EffectDeclaration *d = effect_current;
    if (!d || !d->gpa_prepared || d->gpa_recorded) return;
    d->gpa_recorded = 1;
    const GfxShaderRes *binding = d->gpa_binding;
    VkGpaWriteOrigin origin = {.program = d->program_serial, .opcode = d->opcode, .stage = d->gpa_stage,
                               .set = binding->set, .binding = binding->binding};
    const GfxShader *shader = d->gpa_stage < 8 ? d->shader[d->gpa_stage] : NULL;
    if (shader) {
        const GfxShaderRes *resources;
        int count = gfx_shader_resources(shader, GFX_RES_SSBO, &resources);
        for (int i = 0; i < count; ++i) if (&resources[i] == binding) {
            const uint8_t *key = gfx_shader_key(shader);
            if (key) memcpy(origin.shader_key, key, sizeof origin.shader_key);
            break;
        }
    }
    vk_gpa_write_note_recorded(d->gpa, &origin);
}

static int mfb_device_pointer_descriptor(VkExec *ex, int stage, const GfxShaderRes *resource,
                                         VkDescriptorBufferInfo *out) {
    const EffectDeclaration *effect = effect_current;
    if (!effect || effect->native_bindings || !effect->pointer_sources_borrowed) return 0;
    const DeviceStoragePointer *pointer = device_storage_pointer(effect->pointer_sources, effect->pointer_count, stage, resource);
    if (!pointer || !pointer->output.native) return 0;
    const EffectStorageCapture *output = &pointer->output;
    VkMemSpanCapture *hold = NULL;
    if (device_storage_pointer_current(pointer)) hold = vk_mem_span_capture_retain(output->native);
    if (!hold || !vk_mem_span_record_input(hold, &output->span)) {
        vk_mem_span_capture_release(&hold);
        vk_exec_required_graphics_unavailable(ex, effect->opcode, "transformed pointer input changed");
        *out = (VkDescriptorBufferInfo){0};
        return 1;
    }
    vk_exec_record_native_input_provider(ex, &hold);
    *out = output->descriptor;
    return 1;
}

static VkDescriptorBufferInfo ssbo_info(VkExec *ex, int st, const GfxShaderRes *r, int written) {
    VkDescriptorBufferInfo captured;
    if (!written && mfb_device_pointer_descriptor(ex, st, r, &captured)) return captured;
    if (!written && pool_index_bind_input(ex, st, -1, r, &captured)) return captured;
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
        if (written && t.buffer && !effect_gpa_prepare(ex, st, r)) {
            CbRes *resources = cb_res(ex);
            if (!resources->gpa_writes) resources->gpa_writes = vk_gpa_write_begin();
        }
        return t.buffer ? t : (VkDescriptorBufferInfo){Z.zbuf, 0, VK_WHOLE_SIZE};
    }
    // The mesh fallback's own buffers (mesh_fb.c): no guest memory behind them
    if (r->cbuf_slot >= MESHFB_CB_TASK && r->cbuf_slot <= MESHFB_CB_LIST) return vk_meshfb_buffer(r->cbuf_slot);
    if (!__atomic_load_n(&LIM.ubo_max, __ATOMIC_ACQUIRE)) limits_init();
    uint64_t max = LIM.sbo_max, align = LIM.sbo_align;
    VkDescriptorBufferInfo bi;
    int ubo = 0, uniform_refused = 0;
    p_bind_buf up = {0};
    const p_bind_buf *b;
    if (r->ptr) {
        uniform_refused = !ptr_addr_checked(ex, st, r, &up.addr);
        b = &up; // size zero covers the remaining storage backing
    } else b = ssbo_direct_checked(ex, st, r, &ubo, &up, &uniform_refused);
    if (uniform_refused) {
        uniform_input_refused(ex, !ex->dc->mo_ovr_on, VK_USNAP_RESOLVE_UNAVAILABLE);
        return (VkDescriptorBufferInfo){0};
    }
    if (b) {
        // vk_caps.c: shaders translated for sbuf_align address the buffer from its address rounded down to it.
        uint64_t lead = vk_caps.sbuf_align ? b->addr & (vk_caps.sbuf_align - 1) : 0;
        if (ubo && b->addr && !written) {
            uint64_t size = b->size && b->size <= UINT64_MAX - lead ? b->size + lead : 0;
            if (size > max) size = max;
            if (!uniform_buffer_descriptor(ex, b->addr - lead, size, align, !ex->dc->mo_ovr_on,
                                           VK_MUSE_SSBO, &bi, NULL))
                return (VkDescriptorBufferInfo){0};
            // The UBO-backed readonly SSBO path uses the same immutable bytes, but its descriptor has storage
            // alignment and range limits. Preserve the captured offset exactly; if it cannot satisfy the device's
            // storage contract, fail this required binding instead of publishing an invalid descriptor.
            if (!bi.buffer || !bi.range || bi.offset % align || bi.range > max) {
                uniform_input_refused(ex, !ex->dc->mo_ovr_on, VK_USNAP_RESOLVE_ALIGNMENT);
                return (VkDescriptorBufferInfo){0};
            }
            return bi;
        }
        if (bind_range(ex, b->addr - lead, b->size ? b->size + lead : 0, align, max, ubo ? VK_MUSE_UBO : VK_MUSE_SSBO,
                       written, &bi)) {
            return bi;
        }
        if (vk_exec_recording_failed()) return (VkDescriptorBufferInfo){0};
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
static uint32_t feedback_overlap(const VkExecTarget *color, const VkExecTarget *depth, uint32_t ncolor, const SubRange *r) {
    uint32_t m = 0;
    if (!r->image) return 0;
    for (uint32_t i = 0; i < 9; i++) {
        const VkExecTarget *t = i < 8 ? &color[i] : depth;
        if ((i < 8 && i >= ncolor) || t->image != r->image) continue;
        if (t->level < r->l0 || t->level >= r->l1) continue;
        if (!t->is3d && (t->base_layer + t->layers <= r->a0 || t->base_layer >= r->a1)) continue;
        m |= 1u << i;
    }
    return m;
}

static uint32_t attached_as(const VkExec *ex, const SubRange *r) {
    return feedback_overlap(ex->color, &ex->depth, ex->pass_ncolor, r);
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
typedef struct { uint64_t h, tok, authority; uint32_t gen; uint16_t type; SubRange r; } FmEnt;   // DrawCtx.fm: one table per recording thread
static int binding_image_current(uint64_t handle, VkImage image) {
    if (!handle) return !image;
    vk_texture_lock();
    int current = vk_texture_binding_current_locked(registered_slot_locked(NVN_HANDLE_TEX(handle)), image);
    vk_texture_unlock();
    return current;
}

static int feedback_bindings_current(const VkExec *ex, const GfxShader *fs) {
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
            if (entry->h != h || entry->type != r->type ||
                !vk_texture_binding_current_locked(registered_slot_locked(NVN_HANDLE_TEX(h)), entry->r.image)) {
                current = 0;
                break;
            }
        }
    }
    vk_texture_unlock();
    return current;
}

static SubRange sampled_sub(uint64_t h, uint16_t type) {   // texture lock held
    view_t v;
    int hv;
    int logical = NVN_HANDLE_TEX(h);
    const VkTexImage *img = NULL;
    int historical = vk_texture_registration_image_locked(logical, &img, &v, &hv, NULL);
    if (!historical) img = vk_texture_by_id_locked(registered_slot_locked(logical), &v, &hv);
    if (img && res_view_type(type) == VK_IMAGE_VIEW_TYPE_3D && img->type == VK_IMAGE_TYPE_2D) {
        // The descriptor can only name a distinct 3D copy or a dummy. Neither can alias this 2D attachment.
        return (SubRange){0};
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
    int memo = vk_texture_registration_scope_token() ? 0 : td_mode(), locked = 0;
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
            if (authority && f->authority == authority && memo && f->h == h && f->type == res[r].type && slot_still(&f->gen, f->tok, h, gen) &&
                binding_image_current(h, f->r.image)) {
                if (memo == 2) {
                    if (!locked) vk_texture_lock(), locked = 1;
                    SubRange c = sampled_sub(h, res[r].type);
                    if (memcmp(&c, &f->r, sizeof c))
                        rt_fatal("vk_exec: feedback memo of handle %#llx differs from a lookup", (unsigned long long)h);
                }
                m |= attached_as(ex, &f->r);
                continue;
            }
            uint64_t tok = token_of(h);   // before the lookup
            if (!locked) vk_texture_lock(), locked = 1;
            SubRange sr = sampled_sub(h, res[r].type);
            m |= attached_as(ex, &sr);
            if (tok) *f = (typeof(*f)){.h = h, .tok = tok, .authority = authority, .gen = gen, .type = res[r].type, .r = sr};
            else f->h = 0;
        }
    }
    if (locked) vk_texture_unlock();
    ex->fb_authority = authority, ex->fb_fs = fs, ex->fb_serial = ex->tex_serial, ex->fb_pass = ex->pass_serial, ex->fb_sampled = m;
    return m;
}

typedef struct {
    uint32_t sampled, dirty, learn, layouts;
    int restart;
} GraphicsFeedback;

static const VkExecTarget *feedback_target(const VkExecTarget *color, const VkExecTarget *depth, uint32_t ncolor, uint32_t i) {
    if (i == 8) return depth;
    return i < ncolor ? &color[i] : NULL;
}

// An opening or restarted pass matches the layouts chosen at its real attachment boundary. Learning belongs to
// the image provider, so another attachment backed by that same provider also changes layout on the restart.
static uint32_t feedback_open_layouts(const VkExecTarget *color, const VkExecTarget *depth, uint32_t ncolor,
                                      uint32_t learn, int tonemap) {
    uint32_t layouts = 0;
    for (uint32_t i = 0; !tonemap && i < 9; i++) {
        const VkExecTarget *t = feedback_target(color, depth, ncolor, i);
        if (!t || !t->image || !t->img) continue;
        int learned = t->img->fb_learned;
        for (uint32_t slots = learn; slots && !learned; slots &= slots - 1)
            learned = feedback_target(color, depth, ncolor, (uint32_t)__builtin_ctz(slots))->img == t->img;
        if (learned) layouts |= 1u << i;
    }
    return layouts;
}

static GraphicsFeedback feedback_plan_shape(const VkExecTarget *color, const VkExecTarget *depth, uint32_t ncolor,
                                             uint32_t sampled, uint32_t dirty, uint32_t layouts, int reopen,
                                             int tonemap, int mode) {
    GraphicsFeedback plan = {0};
    if (mode == VK_FEEDBACK_OFF) return plan;
    plan.sampled = sampled;
    if (!reopen) {
        plan.dirty = sampled & dirty;
        plan.restart = (plan.dirty & ~(mode == VK_FEEDBACK_LAYOUT ? layouts : 0)) != 0;
    }
    if (mode == VK_FEEDBACK_LAYOUT) {
        if (plan.restart) {
            for (uint32_t i = 0; i < 9; i++) {
                const VkExecTarget *t = feedback_target(color, depth, ncolor, i);
                if ((plan.dirty >> i & 1) && t && t->img && t->img->fb_usage) plan.learn |= 1u << i;
            }
        }
        plan.layouts = reopen || plan.restart ? feedback_open_layouts(color, depth, ncolor, plan.learn, tonemap) : layouts;
    }
    return plan;
}

static GraphicsFeedback feedback_plan(const VkExec *ex, uint32_t sampled, int reopen, int tonemap, int mode) {
    return feedback_plan_shape(ex->color, &ex->depth, ex->pass_ncolor, sampled, ex->fb_dirty, ex->fbl_mask,
                               reopen, tonemap, mode);
}

static void feedback_apply(VkExec *ex, const GraphicsFeedback *plan, int reopen) {
    if (plan->dirty) vk_exec_frame.fb_draws++;
    if (!plan->restart) return;
    for (uint32_t slots = plan->learn; slots; slots &= slots - 1) {
        const VkExecTarget *t = feedback_target(ex->color, &ex->depth, ex->pass_ncolor, (uint32_t)__builtin_ctz(slots));
        ((VkTexImage *)t->img)->fb_learned = 1;
    }
    vk_exec_pass_end(ex);
    if (reopen) vk_exec_pass_begin(ex);
    vk_exec_frame.fb_restarts++;
}

// Compatibility draw preparation retains its current late lookup. Ordered draws keep the selected plan with the key.
static uint32_t feedback_prepare(VkExec *ex, const GfxShader *fs) {
    int mode = vk_ctx()->feedback;
    if (mode == VK_FEEDBACK_OFF || !fs || !ex->in_pass) return 0;
    GraphicsFeedback plan = feedback_plan(ex, feedback_scan(ex, fs), 0, ex->tonemap_extent.width != 0, mode);
    feedback_apply(ex, &plan, 1);
    return mode == VK_FEEDBACK_LAYOUT ? plan.sampled & ex->fbl_mask : 0;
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

// Marks the attachments the draw with state s writes, after ordering them behind earlier draws' reads of them
// (vk_exec_feedback_war); sampled: what this draw itself samples in the feedback layout, which a later write must wait
// for in turn (a draw reading and writing one target is the game's own feedback loop, ordered by region as it is).
static void feedback_written(VkExec *ex, const VkPipeState *s, uint32_t sampled) {
    if (vk_ctx()->feedback == VK_FEEDBACK_OFF) return;
    uint32_t w = feedback_writes(ex, s);
    vk_exec_feedback_war(ex, w);
    ex->fb_dirty |= w;
    ex->fb_read |= sampled;
}

static _Thread_local int twin_dispatch;
static void twin_capture_view(const VkTexImage *, const view_t *, int, uint64_t, const GfxShaderRes *,
                              VkTextureReadKey, int, VkDescriptorImageInfo *);
static int twin_compare_resource(const GfxShaderRes *resource) {
    VkImageViewType type = res_view_type(resource->type);
    return (resource->type & 0x400) && !resource->separate &&
        (type == VK_IMAGE_VIEW_TYPE_2D || type == VK_IMAGE_VIEW_TYPE_2D_ARRAY);
}
static const VkTextureSample *graphics_sample(VkExec *, const GfxShaderRes *, uint64_t, VkTextureSample *,
                                               VkTextureAliasRead **);
static VkImageView alias_sample_view_locked(VkTextureAliasRead *, const VkTexImage *, const view_t *, int, uint16_t);
static int graphics_samples_active(void);

// Returns whether the image bound was made without its top mip levels (texture detail, VkTexImage.skip).
static int tex_info_full_sample(VkExec *ex, const GfxShaderRes *r, uint64_t h, int storage, int separate,
                                VkDescriptorImageInfo *out, VkImage *image, int demanded,
                                VkTextureReadKey *selected, VkTextureSample *cache) {
    int ms = (r->type & 0x200) != 0, reduced = 0;
    *image = VK_NULL_HANDLE;
    if (selected) *selected = (VkTextureReadKey){0};
    if (demanded && vk_texture_deferred()) return 0;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler samp = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL;
    VkTextureAliasRead *alias = NULL;
    if (h) {
        view_t v = {0};
        int hv = 0;
        const VkTexImage *img = NULL;
        int logical = NVN_HANDLE_TEX(h);
        int historical, native = -1;
        uint64_t registration = 0;
        int canonical = 0;
        if (storage) {
            historical = vk_texture_registration_expected_locked(logical, NULL);
            if (!historical) {
                native = registered_slot_locked(logical);
                img = vk_texture_by_id_locked(native, &v, &hv);
            }
        } else {
            unsigned flags = demanded ? VK_TEXTURE_READ_REQUIRED : 0;
            if (r->exact || vk_dlaa_swap_img || (twin_dispatch && !twin_compare_resource(r)) || ex->dc->mo_ovr_on)
                flags |= VK_TEXTURE_READ_FORCE_COMPAT;
            VkTextureSample sample;
            VkTextureSampleStatus status;
            // Pure views of this same slot under the texture lock share one qualified source selection.
            // A 3D copy or exact/native substitution can change the association before the next view.
            if (cache && (flags & VK_TEXTURE_READ_FORCE_COMPAT || res_view_type(r->type) == VK_IMAGE_VIEW_TYPE_3D)) {
                *cache = (VkTextureSample){0};
                cache = NULL;
            }
            if (graphics_sample(ex, r, h, &sample, &alias)) {
                status = VK_TEXTURE_SAMPLE_READY;
            } else if (cache && cache->canonical) {
                sample = *cache;
                status = VK_TEXTURE_SAMPLE_READY;
            } else {
                status = vk_texture_resolve_sample_locked(logical, flags, &sample);
                if (cache && status == VK_TEXTURE_SAMPLE_READY && sample.canonical) *cache = sample;
            }
            historical = sample.historical;
            native = sample.native_slot;
            registration = sample.registration;
            canonical = sample.canonical;
            if (status == VK_TEXTURE_SAMPLE_CANONICAL_REFUSED) {
                if (demanded && vk_texture_sample_wait_gpa_locked(ex, logical)) return 0;
                if (selected) selected->refused = 1;
                if (demanded) {
                    vk_exec_sample_source_refused(ex, logical);
                    return 0;
                }
            }
            if (status == VK_TEXTURE_SAMPLE_READY || status == VK_TEXTURE_SAMPLE_FALLBACK)
                img = sample.image, v = sample.view, hv = sample.has_view;
        }
        if (demanded && (historical == VK_TEXTURE_REGISTRATION_GONE ||
                        (historical == VK_TEXTURE_REGISTRATION_EXACT && storage))) {
            vk_exec_registration_gone(ex, logical);
            return 0;
        }
        if (historical == VK_TEXTURE_REGISTRATION_EXACT && !storage && res_view_type(r->type) == VK_IMAGE_VIEW_TYPE_3D) {
            VkTextureSampleStatus status = vk_texture_history_flat3d_locked(logical, &img, NULL);
            if (status != VK_TEXTURE_SAMPLE_READY && (demanded || flat3d_pool_consuming)) {
                vk_exec_registration_gone(ex, demanded ? logical : -logical - 1);
                return 0;
            }
        }
        // A shader that reads this binding's texels by position, or asks for its size, needs every level of the
        // texture where the game put it (gfx_shader.c reflect_exact): one made without its top levels is made again.
        if (!historical && img && img->skip && r->exact)
            img = vk_texture_exact_by_id_locked(native, &v, &hv);
        if (img && storage && (r->flags & 4)) img = vk_texture_writable_locked(img);
        reduced = img && img->skip;
        VkTextureReadKey key = {.registration = registration, .native_slot = native, .canonical = canonical};
        if (img && alias) {
            view = alias_sample_view_locked(alias, img, &v, hv, r->type);
            if (view) *image = img->image;
            else {
                vk_exec_required_graphics_unavailable(ex, 0, "reconstructed sample view unavailable");
                return 0;
            }
        } else if (img) view = get_view_actual(ex, img, &v, hv, r->type, storage, image,
                                               demanded || flat3d_pool_consuming, key);
        if (view && !storage && *image == img->image)
            twin_capture_view(img, &v, hv, h, r, key, historical, out);
        if (view && !storage && !historical && !alias) {
            if (*image == img->image) vk_texture_registration_note_locked(native, img, &v, hv);
            if (selected && registration && (*image == img->image || vk_texture_flat3d_selected_current_locked(key, *image)))
                *selected = key;
        }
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
        if (!view && storage) {
            vk_exec_required_graphics_unavailable(ex, 0, "typed storage stand-in is unavailable");
            return 0;
        }
    }
    if (!samp) samp = r->type & 0x400 ? Z.samp_shadow : Z.samp;
    *out = (VkDescriptorImageInfo){separate || storage ? VK_NULL_HANDLE : samp, view, layout};
    return reduced;
}

static int tex_info_full(VkExec *ex, const GfxShaderRes *r, uint64_t h, int storage, int separate,
                         VkDescriptorImageInfo *out, VkImage *image, int demanded, VkTextureReadKey *selected) {
    return tex_info_full_sample(ex, r, h, storage, separate, out, image, demanded, selected, NULL);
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
// last current; the whole set when the log has wrapped). Writes within a submission go to its own set at once, until a
// part of the submission goes to the queue early (vk_exec.c maybe_split): that part may read any entry of the set, so
// the set is sealed (vk_exec_pool_split) and the next sync takes the following set as if a new submission began.
// Writing into it instead updated descriptors a pending command buffer reads, which Vulkan does not allow: the part
// sampled textures registered after it went, and on RADV a texture whose memory was mapped after the part's submit is
// absent from that submit's page tables, a GPU page fault on the 128x128 probe pass of Kokiri Forest's first frame
// (RADV's radv_wait_for_vm_map_updates hid it, as did NX2NAVI_SPLIT_DRAWS=0).
volatile uint32_t vk_pool_kinds_used;
// Per texture slot, what pool_fill keeps between refills: the descriptor hash of the registration it was read under,
// and the lookup memo stamp its entries were last written from (0: none) with the kinds that write covered.
typedef struct {
    uint64_t kh;
    uint32_t kreg, stamp, fmask, selected_kinds;
    VkTextureReadKey selected;
} PoolSlot;
enum { POOL_MISSING_HISTORY = 1, POOL_SOURCE_REFUSED, POOL_SOURCE_RESTORE };

enum { VK_EXEC_POOL_MEMBER_LIMIT = GFX_SHADER_POOL_INDEX_LIMIT * 3 };
typedef struct {
    struct { uint32_t slot, kinds; } entries[VK_EXEC_POOL_MEMBER_LIMIT];
    uint32_t count;
} VkExecPoolIndices;

struct VkExecPoolGrant {
    VkDescriptorSet set;
    VkTextureRegistrationScope *scope_lease;
    uint64_t scene, generation, pool, scope, publication;
    uint32_t index, kinds;
    int held, finite;
    RcRegistryPosition read;
    VkExecPoolIndices indices;
};

typedef struct {
    VkTextureAliasRead *read;
    VkTextureSample sample;
    VkTexImage image;
    uint32_t slot, kinds;
    int installed;
} PoolAliasMember;

typedef struct {
    PoolAliasMember members[VK_EXEC_ALIAS_READ_LIMIT];
    uint32_t count;
    int refused;
} PoolAliases;

typedef struct {
    VkTextureRestore *restore;
    VkExec *ex;
    RcRegistryPosition read;
    VkExecPoolGrant base;
    uint32_t logical, kinds, restored_kinds;
    const VkExecPoolIndices *indices;
    PoolAliases *aliases;
    int target_set;
} GraphicsPoolRestore;

// Only the ordered graphics preflight opts into required restoration while walking changed slots.
static GraphicsPoolRestore *graphics_pool_restore;

static uint32_t pool_request_kinds(const GraphicsPoolRestore *request, uint32_t slot) {
    if (!request->indices) return request->kinds;
    for (uint32_t i=0;i<request->indices->count;++i)
        if (request->indices->entries[i].slot==slot) return request->indices->entries[i].kinds;
    return 0;
}
static PoolAliasMember *pool_alias_member(PoolAliases *aliases, uint32_t slot) {
    if (aliases) for (uint32_t i = 0; i < aliases->count; ++i)
        if (aliases->members[i].slot == slot) return &aliases->members[i];
    return NULL;
}

static void pool_aliases_cancel(PoolAliases *aliases) {
    for (uint32_t i = 0; i < aliases->count; ++i) vk_texture_alias_read_cancel(aliases->members[i].read);
}

#define POOL_SETS VK_POOL_SETS
#define POOL_LOG (1u << 20)   // entries of the change log: binding * VK_POOL_TEX + id, one per write
static struct {
    VkDescriptorSetLayout layout, empty;
    VkDescriptorPool dpool;
    VkDescriptorSet set;               // the current submission's (sets[cur])
    VkDescriptorSet sets[POOL_SETS];
    TextureImagePublication *publication[POOL_SETS];
    uint8_t set_rebuild[POOL_SETS];
    uint8_t registration_gone[VK_POOL_TEX];
    uint32_t set_registration_gone[POOL_SETS];  // first missing logical slot plus one
    uint8_t set_registration_missing[POOL_SETS];
    uint8_t set_prefix_complete[POOL_SETS];
    uint32_t set_prepare_refs[POOL_SETS];
    uint64_t set_generation[POOL_SETS];
    uint32_t registration_gone_count;
    uint32_t publication_updates;      // owners with descriptor writes queued for pool_flush
    int wanted_reconcile;              // pressure retired a cached manifest; revalidate wanted raw handles
    uint64_t registration_scope;       // zero is the current slot table, otherwise one command-visible horizon
    uint64_t registration_publication, registration_target;
    uint64_t registration_pool;
    int registration_limit, registration_live;
    int registration_refresh;
    int registration_bound;            // this native set already belongs to a recorded draw
    uint64_t set_fence[POOL_SETS];     // the timeline value of the last submission that bound it
    uint64_t set_synced[POOL_SETS];    // the change-log position up to which it holds every write
    int nsets, cur, all;               // all: the first fill, written to every set
    uint64_t cur_fence;                // the submission sets[cur] serves
    uint64_t completed_generation;     // advanced only after refresh, catch-up and flush finish
    uint64_t authority;                // compatibility guard until all pool slots hold per-resource authority captures
    int publication_exhausted;         // generation wrap disables group reuse rather than permitting an ABA match
    uint32_t *log;                     // POOL_LOG entries
    uint64_t logn;                     // writes so far
    uint64_t *last;                    // per entry: the log position of its newest write (catch-up writes it once, there)
    uint64_t switches, waits, catchup, written, rewrites, catch_ns, sync_ns, n_slots, n_refill, n_fresh;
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
    int ready, uab, sealed, partially_bound, finite_reconcile;            // sealed: a part of the current submission already reads sets[cur]
    uint32_t kinds, gen, epoch, sgen;
    int retry;                         // the last sync left slots to the creation budget
    uint64_t frame, frame_ns;          // the frame of the last sync, and the sync time spent in it (pool_create_ns)
    uint64_t n_frame_stops, n_defer_skips;   // syncs that created nothing for the frame's time, lookups they skipped
    uint64_t *tok;                     // per texture slot: vk_texture_slot_token it was filled under (0: stand-ins)
    VkImage *image;                    // exact image identity accompanying each wanted descriptor view
    VkImageView *view;                 // [kind * VK_POOL_TEX + id]: what the entry holds
    VkSampler *samp;                   // [id]
    uint64_t writes;
    // pool marks (vk_exec_pool_marks): the device buffer the marked shaders write, read-back copies in a ring
    VkBuffer marks;
    VmaAllocation marks_alloc;
    struct { VkBuffer buf; VmaAllocation alloc; const uint32_t *p; uint64_t fence; } rb[4];
    int rb_head, rb_n, marks_ready;
    uint64_t marks_owner;
    int marks_owner_valid, marks_mixed;
    uint32_t marks_since;              // submissions that recorded work since the last copy
} PL;

static int pool_native_slot(int logical) {
    return vk_texture_pool_slot_locked(PL.registration_pool, logical);
}

static uint64_t pool_slot_token(int logical) {
    int native = pool_native_slot(logical);
    uint64_t token = native >= 0 ? vk_texture_slot_token(native) : 0;
    if (!token && PL.registration_scope) {
        int historical = vk_texture_registration_expected_locked(logical, NULL);
        if (historical == VK_TEXTURE_REGISTRATION_EXACT || historical == VK_TEXTURE_REGISTRATION_GONE) token = 1;
    }
    return token;
}

static int pool_visible_slots(void) {
    int count = vk_texture_pool_count_locked(PL.registration_pool);
    if (!count && PL.registration_scope) count = PL.registration_limit;
    return count > VK_POOL_TEX ? VK_POOL_TEX : count;
}

static void pool_marks_make(void);

static VkDescriptorSetLayout pool_layout_make(void) {
    VkCtx *c = vk_ctx();
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
    vkGetPhysicalDeviceFeatures2(c->phys, &f2);   // create_device enables every supported feature
    PL.partially_bound=f12.descriptorBindingPartiallyBound;
    PL.uab = f12.descriptorBindingSampledImageUpdateAfterBind && f12.descriptorBindingPartiallyBound &&
             f12.descriptorBindingUpdateUnusedWhilePending;
    int marks = vk_pool_marks_enabled();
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
    VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_POOL_KINDS * VK_POOL_TEX},
                                  {VK_DESCRIPTOR_TYPE_SAMPLER, VK_POOL_SAMP}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    uint32_t nps = marks ? 3 : 2;
    // POOL_SETS sets, fewer where the device has no room for them (one at the least, as before)
    for (int n = POOL_SETS; n >= 1 && !PL.nsets; n--) {
        VkDescriptorPoolSize psn[3];
        for (uint32_t i = 0; i < nps; i++) psn[i] = (VkDescriptorPoolSize){ps[i].type, ps[i].descriptorCount * (uint32_t)n};
        VkDescriptorPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                         .flags = PL.uab ? VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT : 0,
                                         .maxSets = (uint32_t)n, .poolSizeCount = nps, .pPoolSizes = psn};
        if (vkCreateDescriptorPool(c->device, &pi, NULL, &PL.dpool) != VK_SUCCESS) continue;
        VkDescriptorSetLayout ls[POOL_SETS];
        for (int i = 0; i < n; i++) ls[i] = l;
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = PL.dpool,
                                          .descriptorSetCount = (uint32_t)n, .pSetLayouts = ls};
        if (vkAllocateDescriptorSets(c->device, &ai, PL.sets) == VK_SUCCESS) PL.nsets = n;
        else vkDestroyDescriptorPool(c->device, PL.dpool, NULL), PL.dpool = VK_NULL_HANDLE;
    }
    if (!PL.nsets) rt_fatal("vk: the texture pool set failed");
    if (marks) pool_marks_make();
    PL.set = PL.sets[0];
    PL.log = malloc(sizeof *PL.log * POOL_LOG);
    PL.last = calloc((size_t)VK_POOL_KINDS * VK_POOL_TEX + VK_POOL_SAMP, sizeof *PL.last);
    if (!PL.log || !PL.last) rt_fatal("vk: out of memory");
    PL.tok = calloc(VK_POOL_TEX, sizeof *PL.tok);
    PL.view = calloc((size_t)VK_POOL_KINDS * VK_POOL_TEX, sizeof *PL.view);
    PL.image = calloc((size_t)VK_POOL_KINDS * VK_POOL_TEX, sizeof *PL.image);
    PL.samp = calloc(VK_POOL_SAMP, sizeof *PL.samp);
    PL.ps = calloc(VK_POOL_TEX, sizeof *PL.ps);
    PL.unres_on = calloc(VK_POOL_TEX, 1);
    PL.unres_in = calloc(VK_POOL_TEX, 1);
    PL.ent = calloc(VK_POOL_TEX, sizeof *PL.ent);
    if (!PL.tok || !PL.view || !PL.image || !PL.samp || !PL.ps || !PL.unres_on || !PL.unres_in || !PL.ent) rt_fatal("vk: out of memory");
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
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)VK_POOL_TEX * 4,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateBuffer(c->vma, &bi, &ai, &PL.marks, &PL.marks_alloc, NULL) != VK_SUCCESS)
        rt_fatal("vk: the texture pool marks buffer failed");
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo hi = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    for (int i = 0; i < MARKS_RB; i++) {
        VmaAllocationInfo info;
        if (vmaCreateBuffer(c->vma, &bi, &hi, &PL.rb[i].buf, &PL.rb[i].alloc, &info) != VK_SUCCESS || !info.pMappedData)
            rt_fatal("vk: the texture pool marks read-back buffer failed");
        PL.rb[i].p = info.pMappedData;
    }
    VkDescriptorBufferInfo di = {PL.marks, 0, VK_WHOLE_SIZE};
    for (int i = 0; i < PL.nsets; i++) {
        VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = PL.sets[i],
                                  .dstBinding = VK_POOL_MARK_BINDING, .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &di};
        vkUpdateDescriptorSets(c->device, 1, &w, 0, NULL);
    }
    __atomic_store_n(&PL.marks_ready, 1, __ATOMIC_RELEASE);   // the recording thread reads the rest after this
}

static void pool_marks_release(VkCtx *c) {   // vk_exec_draw_shutdown: a probe ends with the device idle
    if (!PL.marks) return;
    __atomic_store_n(&PL.marks_ready, 0, __ATOMIC_RELEASE);
    vmaDestroyBuffer(c->vma, PL.marks, PL.marks_alloc);
    for (int i = 0; i < MARKS_RB; i++)
        if (PL.rb[i].buf) vmaDestroyBuffer(c->vma, PL.rb[i].buf, PL.rb[i].alloc), PL.rb[i].buf = VK_NULL_HANDLE;
    PL.marks = VK_NULL_HANDLE;
}

void vk_exec_pool_marks(VkExec *ex) {
    if (!__atomic_load_n(&PL.marks_ready, __ATOMIC_ACQUIRE) || PL.marks_mixed ||
        !vk_texture_pool_primary(PL.marks_owner)) return;
    VkCtx *c = vk_ctx();
    uint64_t done = vk_sync_fence_done();
    while (PL.rb_n) {   // the copies the GPU completed, in submission order
        int i = (PL.rb_head - PL.rb_n + MARKS_RB) % MARKS_RB;
        if (PL.rb[i].fence > done) break;
        vmaInvalidateAllocation(c->vma, PL.rb[i].alloc, 0, VK_WHOLE_SIZE);
        vk_pool_marks_read(PL.rb[i].p, VK_POOL_TEX);
        PL.rb_n--;
    }
    if (++PL.marks_since < MARKS_EVERY || PL.rb_n == MARKS_RB) return;
    PL.marks_since = 0;
    int i = PL.rb_head;
    PL.rb_head = (PL.rb_head + 1) % MARKS_RB, PL.rb_n++;
    PL.rb[i].fence = ex->fence;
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

static int pool_create_budget(void) {
    static int n = -1;
    if (n < 0) {
        n = cfg_int("NX2NAVI_POOL_CREATE_BUDGET");
        if (n < 1) n = 1;
    }
    return pool_loading ? 1 << 20 : n;
}

// The refresh runs before every draw that binds the pools, not once per submission, so the count above held for each
// draw: an area load made 4,925 entries (1.7 GB of uploads) in one 430 ms frame, and while slots were left over every
// draw walked the whole table and looked each of them up again (key and hash), about 100 ms of that frame on its own.
// Once a frame's refreshes have taken NX2NAVI_POOL_CREATE_MS (default 6; 0: no limit), its later ones create nothing,
// and skip the slots left earlier in the frame (pool_defer) instead of looking them up again; the first refresh of
// each frame keeps its count budget. The slots left keep their stand-in, a few frames longer in a large load.
static uint64_t pool_create_ns(void) {
    static int64_t ns = -1, load_ns;
    if (ns < 0) {
        int ms = cfg_int("NX2NAVI_POOL_CREATE_MS"), lms = cfg_int("NX2NAVI_POOL_LOAD_MS");
        load_ns = (int64_t)(lms < 1 ? 1 : lms) * 1000000;
        ns = (int64_t)(ms < 0 ? 0 : ms) * 1000000;
    }
    return (uint64_t)(pool_loading && ns ? load_ns : ns);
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
    uint32_t kinds,source,native,source_epoch;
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
    int group=vk_texture_slot_group_locked(pool_native_slot(id));
    if(group<0)return 0;
    const typeof(pool_diag_groups[0]) *d=&pool_diag_groups[(uint32_t)group%POOL_DIAG_GROUPS];
    return d->sync && d->sync==pool_diag_sync && d->group==(uint32_t)group &&
        d->agen==(uint32_t)pool_slot_token(id) && (d->kinds&kinds)==kinds;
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
    if(r->source || r->native)pool_source_members[id/32]|=bit;else pool_source_members[id/32]&=~bit;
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

static TextureImagePublication *pool_member_installed_images(void) {
    int set = PL.cur;
    if (PL.set_rebuild[set] || PL.wanted_reconcile || (PL.publication_updates & (1u << set)) ||
        PL.set_synced[set] != PL.logn || PL.registration_target != PL.registration_publication ||
        PL.registration_scope != vk_texture_registration_scope_token() ||
        PL.registration_pool != vk_exec_texture_pool()) return NULL;
    return PL.publication[set];
}

// The outgoing set owns its indexed images until normal catch-up transfers each unchanged entry to the
// destination set. This borrow is confined to pool_sync under the ordered owner or pool_mt.
static const TextureImagePublication *pool_transfer_images;

static int pool_selected_schedule(const PoolSlot *slot, uint32_t descriptor, RcRegistryPosition *next) {
    VkImage image = PL.image[descriptor];
    const TextureImagePublication *installed = slot->selected.canonical ? pool_member_installed_images() : NULL;
    if (installed && vk_texture_published_sample_schedule_locked(installed, descriptor, slot->selected, image, next))
        return VK_TEXTURE_BINDING_SOURCE;
    if (slot->selected.canonical && pool_transfer_images &&
        vk_texture_published_sample_schedule_locked(pool_transfer_images, descriptor, slot->selected, image, next))
        return VK_TEXTURE_BINDING_SOURCE;
    // Before catch-up this validates only a currently resident exact image. Detached cached descriptors
    // can renew their read permission only at their actual indexed native publication.
    int proof = vk_texture_resolved_schedule_locked(slot->selected, image, next);
    if (proof || slot->selected.canonical || !slot->selected.registration) return proof;
    installed = pool_member_installed_images();
    if (!installed || !view_of.klen) return 0;
    const VkTexImage *source;
    view_t view;
    int has_view;
    RcRegistryPosition until;
    if (!vk_texture_published_alias_schedule_locked(installed, descriptor, descriptor % VK_POOL_TEX,
            slot->selected, image, &source, &view, &has_view, &until)) return 0;
    ViewKey key;
    uint32_t kind = descriptor / VK_POOL_TEX;
    if (!texture_view_key(source, &view, has_view, pool_kind_type(kind), 0, &key) ||
        (VkImageView)nvn_hm_get(&view_of, &key) != PL.view[descriptor]) return 0;
    if (next) *next = until;
    return VK_TEXTURE_BINDING_SOURCE;
}

static int pool_need_alias_locked(GraphicsPoolRestore *request, uint32_t id, uint32_t kind, int force) {
    if (!request->aliases) return 0;
    PoolAliasMember *member = pool_alias_member(request->aliases, id);
    if (member) return member->kinds >> kind & 1 ? -1 : 0;
    PoolAliasMember selected = {.slot = id};
    int status = vk_texture_alias_sample_capture_locked((int)id, &selected.read, &selected.sample, &selected.image, force);
    if (status <= 0) {
        request->aliases->refused |= status < 0;
        return status;
    }
    const uint32_t kinds = pool_request_kinds(request, id);
    for (uint32_t k = 0; k < VK_POOL_KINDS; ++k) if (kinds >> k & 1) {
        ViewKey key;
        if (texture_view_key(&selected.image, &selected.sample.view, selected.sample.has_view, pool_kind_type(k), 0, &key))
            selected.kinds |= 1u << k;
    }
    if (!(selected.kinds >> kind & 1) || request->aliases->count == VK_EXEC_ALIAS_READ_LIMIT) {
        vk_texture_alias_read_cancel(selected.read);
        request->aliases->refused = 1;
        return -1;
    }
    request->aliases->members[request->aliases->count++] = selected;
    return -1;
}

// A live GPU producer can have no immutable CPU material. Claim this as a distinct native provider only
// for the synchronized descriptor and receiver view; the ordinary scope and source proofs still run.
static int pool_gpu_binding(uint32_t id, uint32_t kind, VkImage expected, RcRegistryPosition *until) {
    if (!graphics_pool_restore || !(pool_request_kinds(graphics_pool_restore,id) >> kind & 1)) return 0;
    TextureImagePublication *images = pool_member_installed_images();
    if (!images) return 0;
    const uint32_t index = kind * VK_POOL_TEX + id;
    RcRegistryPosition read = vk_exec_resource_position();
    VkTextureAliasRead *alias = vk_texture_publication_alias_locked(images, index, expected);
    if (alias && vk_texture_alias_published_current_locked((int)id, alias, read)) {
        *until = (RcRegistryPosition){read.scene, read.ordinal + 1};
        return 1;
    }
    if (pool_need_alias_locked(graphics_pool_restore, id, kind, alias != NULL) < 0 || alias) return -1;
    if (!view_of.klen) return 0;
    VkTextureSample sample;
    int status = vk_texture_pool_gpu_sample_locked(id, expected, &sample);
    int retained = vk_texture_publication_contains_native_locked(images, index, expected);
    if (status <= 0) return retained ? -1 : 0;
    if (in_fbl(graphics_pool_restore->ex, expected)) return -1;
    ViewKey key;
    if (!texture_view_key(sample.image, &sample.view, sample.has_view, pool_kind_type(kind), 0, &key) ||
        (VkImageView)nvn_hm_get(&view_of, &key) != PL.view[index] ||
        !vk_texture_pool_gpu_hold_locked(images, index, &sample)) return -1;
    *until = (RcRegistryPosition){read.scene, read.ordinal + 1};
    return 1;
}

static int pool_slot_binding_receipt(uint32_t id,uint32_t kinds,RcRegistryPosition *next) {
    // A positionless refresh or earlier producer can leave a current source unavailable. Recheck it at
    // the actual read before sealing that slot. A stand-in from maintenance carries no source receipt.
    if (PL.registration_gone[id] == POOL_SOURCE_REFUSED) return 0;
    const PoolSlot *slot = &PL.ps[id];
    int canonical = kinds && slot->selected.canonical && (slot->selected_kinds & kinds) == kinds;
    if (canonical) {
        RcRegistryPosition position = vk_exec_resource_position(), edge = {0};
        uint64_t generation = pool_member_generation();
        uint64_t authority = rc_registry_authority_epoch(rc_registry_runtime());
        uint32_t epoch = vk_texture_epoch();
        pool_member_checks++;
        pool_member_invalidate(id);
        if (!generation || !position.scene) return 0;
        for (uint32_t k = 0; k < VK_POOL_KINDS; k++) if (kinds >> k & 1) {
            uint32_t descriptor = k * VK_POOL_TEX + id;
            if (!PL.image[descriptor]) return 0;
            RcRegistryPosition part = {0};
            if (pool_selected_schedule(slot, descriptor, &part) != VK_TEXTURE_BINDING_SOURCE) return 0;
            if (part.scene && (!edge.scene || rc_registry_position_compare(part, edge) < 0)) edge = part;
        }
        if (generation != pool_member_generation() ||
            authority != rc_registry_authority_epoch(rc_registry_runtime()) || epoch != vk_texture_epoch()) return 0;
        pool_association_detach(id);
        pool_member[id] = (PoolMemberReceipt){.generation = generation, .authority = authority, .token = PL.tok[id],
            .kinds = kinds, .source = 1, .source_epoch = epoch, .origin = position, .next = edge};
        pool_member_schedule(id);
        if (next) *next = edge;
        return 1;
    }
    VkImage historical_image;
    int historical = vk_texture_registration_expected_locked((int)id, &historical_image);
    if (historical != VK_TEXTURE_REGISTRATION_CURRENT) {
        // Validate the descriptor identity installed for this history, including a missing entry. A GONE member
        // can finish native table maintenance, but the selected set still cannot certify a required draw.
        for (uint32_t k = 0; k < VK_POOL_KINDS; k++) if (kinds >> k & 1) {
            VkImage image = PL.image[(size_t)k * VK_POOL_TEX + id];
            VkImage expected = historical_image;
            if ((pool_kind_type(k) & 0xff) == 4 && historical == VK_TEXTURE_REGISTRATION_EXACT) {
                const VkTexImage *child;
                VkTextureSampleStatus status = vk_texture_history_flat3d_locked((int)id, &child, NULL);
                if (status == VK_TEXTURE_SAMPLE_READY) {
                    expected = child->image;
                    if (flat3d_pool_consuming && !image) return 0;
                    const TextureImagePublication *installed = image ? pool_member_installed_images() : NULL;
                    if (installed && !vk_texture_history_flat3d_installed_locked((int)id, installed,
                                                              k * VK_POOL_TEX + id, expected)) return 0;
                } else expected = VK_NULL_HANDLE;
            }
            if (image && image != expected) return 0;
        }
        PoolMemberReceipt *receipt = &pool_member[id];
        *receipt = (PoolMemberReceipt){.generation = pool_member_generation(), .kinds = kinds,
                                      .token = pool_slot_token((int)id)};
        pool_member_schedule(id);
        if (next) *next = (RcRegistryPosition){0};
        return 1;
    }
    int grouped=pool_association_member(id,kinds);
    if(grouped>=0){if(next)*next=(RcRegistryPosition){0};return grouped;}
    PoolMemberReceipt *receipt=&pool_member[id];
    RcRegistryPosition position=vk_exec_resource_position(),edge={0};
    uint64_t generation=pool_member_generation();
    uint64_t authority=rc_registry_authority_epoch(rc_registry_runtime()),token=pool_slot_token((int)id);
    uint64_t legacy=rc_registry_authority_epoch(rc_registry_runtime());
    uint32_t epoch=vk_texture_epoch();
    if(generation && receipt->generation==generation && receipt->kinds==kinds &&
        receipt->token==token && (!receipt->source || receipt->authority==authority || pool_source_authority==authority) &&
       (!receipt->legacy_authority || receipt->legacy_authority==legacy) &&
       ((!receipt->source && !receipt->native) || (receipt->source_epoch==epoch && position.scene==receipt->origin.scene &&
        rc_registry_position_compare(position,receipt->origin)>=0 &&
        (!receipt->next.scene || rc_registry_position_compare(position,receipt->next)<0)))) {
        pool_member_hits++;if(next)*next=receipt->next;return 1;
    }
    pool_member_checks++;pool_member_invalidate(id);
    vk_pool_frontier_set(&pool_frontier,id,0);
    if(!generation || !position.scene)return 0;
    uint32_t source=0,native=0,uses_legacy=0;
    for(uint32_t k=0;k<VK_POOL_KINDS;k++)if(kinds>>k&1) {
        VkImage image=PL.image[(size_t)k*VK_POOL_TEX+id];RcRegistryPosition part={0};
        if(image) {
            int gpu = pool_gpu_binding(id, k, image, &part);
            if (gpu < 0) return 0;
            if (gpu) native = 1;
            else {
                int proof = slot->selected.registration && (slot->selected_kinds >> k & 1) ?
                    pool_selected_schedule(slot, k * VK_POOL_TEX + id, &part) :
                    vk_texture_binding_schedule_locked(pool_native_slot((int)id), image, &part);
                if (!proof) return 0;
                source |= (proof & VK_TEXTURE_BINDING_SOURCE) != 0;
                uses_legacy |= (proof & VK_TEXTURE_BINDING_LEGACY) != 0;
            }
        }
        if(part.scene && (!edge.scene || rc_registry_position_compare(part,edge)<0))edge=part;
    }
    if(generation!=pool_member_generation() || token!=pool_slot_token((int)id) ||
       ((source || native) && (authority!=rc_registry_authority_epoch(rc_registry_runtime()) || epoch!=vk_texture_epoch())) ||
       (uses_legacy && (!legacy || legacy!=rc_registry_authority_epoch(rc_registry_runtime()))))return 0;
    *receipt=(PoolMemberReceipt){.generation=generation,.authority=authority,.token=token,
        .legacy_authority=uses_legacy?legacy:0,.kinds=kinds,.source=source,.native=native,
        .source_epoch=(source || native)?epoch:0,.origin=position,.next=edge};
    pool_member_schedule(id);
    if(next)*next=edge;return 1;
}
static int pool_slot_binding_current(uint32_t id,uint32_t kinds) {
    return pool_slot_binding_receipt(id,kinds,NULL);
}

static uint32_t pool_transfer_selected_kinds(uint32_t id, uint32_t kinds) {
    const PoolSlot *slot = &PL.ps[id];
    if (!pool_transfer_images || !slot->selected.canonical) return 0;
    kinds &= slot->selected_kinds;
    uint32_t retained = 0;
    for (uint32_t k = 0; k < VK_POOL_KINDS; k++) if (kinds >> k & 1) {
        uint32_t descriptor = k * VK_POOL_TEX + id;
        if (vk_texture_published_sample_schedule_locked(pool_transfer_images, descriptor, slot->selected,
                PL.image[descriptor], NULL)) retained |= 1u << k;
    }
    return retained;
}

static int pool_keep_selected(uint32_t id, uint32_t kinds) {
    const PoolSlot *slot = &PL.ps[id];
    if (!kinds || !slot->selected.canonical || (slot->selected_kinds & kinds) != kinds) return 0;
    // A cached receipt may describe the outgoing or desired table. Transfer verifies each actual index.
    if (pool_transfer_images) return pool_transfer_selected_kinds(id, kinds) == kinds;
    return pool_member_installed_images() && pool_slot_binding_current(id, kinds);
}
// Ordinary advancement visits only the members whose proof expired. Failed members remain in the frontier,
// without making all other table members repeat resolution. Lost history and broad metadata changes rebuild.
static void pool_frontier_dirty_slot(int native,void *unused) {
    (void)unused;
    int id = vk_texture_pool_logical_locked(PL.registration_pool, native);
    if(id>=0 && id<VK_POOL_TEX && pool_association_slot[id].owner) {
        pool_association_member((uint32_t)id,PL.kinds);
        if(pool_association_slot[id].owner)return;
    }
    if(id>=0 && id<pool_frontier_state.count && pool_member[id].token!=pool_slot_token(id)) {
        if(rt_trace&RT_TRACE_PERF) {
            pool_diag.invalidated++;
            pool_diag.grouped+=vk_texture_slot_group_locked(native)>=0;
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
static void pool_frontier_source_slot(int native,void *unused) {
    (void)unused;
    int id = vk_texture_pool_logical_locked(PL.registration_pool, native);
    if(id>=0 && id<VK_POOL_TEX && (pool_member[id].source || pool_member[id].native)) {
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
// Some members can only renew their exact binding after the selected descriptor set has caught up.
static void pool_order_renew_installed(RcRegistryPosition read) {
    const TextureImagePublication *images = pool_member_installed_images();
    if (!images) return;
    // The synchronized native set owns its exact members. When a group shortcut remains unresolved
    // after normal refresh, re-prove its members individually before granting this required read.
    while (pool_association_frontier.count) {
        uint32_t index = pool_association_frontier.ids[0];
        vk_pool_frontier_remove(&pool_association_frontier, index);
        pool_association_release(index + 1);
    }
    if (!pool_frontier.count || pool_frontier.deadline[pool_frontier.ids[0]] > read.ordinal) return;
    unsigned pending = 0;
    // This is a second proof pass at the same read, with the installed owner now known. A failed
    // certificate stays due, and no validation result can enqueue itself into this bounded pass.
    while (pool_frontier.count) {
        uint32_t id = pool_frontier.ids[0];
        if (pool_frontier.deadline[id] > read.ordinal) break;
        pool_frontier_work[pending++] = id;
        vk_pool_frontier_remove(&pool_frontier, id);
    }
    for (unsigned i = 0; i < pending; ++i) {
        uint32_t id = pool_frontier_work[i];
        uint64_t token = pool_slot_token(id);
        int installed = token == PL.tok[id] && !PL.registration_gone[id] &&
                        pool_slot_binding_receipt(id, PL.kinds, NULL);
        for (uint32_t k = 0; installed && k < VK_POOL_KINDS; ++k) if (PL.kinds >> k & 1) {
            uint32_t descriptor = k * VK_POOL_TEX + id;
            VkImage image = PL.image[descriptor];
            if (image && !vk_texture_publication_contains_image_locked(images, descriptor, image)) installed = 0;
        }
        if (installed) pool_member_schedule(id);
        else pool_member_invalidate(id);
    }
}

static void pool_order_publish(void) {
    RWT_REGION(work_publish, RWT_REGION_POOL_ORDER_PUBLISH);
    RcRegistryPosition position=vk_exec_resource_position(),next={0};
    uint64_t authority=rc_registry_authority_epoch(rc_registry_runtime());
    uint64_t legacy=rc_registry_authority_epoch(rc_registry_runtime());
    uint64_t mapping=mem_mapping_serial(),protection=mem_protection_serial();
    uint32_t slots=vk_texture_slots_gen(),epoch=vk_texture_epoch(),samplers=vk_sampler_gen();
    int valid=!PL.finite_reconcile && !PL.set_registration_gone[PL.cur] && position.scene &&
        authority && mapping && protection &&
        rc_registry_position_open(rc_registry_runtime(),position);
    RWT_REGION_CALL(RWT_REGION_TEXTURE_LOCK, vk_texture_lock());
    int count=pool_visible_slots();
    if (valid) valid = pool_frontier_prepare(PL.kinds, count);
    if (valid && graphics_pool_restore && !graphics_pool_restore->indices) pool_order_renew_installed(position);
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
        __atomic_load_n(&PL.registration_scope, __ATOMIC_ACQUIRE) != vk_texture_registration_scope_token() ||
        __atomic_load_n(&PL.registration_pool, __ATOMIC_ACQUIRE) != vk_exec_texture_pool() ||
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
    PL.set_generation[PL.cur] = PL.completed_generation;
    pool_order_publish();
    __atomic_store_n(&pool_ready_authority, PL.authority, __ATOMIC_RELEASE);
    __atomic_store_n(&pool_ready_generation, PL.completed_generation, __ATOMIC_RELEASE);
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
        vk_texture_publication_release(PL.publication[i]);
        PL.publication[i] = NULL;
    }
    PL.ready = 0;
    PL.publication_updates = 0;
    plat_mutex_unlock(&pool_mt);
}
static VkWriteDescriptorSet pool_w[POOL_WBATCH];
static VkDescriptorImageInfo pool_ii[POOL_WBATCH];
static uint32_t pool_nw;

static void pool_flush(void) {
    if (pool_nw) vkUpdateDescriptorSets(vk_ctx()->device, pool_nw, pool_w, 0, NULL);
    PL.writes += pool_nw;
    pool_nw = 0;
    // Superseded entries remain owned while their earlier writes are still buffered in pool_w. Release only
    // after Vulkan has consumed that batch; a later recorded scene retains its separate exact-instance captures.
    uint32_t owners = PL.publication_updates;
    PL.publication_updates = 0;
    for (int i = 0; i < PL.nsets; i++) if (owners & (1u << i))
        vk_texture_publication_commit_updates(PL.publication[i]);
}

static void pool_write_to(VkDescriptorSet set, uint32_t binding, uint32_t id, VkImageView view, VkSampler samp) {
    if (pool_nw == POOL_WBATCH) pool_flush();
    if (binding < VK_POOL_KINDS) {
        // Acquire the incoming exact image before publishing its descriptor or dropping the old set hold.
        // Earlier recorded draws own independent captures even when this set changes again before submission.
        int owner = -1;
        for (int i = 0; i < PL.nsets; i++) if (PL.sets[i] == set) { owner = i; break; }
        if (owner < 0) rt_fatal("vk: descriptor write has no texture-pool owner");
        if (!PL.publication[owner])
            PL.publication[owner] = vk_texture_publication_create_indexed(VK_POOL_KINDS * VK_POOL_TEX);
        uint32_t entry = binding * VK_POOL_TEX + id;
        VkImage image = PL.image[entry];
        PoolAliasMember *member = graphics_pool_restore ? pool_alias_member(graphics_pool_restore->aliases, id) : NULL;
        VkTextureAliasRead *alias = member && image && member->image.image == image ? member->read : NULL;
        if (!alias) alias = vk_texture_publication_alias_locked(PL.publication[PL.cur], entry, image);
        if (!alias) alias = vk_texture_publication_alias_locked(pool_transfer_images, entry, image);
        vk_texture_publication_update(PL.publication[owner], entry, image);
        if (alias && !vk_texture_publication_retain_alias_locked(PL.publication[owner], entry, image, alias))
            rt_fatal("vk: reconstructed pool descriptor has no owner");
        PL.publication_updates |= 1u << owner;
    }
    pool_ii[pool_nw] = (VkDescriptorImageInfo){samp, view, VK_IMAGE_LAYOUT_GENERAL};
    pool_w[pool_nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
                                             .dstBinding = binding, .dstArrayElement = id, .descriptorCount = 1,
                                             .descriptorType = view ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER,
                                             .pImageInfo = &pool_ii[pool_nw]};
    pool_nw++;
}

// An entry whose wanted value PL.view / PL.samp already hold: into the current set, and into the log for the others
// (the first fill goes into every set).
static void pool_write(uint32_t binding, uint32_t id, VkImageView view, VkSampler samp) {
    if (PL.all) {
        for (int i = 0; i < PL.nsets; i++) pool_write_to(PL.sets[i], binding, id, view, samp);
        return;
    }
    pool_write_to(PL.set, binding, id, view, samp);
    uint32_t e = binding * VK_POOL_TEX + id;
    PL.last[e] = PL.logn;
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

// Writes entry e (binding * VK_POOL_TEX + id) of set as PL.view / PL.samp hold it now.
static void pool_entry_to(VkDescriptorSet set, uint32_t e) {
    uint32_t binding = e / VK_POOL_TEX, id = e % VK_POOL_TEX;
    if (binding < VK_POOL_KINDS) {
        VkImageView v = PL.view[(size_t)binding * VK_POOL_TEX + id];
        if (v) pool_write_to(set, binding, id, v, VK_NULL_HANDLE);
    } else if (id < VK_POOL_SAMP && PL.samp[id]) {
        pool_write_to(set, binding, id, VK_NULL_HANDLE, PL.samp[id]);
    }
}

// A submission's first pool use: the next set of the ring, once the GPU is done with it. 1 when it switched; *from is
// the log position the set holds writes up to (pool_catch_up brings it level once pool_sync has refreshed the entries:
// a view written into a set must be alive, and the refresh is what replaces the views of destroyed textures).
static int pool_current(void);
static volatile uint64_t pool_takes;   // sets taken (vk_pool_takes): counted once the take's pool_sync is done

static int pool_can_stay(const VkExec *ex) {
    return !PL.set_rebuild[PL.cur] && PL.cur_fence == ex->fence && (!PL.sealed || pool_current());
}

static int pool_next_set(const VkExec *ex) {
    for (int n = 1; n <= PL.nsets; n++) {
        int i = (PL.cur + n) % PL.nsets;
        if (PL.set_prepare_refs[i]) continue;
        if (PL.set_fence[i] != ex->fence ||
            (PL.nsets == 1 && !PL.registration_bound && !PL.set_prefix_complete[i])) return i;
    }
    return -1;
}

static int pool_take_set(VkExec *ex, uint64_t *from) {
    // a sealed set stays bound while it is current: reading it is what the pending part does too
    const GraphicsPoolRestore *request = graphics_pool_restore;
    int i;
    if (request) {
        i = request->target_set;
        // The required path already selected a quiescent set under the same lock before any scope or table
        // mutation. An external registration event cannot divert it into a different ring occupant here.
        if (i == PL.cur && PL.cur_fence == ex->fence && !PL.set_rebuild[i]) return 0;
    } else {
        if (pool_can_stay(ex)) return 0;
        i = pool_next_set(ex);
    }
    if (i < 0) rt_fatal("vk: one submission exceeds the bindless registration publication capacity");
    if (!request && PL.nsets > 1) {
        const GfxBackend *b = gfx_backend();
        if (b->fence_done() < PL.set_fence[i]) PL.waits++, b->fence_wait(PL.set_fence[i], UINT64_MAX);
    }
    *from = PL.set_synced[i];
    PL.cur = i, PL.set = PL.sets[i], PL.cur_fence = ex->fence, PL.set_fence[i] = ex->fence, PL.sealed = 0;
    PL.set_prefix_complete[i] = 0;
    PL.registration_bound = 0;
    return PL.nsets > 1 || PL.set_rebuild[i];
}

int vk_exec_pool_split(uint64_t fence) {
    if (PL.cur_fence != fence || PL.sealed) return 1;   // no part of this submission has the current set unsealed
    // pool_take_set moves to the next set of the ring: it must not be bound by this submission's earlier parts too
    if (PL.nsets < 2) return 0;
    int next = (PL.cur + 1) % PL.nsets;
    if (PL.set_fence[next] == fence || PL.set_prepare_refs[next]) return 0;
    PL.sealed = 1;
    return 1;
}

// Only the replay owner changes continuation horizons, after joining recording workers.
int vk_exec_pool_registration_needs_prefix(uint64_t fence) {
    if (PL.cur_fence != fence || !PL.registration_bound ||
        (PL.registration_pool == vk_exec_texture_pool() &&
         PL.registration_publication == vk_texture_registration_publication())) return 0;
    for (int i = 0; i < PL.nsets; i++)
        if (PL.set_fence[i] != fence) return 0;
    return 1;
}

// The owner's successful native prefix completion covers every earlier recording through this fence so far.
// Keep the manifest and image owners: the remaining guest scene still has its original final fence.
static void pool_release_completed_set(int index) {
    PL.set_fence[index] = 0;
    PL.set_prefix_complete[index] = 0;
    if (PL.cur == index) {
        PL.cur_fence = 0;
        PL.sealed = PL.registration_bound = 0;
        __atomic_store_n(&pool_ready_generation, 0, __ATOMIC_RELEASE);
    }
}

void vk_exec_pool_registration_prefix_complete(uint64_t fence) {
    for (int i = 0; i < PL.nsets; i++) if (PL.set_fence[i] == fence) {
        if (PL.set_prepare_refs[i]) PL.set_prefix_complete[i] = 1;
        else pool_release_completed_set(i);
    }
}

uint64_t vk_pool_takes(void) { return __atomic_load_n(&pool_takes, __ATOMIC_ACQUIRE); }

// The current set gets the entries written into other sets in [from, to) of the log, as PL.view / PL.samp hold them now.
static uint64_t pool_memo_hits;   // pool_fill: slots that shared another slot's lookup (defined with pool_memo below)
static uint64_t pool_memo_same;   // of those, slots whose entries held the shared views already

static void pool_catch_up(uint64_t from, uint64_t to) {
    VkDescriptorSet set = PL.set;
    if (PL.set_rebuild[PL.cur] || to - from > POOL_LOG) {   // the log has wrapped since: every entry
        PL.rewrites++;
        for (uint32_t e = 0; e < VK_POOL_KINDS * VK_POOL_TEX + VK_POOL_SAMP; e++) pool_entry_to(set, e);
    } else {
        // each entry once, at its newest write: an entry written again later (also by this submission's own sync,
        // which wrote it into this set already) is skipped at the older positions
        PL.catchup += to - from;
        for (uint64_t q = from; q < to; q++) {
            uint32_t e = PL.log[q % POOL_LOG];
            if (PL.last[e] == q) pool_entry_to(set, e), PL.written++;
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

static void pool_sample_availability(uint32_t id, uint8_t missing) {
    if (missing && !PL.registration_gone[id]) PL.registration_gone_count++;
    if (!missing && PL.registration_gone[id]) PL.registration_gone_count--;
    PL.registration_gone[id] = missing;
}

// Used only by the native probe after its fence. Drop the optional activity selection while leaving the
// committed native set and its indexed physical owner intact, so ordinary residency can be evicted.
VkImage vk_exec_pool_probe_member(uint32_t kind, uint32_t logical, int release_activity) {
    if (kind >= VK_POOL_KINDS || logical >= VK_POOL_TEX) return VK_NULL_HANDLE;
    plat_mutex_lock(&pool_mt);
    VkImage image = VK_NULL_HANDLE;
    if (PL.ready && PL.publication[PL.cur] && !PL.set_rebuild[PL.cur] &&
        !PL.wanted_reconcile && PL.set_synced[PL.cur] == PL.logn && !PL.publication_updates) {
        image = PL.image[(size_t)kind * VK_POOL_TEX + logical];
        if (image && release_activity) {
            vk_texture_lock();
            pool_hold(logical, 0);
            vk_texture_unlock();
        }
    }
    plat_mutex_unlock(&pool_mt);
    return image;
}

static uint64_t pool_probe_exact_dispatches;
uint64_t vk_exec_pool_probe_generation(uint64_t *exact_dispatches) {
    plat_mutex_lock(&pool_mt);
    uint64_t generation = PL.completed_generation;
    plat_mutex_unlock(&pool_mt);
    *exact_dispatches = __atomic_load_n(&pool_probe_exact_dispatches, __ATOMIC_RELAXED);
    return generation;
}

static int pool_need_restore(uint32_t id, uint32_t mask) {
    GraphicsPoolRestore *request = graphics_pool_restore;
    uint32_t kinds = request ? pool_request_kinds(request,id) & mask : 0;
    if (!kinds) return 0;
    VkTextureRestoreShape shape;
    if (!vk_texture_sample_restore_plan_locked((int)id, &shape, NULL)) return 0;
    uint32_t compatible = 0;
    for (uint32_t k = 0; k < VK_POOL_KINDS; k++) if (kinds >> k & 1) {
        ViewKey key;
        if (texture_view_key(&shape.image, &shape.view, shape.has_view, pool_kind_type(k), 0, &key)) compatible |= 1u << k;
    }
    if (!compatible) return 0;
    uint8_t missing = POOL_SOURCE_RESTORE;
    if (!request->restore) {
        request->restore = vk_texture_sample_restore_capture_locked((int)id);
        request->logical = id;
        request->restored_kinds = compatible;
        if (!request->restore) missing = POOL_SOURCE_REFUSED;
    }
    // This unbound table remains incomplete. Queue the specific member on the existing refill frontier.
    // Do not call the optional preparation path on a member now owned by the staged restore.
    pool_sample_availability(id, missing);
    pool_member_invalidate(id);
    for (uint32_t k = 0; k < VK_POOL_KINDS; k++) if (mask >> k & 1) {
        int dummy = dummy_index(res_view_type(pool_kind_type(k)), 0);
        pool_set_image(k, id, VK_NULL_HANDLE, Z.img[dummy].view);
    }
    return 1;
}

static uint32_t pool_required_previous_kinds(uint32_t id, uint32_t offered) {
    const GraphicsPoolRestore *request = graphics_pool_restore;
    const PoolSlot *slot = &PL.ps[id];
    if (!request || !slot->selected.canonical) return 0;
    // The completed publication is synchronized at this same pool and registration horizon. Previously
    // installed ordinary kinds are known members even if their finite source proof now needs renewal.
    const TextureImagePublication *issued = pool_transfer_images ? pool_transfer_images : pool_member_installed_images();
    if (!issued) return 0;
    uint32_t kinds = pool_request_kinds(request,id) & offered & slot->selected_kinds;
    uint32_t known = 0;
    for (uint32_t k = 0; k < VK_POOL_KINDS; k++) if (kinds >> k & 1) {
        uint32_t descriptor = k * VK_POOL_TEX + id;
        if (vk_texture_publication_contains_image_locked(issued, descriptor, PL.image[descriptor]))
            known |= 1u << k;
    }
    return known;
}

static int pool_fill(VkExec *ex, uint32_t id, uint32_t mask, uint64_t tok) {
    int status = tok ? vk_texture_registration_expected_locked((int)id, NULL) : VK_TEXTURE_REGISTRATION_ABSENT;
    int historical = tok && status != VK_TEXTURE_REGISTRATION_CURRENT;
    if (tok && !historical && pool_transfer_images) {
        mask &= ~pool_transfer_selected_kinds(id, mask);
        if (!mask) return 1;
    }
    if (tok && !historical && pool_need_restore(id, mask)) return 0;
    uint32_t previously_issued = tok && !historical ? pool_required_previous_kinds(id, mask) : 0;
    pool_sample_availability(id, status == VK_TEXTURE_REGISTRATION_GONE ? POOL_MISSING_HISTORY : 0);
    if (!tok || historical) pool_association_detach(id);
    pool_member_invalidate(id); // Replaced images/views must obtain a receipt for their new exact association.
    vk_texture_create_deferred_locked();
    PoolSlot *ps = &PL.ps[id];
    ps->selected_kinds &= ~mask;
    if (!tok || historical) {
        ps->selected = (VkTextureReadKey){0};
        ps->selected_kinds = 0;
    }
    int native = pool_native_slot((int)id);
    uint64_t kh = 0;
    if (tok && !historical) {
        uint32_t reg = (uint32_t)(tok >> 32);
        if (ps->kreg != reg || !ps->kh) ps->kh = vk_texture_slot_khash_locked(native), ps->kreg = reg;
        kh = ps->kh;
    }
    uint32_t ag = (uint32_t)tok;
    uint64_t authority = rc_registry_authority_epoch(rc_registry_runtime());
    typeof(pool_memo[0]) *m = kh ? &pool_memo[(kh >> 20) % POOL_MEMO] : NULL;
    // A different descriptor/image association cannot be reused regardless of its source proof. Reject that
    // cheap identity mismatch before asking the source adapter to revalidate an unrelated memo entry.
    int memo_current=authority && m && m->authority==authority && m->kh==kh && m->agen==ag &&
        m->egen==vk_texture_entry_gen() && (m->mask&mask)==mask;
    if (memo_current) for (uint32_t k = 0; k < VK_POOL_KINDS; k++) if (mask >> k & 1) {
        VkImage image = m->image[k];
        if (image ? !vk_texture_binding_current_locked(native, image) : previously_issued >> k & 1) {
            memo_current = 0;
            break;
        }
    }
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
            pool_set_image((uint32_t)k, id, m->image[k], m->view[k]);
        }
        ps->fmask = ps->stamp == m->stamp ? ps->fmask | mask : mask;
        ps->stamp = m->stamp;
        return 1;
    }
    VkTextureSample current_sample = {0};
    for (int k = 0; k < VK_POOL_KINDS; k++) {
        if (!(mask >> k & 1)) continue;
        GfxShaderRes r = {0};
        r.type = pool_kind_type(k);
        VkDescriptorImageInfo ii;
        VkImage img;
        VkTextureReadKey selected;
        tex_info_full_sample(ex, &r, tok ? id | 1ull << 63 : 0, 0, 1, &ii, &img, 0, &selected, &current_sample);
        if (selected.refused || (!img && (previously_issued >> k & 1)))
            pool_sample_availability(id, POOL_SOURCE_REFUSED);
        if (selected.registration) {
            if (ps->selected.registration != selected.registration || ps->selected.native_slot != selected.native_slot ||
                ps->selected.canonical != selected.canonical) ps->selected_kinds = 0;
            ps->selected = selected;
            ps->selected_kinds |= 1u << k;
        }
        pool_set_image((uint32_t)k, id, img, ii.imageView);
    }
    int ok = !vk_texture_create_deferred_locked();
    uint32_t ent = 0;
    int got = !tok || historical ? 0 : vk_texture_pool_note_locked(native, &ent);
    if (tok) pool_unres(id, historical || got);
    pool_hold(id, tok && !historical ? ent : 0);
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

static void pool_sync(VkExec *ex);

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
void vk_exec_texture_publications_reclaim(uint64_t incoming_fence) {
    if (!__atomic_exchange_n(&pool_reclaim_requested, 0, __ATOMIC_ACQ_REL)) return;
    uint64_t completed = vk_sync_fence_done();
    int again = 0, changed = 0;
    plat_mutex_lock(&pool_mt);
    for (int i = 0; i < PL.nsets; i++) {
        if (!PL.publication[i] || !vk_texture_publication_has_retired(PL.publication[i])) continue;
        if (PL.set_prepare_refs[i] || PL.set_fence[i] > completed || PL.set_fence[i] >= incoming_fence) {
            again = 1;
            continue;
        }
        TextureImagePublication *old = PL.publication[i];
        PL.publication[i] = NULL;
        PL.set_rebuild[i] = 1;
        changed = 1; pool_reclaim_sets++;
        vk_texture_publication_release(old);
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

static VkDescriptorSet pool_sync_draw_resolve(VkExec *ex) {
    RWT_REGION(work_resolve, RWT_REGION_POOL_RESOLVE);
    RWD_STAGE(work_pool_ready, RWT_STAGE_POOL_READY);
    DrawCtx *cx = ex->dc ? ex->dc : dc;
    if (!vk_exec_shared()) { RWD_CALL(RWT_STAGE_POOL_REFRESH, pool_sync(ex)); return PL.set; }
    uint64_t scope = vk_texture_registration_scope_token();
    if (!vk_exec_in_chunk() || scope != __atomic_load_n(&PL.registration_scope, __ATOMIC_ACQUIRE) ||
        ex->tex_pool != __atomic_load_n(&PL.registration_pool, __ATOMIC_ACQUIRE)) {
        RWT_REGION_CALL(RWT_REGION_POOL_LOCK, RWD_CALL(RWT_STAGE_POOL_LOCK, plat_mutex_lock(&pool_mt)));
        RWD_CALL(RWT_STAGE_POOL_REFRESH, pool_sync(ex));
        VkDescriptorSet set = PL.set;
        plat_mutex_unlock(&pool_mt);
        return set;
    }
    VkExecPoolView *view = vk_exec_pool_view();
    VkExecPoolView *local = vk_exec_pool_local_view();
    uint32_t kinds = __atomic_load_n(&vk_pool_kinds_used, __ATOMIC_ACQUIRE);
    VkDescriptorSet set;
    uint64_t generation = vk_exec_pool_generation();
    if (vk_pool_view_get(local, ex->fence, kinds, generation, &set) && generation == vk_exec_pool_generation()) {
        cx->pool_stats.local++;
        return set;
    }
    if ((vk_pool_view_get(view, ex->fence, kinds, generation, &set) && generation == vk_exec_pool_generation()) ||
        RWT_REGION_CALL(RWT_REGION_POOL_WAIT, RWD_CALL(RWT_STAGE_POOL_WAIT, vk_exec_pool_wait(ex->fence, kinds, &set)))) {
        cx->pool_stats.group++;
        return set;
    }
    RWT_REGION_CALL(RWT_REGION_POOL_LOCK, RWD_CALL(RWT_STAGE_POOL_LOCK, plat_mutex_lock(&pool_mt)));
    if (!vk_pool_view_get(view, ex->fence, kinds, vk_exec_pool_generation(), &set)) {
        // Another group may have completed a newer eligible snapshot. Reuse that completion instead of causing
        // each draw to refresh again merely because this group's immutable publication is older.
        if (!vk_exec_pool_generation() || PL.cur_fence != ex->fence || !PL.ready || (PL.kinds & kinds) != kinds) {
            cx->pool_stats.prepared++;
            RWD_CALL(RWT_STAGE_POOL_REFRESH, pool_sync(ex));
        } else cx->pool_stats.adopted++;
        set = PL.set;
        vk_pool_view_publish(view, set, PL.cur_fence, PL.completed_generation, PL.kinds, pool_retry.count);
        vk_pool_view_reset(local);   // only this chunk reads its local view
        vk_pool_view_publish(local, set, PL.cur_fence, PL.completed_generation, PL.kinds, pool_retry.count);
    }
    plat_mutex_unlock(&pool_mt);
    return set;
}


// Capture the exact immutable descriptor publication, including entries not observed by shader instrumentation.
// The short pool lock protects the publication pointer while the scene obtains independent lifetime captures.
static VkDescriptorSet pool_sync_draw(VkExec *ex) {
    VkDescriptorSet set = pool_sync_draw_resolve(ex);
    if (vk_texture_deferred()) return VK_NULL_HANDLE;
    int locked = vk_exec_shared();
    RWT_REGION(work_use, RWT_REGION_POOL_USE);
    if (locked) RWT_REGION_CALL(RWT_REGION_POOL_LOCK, plat_mutex_lock(&pool_mt));
    for (int i = 0; i < PL.nsets; i++) if (PL.sets[i] == set) {
        if (PL.set_registration_gone[i]) {
            int missing = (int)PL.set_registration_gone[i];
            int source_refused = PL.set_registration_missing[i] == POOL_SOURCE_REFUSED;
            if (locked) plat_mutex_unlock(&pool_mt);
            if (source_refused) {
                vk_texture_lock();
                int waiting = vk_texture_sample_wait_gpa_locked(ex, missing - 1);
                vk_texture_unlock();
                if (!waiting) vk_exec_sample_source_refused(ex, -missing);
            }
            else vk_exec_registration_gone(ex, -missing);
            return VK_NULL_HANDLE;
        }
        if (!PL.publication[i]) rt_fatal("vk: bindless set has no image publication");
        vk_texture_publication_use(PL.publication[i]);
        if (PL.set == set) PL.registration_bound = 1;
        break;
    }
    if (locked) plat_mutex_unlock(&pool_mt);
    return set;
}

// A parallel group already receives the unsealed set at its start. If the pending writes, ring cursor and
// resource versions all match the completed update, publishing it again requires no new update or version.
static int pool_group_set_current(uint64_t fence) {
    if (PL.sealed || PL.cur_fence != fence || !PL.set || pool_nw || pool_retry.count ||
        PL.set_synced[PL.cur] != PL.logn || PL.publication_exhausted) return 0;
    uint64_t generation = vk_exec_pool_generation();
    return generation && generation < UINT64_MAX && generation == PL.completed_generation && pool_current();
}

uint32_t vk_exec_draw_group_begin(VkExec *ex, VkExecPoolView *pool) {
    fixed_require();
    if (!__atomic_load_n(&LIM.ubo_max, __ATOMIC_ACQUIRE)) limits_init();
    if (pool_on()) {
        int lk = vk_exec_shared();   // earlier groups may still record (NX2NAVI_REPLAY_PIPE)
        if (lk) RWT_REGION_CALL(RWT_REGION_POOL_LOCK, plat_mutex_lock(&pool_mt));
        if (PL.cur_fence == ex->fence && !PL.sealed && !PL.finite_reconcile) {
            // Existing aggregate work only; finite publications carry their own actual member grants.
            if (!lk && pool_group_set_current(ex->fence)) {
                DrawCtx *cx = ex->dc ? ex->dc : dc;
                cx->pool_stats.group_current++;
            } else pool_sync(ex);
            vk_pool_view_publish(pool, PL.set, PL.cur_fence, PL.completed_generation, PL.kinds, pool_retry.count);
        }
        if (lk) plat_mutex_unlock(&pool_mt);
    }
    return UPD.fence == ex->fence ? UPD.n : 0;
}

static void pool_sync(VkExec *ex) {
    RWT_REGION(work_sync, RWT_REGION_POOL_SYNC);
    uint64_t published = vk_exec_pool_generation();
    __atomic_store_n(&pool_ready_generation, 0, __ATOMIC_RELEASE);
    if (!PL.layout) vk_pool_set_layout();
    uint64_t scope = vk_texture_registration_scope_token();
    int changed_pool = ex->tex_pool != PL.registration_pool;
    int outgoing_index = PL.cur;
    const TextureImagePublication *outgoing_images = PL.ready && !changed_pool &&
        PL.registration_publication == vk_texture_registration_publication() ? pool_member_installed_images() : NULL;
    if (!PL.marks_owner_valid) {
        PL.marks_owner = ex->tex_pool;
        PL.marks_owner_valid = 1;
    } else if (PL.marks_owner != ex->tex_pool) {
        // One shared shader mark buffer cannot attribute logical slot numbers to two different pool owners.
        PL.marks_mixed = 1;
    }
    if (changed_pool) {
        PL.wanted_reconcile = 1;
        __atomic_store_n(&PL.registration_pool, ex->tex_pool, __ATOMIC_RELEASE);
    }
    PL.registration_limit = ex->tex_pool_count;
    PL.registration_target = vk_texture_registration_publication();
    PL.registration_refresh = (scope || PL.registration_scope) &&
                              PL.registration_target != PL.registration_publication;
    if (PL.cur_fence == ex->fence && PL.set_prepare_refs[PL.cur]) PL.sealed = 1;
    if (PL.registration_refresh || changed_pool) {
        if (PL.registration_bound && PL.cur_fence == ex->fence) PL.sealed = 1;
    }
    __atomic_store_n(&PL.registration_scope, scope, __ATOMIC_RELEASE);
    uint64_t from = 0, pre = PL.logn;
    int took = PL.cur_fence != ex->fence;
    int switched = RWT_REGION_CALL(RWT_REGION_POOL_TAKE, pool_take_set(ex, &from));   // every submission its own set, before the shortcut
    if (PL.sealed) {
        // pool_take_set leaves a set sealed only for the same fence when pool_current proves it unchanged. No
        // descriptor write or ownership change occurred, so its immutable group publication remains valid.
        // Keep the zero/take ordering: readers cannot accept a view while the current-state check is in progress.
        if (published && published < UINT64_MAX && published == PL.completed_generation && !PL.publication_exhausted)
            __atomic_store_n(&pool_ready_generation, published, __ATOMIC_RELEASE);
        else pool_sync_complete();
        return;
    }
    uint64_t t0 = kern_now_ns(), f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (f != PL.frame) PL.frame = f, PL.frame_ns = 0;
    if (switched && outgoing_index != PL.cur && (PL.set_rebuild[PL.cur] || from != pre))
        pool_transfer_images = outgoing_images;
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
    pool_transfer_images = NULL;
    PL.set_synced[PL.cur] = PL.logn;
    PL.registration_publication = PL.registration_target;
    PL.set_registration_gone[PL.cur] = 0;
    PL.set_registration_missing[PL.cur] = 0;
    if (PL.registration_gone_count)
        for (uint32_t id = 0; id < (uint32_t)PL.registration_live; id++) if (PL.registration_gone[id]) {
            PL.set_registration_gone[PL.cur] = id + 1;
            PL.set_registration_missing[PL.cur] = PL.registration_gone[id];
            break;
        }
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
    if (t && pool_keep_selected(id, used)) {
        pool_defer[id] = 0;
        vk_pool_retry_remove(&pool_retry, id);
        return 1;
    }
    int diagnostic=(rt_trace&RT_TRACE_PERF)!=0,after_skip=diagnostic && pool_diag_skipped((int)id,used);
    if(diagnostic){pool_diag.attempts++;pool_diag.skip_attempts+=(uint64_t)after_skip;}
    uint32_t mark = (uint32_t)PL.frame + 1;
    if (!vk_pool_retry_attempt(&pool_retry, id)) return 0;   // this sync already left the slot pending
    if (spent && pool_defer[id] == mark && (!t || !pool_required_previous_kinds(id, used))) {
        // The optional frame budget cannot hide an exact staged member from a required draw.
        if (t && graphics_pool_restore) pool_need_restore(id, used);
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
    PL.ps[id].selected = (VkTextureReadKey){0};
    PL.ps[id].selected_kinds = 0;
    for(uint32_t k=0;k<VK_POOL_KINDS;k++)if(kinds>>k&1)pool_set_image(k,id,a->image[k],a->view[k]);
    pool_hold(id,0); // The group owns this selector association; each descriptor set still owns its exact images.
    pool_unres(id,1);pool_defer[id]=0;vk_pool_retry_remove(&pool_retry,id);
    PL.tok[id]=vk_texture_slot_token((int)id);PL.ps[id].stamp=0;PL.ps[id].fmask=0;
    pool_association_slot[id].registration=(uint32_t)(PL.tok[id]>>32);
    pool_association_slot[id].installed=a->version;
    memset(&pool_member[id],0,sizeof pool_member[id]);pool_member_schedule(id);
    pool_association_installed++;
}
static int pool_association_install_existing(uint32_t id,uint32_t kinds) {
    if (PL.registration_scope || !vk_texture_pool_primary(PL.registration_pool)) return 0;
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
    if (PL.registration_scope || !vk_texture_pool_primary(PL.registration_pool)) return 0;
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

static void pool_dirty_slot(int native, void *arg) {   // vk_texture_dirty_slots_locked: a slot whose token may have changed
    PoolDirty *d = arg;
    int id = vk_texture_pool_logical_locked(PL.registration_pool, native);
    PL.n_visit++;
    if (id < 0 || id >= d->n) return;
    if (pool_keep_selected((uint32_t)id, d->used)) {
        pool_defer[id] = 0;
        vk_pool_retry_remove(&pool_retry, (uint32_t)id);
        return;
    }
    if(pool_association_install_existing((uint32_t)id,d->used))return;
    uint64_t t = pool_slot_token(id);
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
    return !PL.registration_refresh && PL.registration_scope==vk_texture_registration_scope_token() &&
           PL.registration_publication==vk_texture_registration_publication() &&
           PL.registration_pool==vk_exec_texture_pool() &&
           !PL.wanted_reconcile && !PL.set_rebuild[PL.cur] && PL.publication[PL.cur] && pool_order_current() && authority && authority == PL.authority && PL.ready && !PL.retry && __atomic_load_n(&vk_pool_kinds_used, __ATOMIC_RELAXED) == PL.kinds &&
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
    VkSlotGroup *group = vk_texture_group_locked(g);
    if (vk_texture_pool_logical_locked(PL.registration_pool, group->head) < 0) return;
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

static void pool_reconcile_wanted(VkExec *ex, uint32_t used, int n, int spent) {
    // A discarded manifest covers the entire table, including currently inactive kinds and old high slots.
    // Replace those entries with stand-ins without consulting sources; only currently reachable slots consume
    // the normal creation budget. A failed source becomes an explicit retry, never an old unowned raw view.
    pool_reclaim_sweeps++;
    vk_texture_create_budget_locked(spent ? 0 : pool_create_budget());
    for (uint32_t id = 0; id < VK_POOL_TEX; id++) {
        uint32_t inactive = id < (uint32_t)n ? 0xffffu & ~used : 0xffffu;
        if (inactive) pool_fill(ex, id, inactive, 0);
        if (id >= (uint32_t)n) {
            PL.tok[id] = 0; pool_defer[id] = 0;
            vk_pool_retry_remove(&pool_retry, id);
            continue;
        }
        uint64_t token = pool_slot_token((int)id);
        if (pool_fill(ex, id, used, token) && !vk_texture_deferred()) {
            PL.tok[id] = token; pool_defer[id] = 0;
            vk_pool_retry_remove(&pool_retry, id);
        } else {
            pool_defer[id] = (uint32_t)PL.frame + 1;
            vk_pool_retry_add(&pool_retry, id);
        }
    }
    vk_texture_create_budget_locked(-1);
    PL.dirty_pos = vk_texture_dirty_pos_locked();
    vk_texture_groups_unstamp_locked();
    PL.wanted_reconcile = 0;
}

static void pool_registration_slot(int id, void *arg) {
    PoolDirty *d = arg;
    if (id < 0 || id >= d->n) return;
    pool_association_detach((uint32_t)id);
    pool_defer[id] = 0;
    uint64_t token = pool_slot_token(id);
    if (pool_refill(d->ex, (uint32_t)id, d->used, token, d->spent)) PL.tok[id] = token;
}

static void pool_refresh_registration(VkExec *ex, uint32_t used, int n, int spent) {
    if (!PL.registration_refresh || PL.wanted_reconcile) return;
    PoolDirty dirty = {ex, used, n, 0, spent};
    vk_texture_create_budget_locked(spent ? 0 : pool_create_budget());
    if (!vk_texture_registration_changes_locked(PL.registration_pool, PL.registration_publication, PL.registration_target,
                                                pool_registration_slot, &dirty))
        PL.wanted_reconcile = 1; // History loss must rebuild from the selected horizon.
    vk_texture_create_budget_locked(-1);
}

static void pool_sync_selected_entries(VkExec *ex, const VkExecPoolIndices *indices, uint32_t used, int count,
                                       int spent) {
    vk_texture_create_budget_locked(spent ? 0 : pool_create_budget());
    for (uint32_t i = 0; i < indices->count; ++i) {
        uint32_t id = indices->entries[i].slot, kinds = indices->entries[i].kinds & used;
        if (id >= VK_POOL_TEX || !kinds) continue;
        uint64_t token = id < (uint32_t)count ? pool_slot_token((int)id) : 0;
        if (!PL.wanted_reconcile && token && pool_keep_selected(id, kinds)) continue;
        if (pool_refill(ex, id, kinds, token, spent)) PL.tok[id] = token;
    }
    vk_texture_create_budget_locked(-1);
    // The physical set may still hold old unselected members. Until the next whole-kind consumer
    // performs its own actual update, no aggregate order or ready-group publication may use the set.
    PL.finite_reconcile = 1;
    PL.wanted_reconcile = 0;
}

static void pool_sync_entries(VkExec *ex) {
    RWT_REGION(work_entries, RWT_REGION_POOL_ENTRIES);
    if((rt_trace&RT_TRACE_PERF) && !++pool_diag_sync) {
        memset(pool_diag_groups,0,sizeof pool_diag_groups);pool_diag_sync=1;
    }
    const VkExecPoolIndices *indices = graphics_pool_restore ? graphics_pool_restore->indices : NULL;
    if (!indices && PL.finite_reconcile) {
        PL.wanted_reconcile = 1;
        PL.finite_reconcile = 0;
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
    if (!PL.registration_refresh && !PL.wanted_reconcile && !authority_changed && !order_changed && PL.ready && !PL.retry && used == PL.kinds && gen == PL.gen && ep == PL.epoch && sg == PL.sgen) return;
    int spent = pool_create_ns() && PL.frame_ns >= pool_create_ns();   // this frame creates nothing more
    if (!graphics_pool_restore && !PL.registration_refresh && !PL.wanted_reconcile && !authority_changed && !order_changed && spent && PL.ready && used == PL.kinds && gen == PL.gen && ep == PL.epoch && sg == PL.sgen) return;
    RWT_REGION_CALL(RWT_REGION_TEXTURE_LOCK, vk_texture_lock());
    vk_texture_pool_ctx(1);   // these lookups are the pool's own: a texture evicted by disuse keeps its stand-in
    vk_pool_retry_begin(&pool_retry);
    uint32_t fresh = used & ~PL.kinds;
    int n = pool_visible_slots();
    if (n < PL.registration_live) PL.wanted_reconcile = 1;
    PL.registration_live = n;
    if (!PL.ready) {   // every entry a stand-in first: partially bound arrays are still read out of range by guests
        PL.all = 1;
        for (uint32_t id = 0; id < VK_POOL_TEX; id++) pool_fill(ex, id, 0xffffu, 0);
        for (uint32_t id = 0; id < VK_POOL_SAMP; id++) PL.samp[id] = Z.samp, pool_write(VK_POOL_KINDS, id, VK_NULL_HANDLE, Z.samp);
        pool_flush();
        PL.all = 0;
        PL.ready = 1, PL.sgen = 0;
    }
    if (indices) {
        pool_sync_selected_entries(ex, indices, used, n, spent);
        goto update_samplers;
    }
    pool_refresh_registration(ex, used, n, spent);
    int retry = 0;   // slots whose texture the creation budget left: filled again by the next sync
    if (PL.wanted_reconcile) {
        pool_reconcile_wanted(ex, used, n, spent);
    } else if (fresh || gen != PL.gen || ep != PL.epoch || PL.retry) {
        vk_texture_create_budget_locked(spent ? 0 : pool_create_budget());
        PL.n_frame_stops += (uint64_t)spent;
        // Service old unfinished refills before new dirty discoveries can consume the creation budget. The token
        // is read again, so a reused slot never carries its previous registration into the new pool snapshot.
        uint32_t pending = pool_retry.count;
        DrawCtx *cx = ex->dc ? ex->dc : dc;
        for (uint32_t i = 0; i < pending && pool_retry.count; i++) {
            uint32_t id = vk_pool_retry_rotate(&pool_retry);
            if (id >= (uint32_t)n) { vk_pool_retry_remove(&pool_retry, id); continue; }
            uint64_t t = pool_slot_token((int)id);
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
        int grp = !PL.registration_scope && vk_texture_pool_primary(PL.registration_pool) && pool_group();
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
                uint64_t t = PL.unres_on[id] ? pool_slot_token(id) : 0;
                int r = t && t == PL.tok[id] ? vk_texture_slot_retry_locked(pool_native_slot(id)) : -1;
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
            uint64_t t = pool_slot_token(id);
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
            } else if (t && newep && !pool_keep_selected((uint32_t)id, used)) {
                PL.n_fresh++;
                vk_texture_current_registration_locked(id, NULL, NULL);   // the submit's freshness check
            }
        }
        if (!walked) {
            PL.n_slots += (uint64_t)n, PL.n_full++, PL.full_ns += kern_now_ns() - tw;
            vk_texture_groups_unstamp_locked();   // the walk over every slot refilled members one by one
        }
        vk_texture_create_budget_locked(-1);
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
                uint64_t token=pool_slot_token(id);PL.n_visit++;PL.n_refill++;pool_member_refills++;
                if(pool_refill(ex,id,used,token,spent))PL.tok[id]=token;
            }
            pool_slot_binding_receipt(id,used,NULL);
            pool_member_schedule(id);
        }
    }
    retry = (int)pool_retry.count;
    PL.retry = retry != 0;   // all unfinished slots, including ones not changed in the current dirty-log window
    int backlog = pool_load_backlog();
    if (!pool_loading && backlog > 0 && retry >= backlog) {
        pool_load_made = (uint64_t)retry, pool_load_frame0 = PL.frame;
        __atomic_store_n(&pool_loading, 1, __ATOMIC_RELEASE);
    } else if (pool_loading && retry < POOL_LOAD_END) {
        __atomic_store_n(&pool_loading, 0, __ATOMIC_RELEASE);
        rt_log("vk: texture pool: an area load of about %llu textures was made in %llu frames (NX2NAVI_POOL_LOAD_BACKLOG)",
               (unsigned long long)pool_load_made, (unsigned long long)(PL.frame - pool_load_frame0 + 1));
    }
update_samplers:
    if (sg != PL.sgen) {
        int ns = vk_sampler_slot_count_locked();
        for (int id = 0; id < VK_POOL_SAMP; id++) {
            VkSampler s = id < ns ? vk_sampler_by_id_locked(id) : VK_NULL_HANDLE;
            if (!s) s = Z.samp;
            if (s != PL.samp[id]) PL.samp[id] = s, pool_write(VK_POOL_KINDS, (uint32_t)id, VK_NULL_HANDLE, s);
        }
    }
    pool_flush();
    vk_texture_pool_ctx(0);
    vk_texture_unlock();
    PL.kinds = used, PL.gen = gen, PL.epoch = ep, PL.sgen = sg, PL.authority = authority;
    PL.registration_refresh = 0;
}

// ---- depth twins: colour images under a compare sampler in a compute shader
// NX2navi's compute passes sample an R32_SFLOAT texture through a shadow sampler. Maxwell compares any single-channel
// float or unorm texel; Vulkan only formats with SAMPLED_IMAGE_DEPTH_COMPARISON (VUID-vkCmdDispatch-None-06479), which
// AMD's drivers do not give R32_SFLOAT, so the result there is undefined. Such an image gets a depth twin of the same
// size and bits (R32_SFLOAT -> D32_SFLOAT, R16_UNORM -> D16_UNORM), copied through a buffer right before each dispatch
// that samples it (a dispatch is outside any render pass), and the dispatch samples the twin. Draws keep the colour
// image: a copy cannot go inside their pass.
// NX2NAVI_DEPTH_TWIN=0: off.
static int twin_probe_force;
static uint64_t twin_probe_copies;

void vk_exec_draw_probe_force_compare(void) { twin_probe_force = 1; }
uint64_t vk_exec_draw_probe_compare_copies(void) { return twin_probe_copies; }

int vk_exec_draw_probe_typed_storage_ready(void) {
    vk_texture_lock();
    int ready = storage_dummy(DV_2D, 11) != VK_NULL_HANDLE;
    vk_texture_unlock();
    return ready;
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
    return compares[i] && !twin_probe_force ? VK_FORMAT_UNDEFINED : df;
}

typedef struct TwinImage {
    unsigned refs;
    VkImage image;
    VmaAllocation allocation;
    VkImageView view;
} TwinImage;
typedef struct TwinTransfer {
    unsigned refs;
    VkBuffer buffer;
    VmaAllocation allocation;
    VkDeviceSize capacity;
} TwinTransfer;
typedef struct {
    VkImage source;
    VkFormat format;
    VkImageViewType view_type;
    uint32_t base_level, levels, base_layer, layers, width, height;
} TwinKey;
typedef struct TwinUse {
    struct TwinUse *next;
    TwinImage *image;
    TwinTransfer *transfer;
    VkTexturePresentSource *source;
} TwinUse;
typedef struct TwinBinding {
    struct TwinBinding *next;
    VkDescriptorImageInfo *descriptor;
    VkTextureReadKey source_key;
    int logical, historical;
} TwinBinding;
typedef struct TwinPlanItem {
    struct TwinPlanItem *next;
    TwinKey key;
    TwinBinding *bindings;
    VkTexImage source;
    TwinUse *use;
    int created;
} TwinPlanItem;
typedef struct {
    TwinPlanItem *items;
    TwinTransfer *transfer;
    VkDeviceSize bytes;
    int created_transfer, logical;
    uint64_t registration;
    const char *phase;
    VkResult result;
    RcVmaDependency dependency;
} TwinPlan;

#define TWINS 8
static struct { TwinKey key; TwinImage *image; } twins[TWINS];
static unsigned twin_next;
static TwinTransfer *twin_transfer;

// These references belong either to the cache, a preparation receipt, or an actual recording's completion owner.
static TwinImage *twin_image_retain(TwinImage *image) {
    if (image) __atomic_fetch_add(&image->refs, 1, __ATOMIC_RELAXED);
    return image;
}

static void twin_image_release(TwinImage *image) {
    if (!image || __atomic_sub_fetch(&image->refs, 1, __ATOMIC_ACQ_REL)) return;
    VkCtx *c = vk_ctx();
    if (image->view) vkDestroyImageView(c->device, image->view, NULL);
    if (image->allocation) resource_core_vma_destroy_image(c->vma, image->image, image->allocation);
    free(image);
}

static TwinTransfer *twin_transfer_retain(TwinTransfer *buffer) {
    if (buffer) __atomic_fetch_add(&buffer->refs, 1, __ATOMIC_RELAXED);
    return buffer;
}

static void twin_transfer_release(TwinTransfer *buffer) {
    if (!buffer || __atomic_sub_fetch(&buffer->refs, 1, __ATOMIC_ACQ_REL)) return;
    if (buffer->allocation) resource_core_vma_destroy_buffer(vk_ctx()->vma, buffer->buffer, buffer->allocation);
    free(buffer);
}

static void twin_use_release(TwinUse *use) {
    while (use) {
        TwinUse *next = use->next;
        vk_texture_present_release(use->source);
        twin_image_release(use->image);
        twin_transfer_release(use->transfer);
        free(use);
        use = next;
    }
}

static void twin_plan_release(TwinPlan *plan) {
    if (!plan) return;
    TwinPlanItem *item = plan->items;
    while (item) {
        TwinPlanItem *next = item->next;
        for (TwinBinding *binding = item->bindings; binding;) {
            TwinBinding *later = binding->next;
            free(binding);
            binding = later;
        }
        twin_use_release(item->use);
        free(item);
        item = next;
    }
    twin_transfer_release(plan->transfer);
    free(plan);
}

static VkImageCreateInfo twin_image_create_info(const TwinKey *key) {
    return (VkImageCreateInfo){.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = key->format, .extent = {key->width, key->height, 1},
        .mipLevels = key->levels, .arrayLayers = key->layers, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
}

static VkResult twin_image_materialize(VkCtx *c, const TwinKey *key, const VkImageCreateInfo *info,
                                       const VmaAllocationCreateInfo *placement, RcVmaRequest *request, TwinImage **out) {
    TwinImage *image = calloc(1, sizeof *image);
    if (!image) return VK_ERROR_OUT_OF_HOST_MEMORY;
    image->refs = 1;
    VkResult result = resource_core_vma_create_image(request, c->vma, info, placement,
        &image->image, &image->allocation, NULL, NULL);
    if (result == VK_SUCCESS && (!image->image || !image->allocation)) result = VK_ERROR_INITIALIZATION_FAILED;
    if (result == VK_SUCCESS) {
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = image->image, .viewType = key->view_type, .format = key->format,
            .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, key->levels, 0, key->layers}};
        result = vkCreateImageView(c->device, &vi, NULL, &image->view);
        if (result == VK_SUCCESS && !image->view) result = VK_ERROR_INITIALIZATION_FAILED;
    }
    if (result == VK_SUCCESS) *out = image;
    else twin_image_release(image);
    return result;
}

static VkResult twin_transfer_materialize(VkCtx *c, const VkBufferCreateInfo *info,
                                          const VmaAllocationCreateInfo *placement, RcVmaRequest *request,
                                          TwinTransfer **out) {
    TwinTransfer *buffer = calloc(1, sizeof *buffer);
    if (!buffer) return VK_ERROR_OUT_OF_HOST_MEMORY;
    buffer->refs = 1;
    buffer->capacity = info->size;
    VkResult result = resource_core_vma_create_buffer(request, c->vma, info, placement,
        &buffer->buffer, &buffer->allocation, NULL, NULL);
    if (result == VK_SUCCESS && (!buffer->buffer || !buffer->allocation)) result = VK_ERROR_INITIALIZATION_FAILED;
    if (result == VK_SUCCESS) *out = buffer;
    else twin_transfer_release(buffer);
    return result;
}

typedef struct {
    TwinPlanItem *item;
    VkImageCreateInfo info;
    VmaAllocationCreateInfo placement;
} TwinImagePlacement;

static VkResult twin_plan_materialize(VkCtx *c, TwinPlan *plan) {
    const VmaAllocationCreateInfo device = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT};
    RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = 1};
    RcAdmissionVector peak = {{0}}, part;
    VkDeviceSize capacity = 64u << 10;
    while (capacity < plan->bytes) capacity *= 2;
    VkBufferCreateInfo buffer_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = capacity, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo buffer_placement;
    TwinImagePlacement images[MAX_DESC];
    unsigned n_images = 0;
    plan->dependency = (RcVmaDependency){0};
    if (!plan->transfer) {
        VkResult result = resource_core_vma_buffer_peak(&request, &buffer_info, &device, &buffer_placement, &part);
        if (result != VK_SUCCESS) return result;
        if (!fixed_peak_add(&peak, &part)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    for (TwinPlanItem *item = plan->items; item; item = item->next) {
        if (item->use->image) continue;
        if (n_images >= MAX_DESC) return VK_ERROR_TOO_MANY_OBJECTS;
        TwinImagePlacement *material = &images[n_images++];
        *material = (TwinImagePlacement){.item = item, .info = twin_image_create_info(&item->key)};
        VkImageFormatProperties support;
        const VkImageCreateInfo *image = &material->info;
        VkFormatProperties3 features = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
        VkFormatProperties2 properties = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &features};
        vkGetPhysicalDeviceFormatProperties2(c->phys, image->format, &properties);
        if (!(features.optimalTilingFeatures & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT))
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        VkResult result = vkGetPhysicalDeviceImageFormatProperties(c->phys, image->format, image->imageType,
            image->tiling, image->usage, image->flags, &support);
        if (result != VK_SUCCESS) return result;
        if (support.maxMipLevels < image->mipLevels || support.maxArrayLayers < image->arrayLayers ||
            support.maxExtent.width < image->extent.width || support.maxExtent.height < image->extent.height)
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        result = resource_core_vma_image_peak(&request, image, &device, &material->placement, &part);
        if (result != VK_SUCCESS) return result;
        if (!fixed_peak_add(&peak, &part)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    if (plan->transfer && !n_images) return VK_SUCCESS;

    resource_core_budget_readiness(1, &plan->dependency.before);
    plan->dependency.selected = 1;
    plan->dependency.peak = peak;
    RcBudgetTicket reservation = {0};
    RcAdmissionStatus admitted = resource_core_budget_reserve(request.producer, 1, &peak, &reservation);
    if (admitted == RC_ADMISSION_REFUSED || admitted == RC_ADMISSION_NO_RECORDS) return VK_NOT_READY;
    if (admitted != RC_ADMISSION_OK) return VK_ERROR_FEATURE_NOT_PRESENT;
    RcVmaDependency failed_placement = {0};
    request.peak_ticket = &reservation;
    request.dependency = &failed_placement;
    VkResult result = VK_SUCCESS;
    if (!plan->transfer) {
        result = twin_transfer_materialize(c, &buffer_info, &buffer_placement, &request, &plan->transfer);
        plan->created_transfer = result == VK_SUCCESS;
    }
    for (unsigned i = 0; i < n_images && result == VK_SUCCESS; i++) {
        TwinImagePlacement *material = &images[i];
        TwinPlanItem *item = material->item;
        result = twin_image_materialize(c, &item->key, &material->info,
            &material->placement, &request, &item->use->image);
        item->created = result == VK_SUCCESS;
    }
    if (result != VK_SUCCESS) plan->dependency.owner_full = failed_placement.owner_full;
    if (resource_core_budget_cancel(&reservation) != RC_ADMISSION_OK)
        rt_fatal("vk: depth compare stand-in lost its allocation reservation");
    if (result != VK_SUCCESS) {
        if (plan->created_transfer) {
            twin_transfer_release(plan->transfer);
            plan->transfer = NULL;
            plan->created_transfer = 0;
        }
        for (unsigned i = 0; i < n_images; i++) {
            TwinPlanItem *item = images[i].item;
            if (!item->created) continue;
            twin_image_release(item->use->image);
            item->use->image = NULL;
            item->created = 0;
        }
    }
    return result;
}

static int twin_plan_parked(void *opaque) {
    TwinPlan *plan = opaque;
    VkCtx *c = vk_ctx();
    plan->result = c ? twin_plan_materialize(c, plan) : VK_ERROR_INITIALIZATION_FAILED;
    return 1;
}

static VkResult twin_plan_prepare(VkExec *ex, TwinPlan *plan) {
    uint64_t observed_prior = 0;
    for (;;) {
        VkSyncProgressResult progress = vk_exec_graphics_progress_prepare(ex, twin_plan_parked, plan);
        if (progress == VK_SYNC_PROGRESS_UNAVAILABLE) return VK_NOT_READY;
        if (progress != VK_SYNC_PROGRESS_COMPLETE) return VK_ERROR_DEVICE_LOST;
        if (plan->result == VK_SUCCESS) return VK_SUCCESS;
        progress = vk_exec_texture_capacity(ex, &plan->dependency, plan->result, NULL, NULL, &observed_prior);
        if (progress != VK_SYNC_PROGRESS_COMPLETE)
            return progress == VK_SYNC_PROGRESS_STOPPED ? VK_ERROR_DEVICE_LOST : plan->result;
    }
}

static uint32_t twin_level_size(uint32_t extent, uint32_t level) {
    return level >= 32 || !(extent >>= level) ? 1 : extent;
}

static int twin_key_equal(const TwinKey *a, const TwinKey *b) {
    return a->source == b->source && a->format == b->format && a->view_type == b->view_type &&
        a->base_level == b->base_level && a->levels == b->levels && a->base_layer == b->base_layer &&
        a->layers == b->layers && a->width == b->width && a->height == b->height;
}

static void twins_release(VkCtx *c) {
    (void)c;
    for (int i = 0; i < TWINS; i++) twin_image_release(twins[i].image);
    memset(twins, 0, sizeof twins);
    twin_next = 0;
    twin_transfer_release(twin_transfer);
    twin_transfer = NULL;
}

typedef struct {
    VkMemSpanCapture *capture;
    VkMemSpan selected;
    int owned;
} TwinIndirectReceipt;

static _Thread_local TwinIndirectReceipt *twin_indirect;

static void twin_indirect_end(TwinIndirectReceipt *receipt) {
    if (twin_indirect == receipt) twin_indirect = NULL;
    if (receipt->owned) vk_mem_span_capture_release(&receipt->capture);
}

static _Thread_local TwinPlan **twin_capture;

static void twin_capture_view(const VkTexImage *source, const view_t *view, int has_view, uint64_t handle,
    const GfxShaderRes *resource, VkTextureReadKey receipt, int historical, VkDescriptorImageInfo *descriptor) {
    if (!twin_capture || !(resource->type & 0x400) || resource->separate) return;
    VkImageViewType type = res_view_type(resource->type);
    if (type != VK_IMAGE_VIEW_TYPE_2D && type != VK_IMAGE_VIEW_TYPE_2D_ARRAY) return;
    VkFormat format = twin_format(source);
    if (!format) return;
    if (!*twin_capture) {
        *twin_capture = calloc(1, sizeof **twin_capture);
        if (!*twin_capture) rt_fatal("vk: compare source receipt allocation failed");
        (*twin_capture)->registration = vk_texture_registration_publication();
        (*twin_capture)->phase = "source capture";
    }
    TwinPlan *plan = *twin_capture;
    if (plan->result != VK_SUCCESS) return;
    int logical = NVN_HANDLE_TEX(handle);
    ViewKey native;
    if (!texture_view_key(source, view, has_view, resource->type, 0, &native) ||
        native.image != source->image || native.aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        !(source->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        plan->result = VK_ERROR_FORMAT_NOT_SUPPORTED;
        plan->logical = logical;
        return;
    }
    TwinKey key = {.source = source->image, .format = format, .view_type = type,
        .base_level = native.level0, .levels = native.levels, .base_layer = native.layer0, .layers = native.layers,
        .width = twin_level_size(source->width, native.level0), .height = twin_level_size(source->height, native.level0)};
    const uint64_t limit = 64u << 20, bpp = format == VK_FORMAT_D32_SFLOAT ? 4 : 2;
    const uint64_t plane = (uint64_t)key.width * key.height;
    if (!key.layers || !key.levels || plane > limit / bpp / key.layers) {
        plan->result = VK_ERROR_FORMAT_NOT_SUPPORTED;
        plan->logical = logical;
        return;
    }
    TwinPlanItem *item = plan->items;
    while (item && !twin_key_equal(&item->key, &key)) item = item->next;
    if (!item) {
        item = calloc(1, sizeof *item);
        TwinUse *use = calloc(1, sizeof *use);
        if (!item || !use) rt_fatal("vk: compare source capture allocation failed");
        *item = (TwinPlanItem){.next = plan->items, .key = key, .source = *source, .use = use};
        plan->items = item;
        use->source = vk_texture_present_retain_image(source, source->image);
        if (!use->source) {
            plan->result = VK_ERROR_INITIALIZATION_FAILED;
            plan->logical = logical;
            return;
        }
        for (int i = 0; i < TWINS; i++)
            if (twins[i].image && twin_key_equal(&twins[i].key, &key)) {
                use->image = twin_image_retain(twins[i].image);
                break;
            }
    }
    TwinBinding *binding = malloc(sizeof *binding);
    if (!binding) rt_fatal("vk: compare binding capture allocation failed");
    *binding = (TwinBinding){.next = item->bindings, .descriptor = descriptor, .source_key = receipt,
        .logical = logical, .historical = historical};
    item->bindings = binding;
    VkDeviceSize bytes = plane * bpp * key.layers;
    if (bytes > plan->bytes) plan->bytes = bytes;
}

static int twin_sources_current_locked(const TwinPlan *plan) {
    if (vk_texture_registration_publication() != plan->registration) return 0;
    for (const TwinPlanItem *item = plan->items; item; item = item->next)
        for (const TwinBinding *binding = item->bindings; binding; binding = binding->next) {
            VkImage current = VK_NULL_HANDLE;
            int registration = vk_texture_registration_expected_locked(binding->logical, &current);
            if (binding->historical) {
                if (registration != VK_TEXTURE_REGISTRATION_EXACT || current != item->key.source) return 0;
            } else if (registration != VK_TEXTURE_REGISTRATION_CURRENT ||
                       !vk_texture_resolved_receipt_locked(binding->source_key, item->key.source, NULL)) return 0;
        }
    return 1;
}

static void twin_copy_barrier(VkCommandBuffer cb, VkPipelineStageFlags2 src, VkAccessFlags2 src_access,
    VkPipelineStageFlags2 dst, VkAccessFlags2 dst_access) {
    VkMemoryBarrier2 memory = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = src, .srcAccessMask = src_access, .dstStageMask = dst, .dstAccessMask = dst_access};
    VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1, .pMemoryBarriers = &memory};
    vkCmdPipelineBarrier2(cb, &dependency);
}

static void twin_record_copies(VkExec *ex, const TwinPlanItem *item, const TwinTransfer *transfer) {
    const TwinKey *key = &item->key;
    VkImage twin = item->use->image->image;
    VkImageMemoryBarrier2 prepare = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = twin, .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, key->levels, 0, key->layers}};
    VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &prepare};
    vkCmdPipelineBarrier2(ex->cb, &dependency);
    for (uint32_t level = 0; level < key->levels; level++) {
        const VkExtent3D extent = {twin_level_size(key->width, level), twin_level_size(key->height, level), 1};
        const VkBufferImageCopy from = {
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, key->base_level + level, key->base_layer, key->layers},
            .imageExtent = extent};
        const VkBufferImageCopy into = {
            .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, level, 0, key->layers}, .imageExtent = extent};
        twin_copy_barrier(ex->cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
        vkCmdCopyImageToBuffer(ex->cb, key->source, VK_IMAGE_LAYOUT_GENERAL, transfer->buffer, 1, &from);
        twin_copy_barrier(ex->cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        vkCmdCopyBufferToImage(ex->cb, transfer->buffer, twin, VK_IMAGE_LAYOUT_GENERAL, 1, &into);
        ex->recorded += 4;
    }
    twin_copy_barrier(ex->cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    ex->recorded += 2;
    if (twin_probe_force) {
        twin_probe_copies++;
        rt_log("probe-vkexec: copied retained source VkImage %#llx format %d to depth VkImage %#llx format %d",
               (unsigned long long)(uintptr_t)key->source, item->source.format,
               (unsigned long long)(uintptr_t)twin, key->format);
    }
    vk_gpu_gap_note(VK_GAP_TWIN, (uint64_t)key->width * key->height);
}

static int twin_plan_record(VkExec *ex, TwinPlan *plan) {
    if (!plan) return 1;
    if (plan->result != VK_SUCCESS) goto unavailable;
    if (twin_transfer && twin_transfer->capacity >= plan->bytes)
        plan->transfer = twin_transfer_retain(twin_transfer);
    int missing = !plan->transfer;
    for (TwinPlanItem *item = plan->items; item; item = item->next) missing |= !item->use->image;
    if (missing) {
        plan->phase = "native placement";
        plan->result = twin_plan_prepare(ex, plan);
        if (plan->result != VK_SUCCESS) goto unavailable;
    }
    if (twin_indirect && (!twin_indirect->capture ||
        !vk_mem_span_capture_current(twin_indirect->capture, &twin_indirect->selected))) {
        plan->phase = "retained indirect span";
        plan->result = VK_ERROR_INITIALIZATION_FAILED;
        goto unavailable;
    }
    vk_texture_lock();
    int current = twin_sources_current_locked(plan);
    vk_texture_unlock();
    if (!current) {
        plan->phase = "same-position source receipt";
        plan->result = VK_ERROR_INITIALIZATION_FAILED;
        goto unavailable;
    }
    if (plan->created_transfer) {
        TwinTransfer *old = twin_transfer;
        twin_transfer = twin_transfer_retain(plan->transfer);
        if (old) resource_core_vma_retire(old->allocation);
        twin_transfer_release(old);
    }
    CbRes *owner = cb_res(ex);
    for (TwinPlanItem *item = plan->items; item; item = item->next) {
        TwinUse *use = item->use;
        if (item->created) {
            unsigned slot = twin_next++ % TWINS;
            TwinImage *old = twins[slot].image;
            twins[slot].key = item->key;
            twins[slot].image = twin_image_retain(use->image);
            if (old) resource_core_vma_retire(old->allocation);
            twin_image_release(old);
        }
        twin_record_copies(ex, item, plan->transfer);
        for (TwinBinding *binding = item->bindings; binding; binding = binding->next) {
            binding->descriptor->imageView = use->image->view;
            binding->descriptor->imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        }
        use->transfer = twin_transfer_retain(plan->transfer);
        use->next = owner->compare_uses;
        owner->compare_uses = use;
        item->use = NULL;
    }
    return 1;
unavailable:
    if (vk_sync_stopping() || vk_device_is_lost())
        vk_exec_cancel_temporal_preparation();
    else {
        int logical = plan->items && plan->items->bindings ? plan->items->bindings->logical : plan->logical;
        rt_log("vk: required depth compare prerequisite unavailable at texture slot %d during %s (VkResult %d)",
               logical, plan->phase, plan->result);
        vk_texture_lock();
        vk_exec_sample_source_refused(ex, logical);
        vk_texture_unlock();
    }
    return 0;
}

static int twin_may_bind(const VkPipeInfo *info) {
    for (uint32_t i = 0; i < info->n_bindings; i++) {
        const VkPipeBinding *binding = &info->bindings[i];
        if (binding->kind != GFX_RES_TEX || binding->type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) continue;
        if (twin_compare_resource(binding->res)) return 1;
    }
    return 0;
}

static void twin_bind_cleanup(TwinPlan **plan) {
    twin_capture = NULL;
    twin_plan_release(*plan);
}

// The image descriptor of slot h; in a dispatch, a compare-sampled colour image the driver cannot compare is swapped
// for its depth twin; in a pass larger than it, the scene's light target, once DLSS scaled it this frame, for DLSS's
// output (vk_dlaa.c).
static EffectImageCapture *effect_image_capture(const GfxShaderRes *r,uint64_t h) {
    if (storage_phase_current) {
        const StoragePhaseUse *phase = &storage_phase_current->phases[storage_phase_index];
        for (uint32_t i = phase->first; i < phase->end; ++i) {
            EffectImageCapture *capture = &storage_phase_current->bindings.images[i];
            if (capture->resource == r && capture->handle == h) {
                capture->phase_seen = 1;
                return capture;
            }
        }
        return NULL;
    }
    EffectDeclaration *d=effect_current;
    for(uint32_t i=0;d && i<d->image_count;i++)
        if(d->images[i].resource==r && d->images[i].handle==h)return &d->images[i];
    return NULL;
}
static void tex_info(VkExec *ex, const GfxShaderRes *r, uint64_t h, int storage, int separate, VkDescriptorImageInfo *out,
                     VkImage *img_out, VkTextureReadKey *chosen) {
    if (chosen) *chosen = (VkTextureReadKey){0};
    if (storage && (r->flags & 4)) for (uint32_t i=0;i<ex->dc->n_storage_images;i++) {
        const BindingImageSelection *selected=&ex->dc->storage_images[i];
        if(selected->resource==r && selected->handle==h) {
            *out=selected->descriptor;if(img_out)*img_out=selected->image;return;
        }
    }
    EffectImageCapture *captured = effect_image_capture(r,h);
    if (captured && captured->sampled == !storage) {
        *out = captured->descriptor;
        if (img_out) *img_out = captured->image.image;
        return;
    }
    VkImage selected = VK_NULL_HANDLE;
    tex_info_full(ex, r, h, storage, separate, out, &selected, 1, chosen);
    if (img_out) *img_out = selected;
    if (vk_exec_recording_failed()) return;
    if (h && !storage && vk_dlaa_swap_img && vk_dlaa_swap_active(ex) &&
        vk_texture_current_registration_locked(NVN_HANDLE_TEX(h), NULL, NULL) == vk_dlaa_swap_img)
        {
            vk_dlaa_swap_use(ex);
            out->imageView = vk_dlaa_swap_view, out->imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            if (chosen) *chosen = (VkTextureReadKey){0};
            if (img_out) *img_out = vk_dlaa_swap_output;
        }
}

// A reusable command-selection builder. Native packet ownership and actual recording batches take exact forks
// before the next command clears it. Backend/SDK-only images keep their existing provider lifetime; the ordinary
// material manifest never treats an unrelated source image as their physical owner.
static void binding_manifest_begin(VkExec *ex) {
    if (ex->dc->bind_manifest) vk_texture_publication_clear(ex->dc->bind_manifest);
}
static void binding_manifest_select(VkExec *ex, uint32_t entry, VkImage image) {
    if (!ex->dc->bind_manifest) ex->dc->bind_manifest = vk_texture_publication_create_indexed(MAX_DESC);
    vk_texture_publication_update(ex->dc->bind_manifest, entry, image);
}
static void binding_manifest_publish(VkExec *ex) {
    if (vk_texture_deferred()) rt_fatal("vk: publishing an incomplete binding manifest");
    CbRes *owner = cb_res(ex);
    if (!owner->images) owner->images = vk_texture_publication_create(NULL, 0, NULL);
    vk_texture_publication_capture(owner->images, ex->dc->bind_manifest);
    if (ex->dc->bind_manifest) {
        vk_texture_publication_clear(ex->dc->bind_manifest);
        vk_texture_publication_commit_updates(ex->dc->bind_manifest);
    }
}
static void binding_manifest_cancel(VkExec *ex) {
    if (!ex->dc->bind_manifest) return;
    vk_texture_publication_clear(ex->dc->bind_manifest);
    vk_texture_publication_commit_updates(ex->dc->bind_manifest);
}

static int graphics_pool_bind(VkExec *ex, const VkPipeInfo *info, VkDescriptorSet *out);

static int binding_manifest_prepare_pool(VkExec *ex, const VkPipeInfo *info, VkDescriptorSet *out) {
    if (graphics_pool_bind(ex, info, out)) {
        if (*out) return 1;
        binding_manifest_cancel(ex);
        return 0;
    }
    int saved_flat3d = flat3d_pool_consuming;
    flat3d_pool_consuming = ex->dc->flat3d_pool_ready;
    *out = pool_sync_draw(ex);
    flat3d_pool_consuming = saved_flat3d;
    if (vk_texture_deferred() || vk_exec_recording_failed()) {
        binding_manifest_cancel(ex);
        return 0;
    }
    if (!*out) rt_fatal("vk: bindless draw has no native descriptor set");
    return 1;
}

static VkDescriptorSet alloc_set(VkExec *ex, VkDescriptorSetLayout layout) {
    RWD_STAGE(work_descriptor_refill, RWT_STAGE_DESC_REFILL);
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

static VkDescriptorBufferInfo support_descriptor(VkExec *ex) {
    float in[3];
    support_in(ex, in);
    VkExecBufferScratchReceipt *receipt = buffer_scratch_recording(ex);
    VkDescriptorBufferInfo view;
    uint8_t *bytes = buffer_scratch_view(receipt, GRAPHICS_PAYLOAD_SUPPORT, &view);
    if (bytes) {
        if (!receipt->support_ready) {
            support_fill(bytes, in[0], in[1], in[2]);
            memcpy(receipt->support_input, in, sizeof in);
            receipt->support_ready = 1;
        } else if (memcmp(receipt->support_input, in, sizeof in)) {
            vk_exec_required_graphics_unavailable(ex, receipt->opcode, "prepared compute support inputs changed");
        }
        buffer_scratch_expose(ex, receipt);
        return view;
    }
    VkExecGraphicsScratch *grant = graphics_payload_bound;
    if (grant) {
        VkDescriptorBufferInfo view;
        uint8_t *bytes = graphics_payload_view(grant, GRAPHICS_PAYLOAD_SUPPORT, &view);
        if (!bytes) rt_fatal("vk: selected graphics layout has no support scratch span");
        if (!grant->support_ready) {
            support_fill(bytes, in[0], in[1], in[2]);
            memcpy(grant->support_input, in, sizeof in);
            grant->support_ready = 1;
        }
        grant->exposed = 1;
        return view;
    }

    DrawCtx *cx = ex->dc;
    if (!cx->B.sup_valid || memcmp(in, cx->B.sup_in, sizeof in)) {
        uint8_t tmp[SUPPORT_BYTES];
        support_fill(tmp, in[0], in[1], in[2]);
        memcpy(cx->B.sup_in, in, sizeof in);
        if (!cx->B.sup_valid || memcmp(tmp, cx->B.support, SUPPORT_BYTES)) {
            memcpy(scratch(ex, SUPPORT_BYTES, &cx->B.sup_buf, &cx->B.sup_off), tmp, SUPPORT_BYTES);
            memcpy(cx->B.support, tmp, SUPPORT_BYTES);
            cx->B.sup_valid = 1;
        }
    }
    return (VkDescriptorBufferInfo){cx->B.sup_buf, cx->B.sup_off, SUPPORT_BYTES};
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
        if (slot >= 3 && slot - 3 < 18) return 0; // Live bindings require an operation-position lease.
        return 1;   // slot 1: the program's constants (pb_globals); others: the zero buffer
    }
    if (b->kind == GFX_RES_SSBO) {
        if ((r->flags & 1) || r->ptr || r->cbuf_slot >= VK_GPA_CB_SLOT) return 0;   // the table, the mesh fallback's buffers
        int ubo, slot = ssbo_slot(r, st, &ubo);
        if (slot < 0 || slot >= 16 || ubo) return 0;
        const p_bind_buf *p = &ex->ssbo[st][slot];
        key[0] = p->addr, key[1] = p->size;
        return 1;
    }
    return 0;
}

static int pb_take(const VkExec *ex, const VkPipeBinding *b, uint32_t j, uint32_t k, VkDescSlot *o) {
    DrawCtx *const cx = ex->dc;
    cx->pb_key_ok = 0;
    if (!cx->pb_e || j >= PB_DESC || !pb_key(ex, b, k, cx->pb_key_cur)) return 0;
    cx->pb_key_ok = 1;
    if (pb_mode != 2 && cx->pb_e->ok[j] && !memcmp(cx->pb_e->in[j], cx->pb_key_cur, sizeof cx->pb_key_cur)) {
        const PbCount *c = &cx->pb_e->cnt[j];
        *o = cx->pb_e->d[j];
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
static int prepare_storage_images(VkExec *ex, const VkPipeInfo *info) {
    int locked = 0;
    DrawCtx *cx = ex->dc;
    cx->n_storage_writes = 0;
    cx->n_storage_images = 0;
    for (uint32_t i = 0; i < info->n_bindings; i++) {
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
            uint32_t selected=0;
            for(;selected<cx->n_storage_images;selected++)
                if(cx->storage_images[selected].resource==r && cx->storage_images[selected].handle==h)break;
            if(selected<cx->n_storage_images)continue;
            if(selected==MAX_DESC)rt_fatal("vk: too many writable image selections");
            BindingImageSelection *choice=&cx->storage_images[cx->n_storage_images++];
            *choice=(BindingImageSelection){.resource=r,.handle=h};
            EffectImageCapture *captured=effect_image_capture(r,h);
            if(captured) {
                choice->descriptor=captured->descriptor;choice->image=captured->image.image;
                binding_manifest_select(ex,selected,choice->image);
                if(!captured->image.image || !captured->descriptor.imageView)continue;
                if (captured->write_target) {
                    vk_texture_write_target_bound(captured->write_target);
                    continue;
                }
                if (storage_phase_current && captured->pinned.pin) continue;
                if (!locked) vk_texture_lock(), locked = 1;
                if (captured->pinned.pin) vk_texture_pinned_write_prepare(&captured->pinned);
                else vk_texture_image_write_prepare_locked(&captured->image, captured->size);
                uint32_t j=0;for(;j<cx->n_storage_writes && cx->storage_writes[j].image!=captured->image.image;j++){}
                if(j==cx->n_storage_writes) {
                    if(j==MAX_DESC)rt_fatal("vk: too many captured storage images");
                    cx->storage_writes[j].image=captured->image.image;cx->storage_writes[j].addr=captured->image.addr;
                    cx->storage_writes[j].pinned=captured->pinned.pin?&captured->pinned:NULL;
                    cx->n_storage_writes++;
                }
                continue;
            }
            if (!locked) vk_texture_lock(), locked = 1;
            view_t v;
            int hv;
            int logical = NVN_HANDLE_TEX(h);
            int historical = vk_texture_registration_expected_locked(logical, NULL);
            if (historical == VK_TEXTURE_REGISTRATION_GONE || historical == VK_TEXTURE_REGISTRATION_EXACT) {
                vk_exec_registration_gone(ex, logical);
                goto done;
            }
            const VkTexImage *img = vk_texture_current_registration_locked(logical, &v, &hv);
            if (img && img->skip && r->exact)
                img = vk_texture_exact_by_id_locked(registered_slot_locked(NVN_HANDLE_TEX(h)), &v, &hv);
            if (img) img = vk_texture_writable_locked(img);
            if (vk_texture_deferred()) goto done;
            VkImageView view=img?get_view(ex,img,&v,hv,r->type,1):VK_NULL_HANDLE;
            choice->image=view?img->image:VK_NULL_HANDLE;
            VkImageView selected_view = view ? view :
                storage_dummy(dummy_index(res_view_type(r->type), (r->type & 0x200) != 0), r->format);
            if (!selected_view) {
                vk_exec_required_graphics_unavailable(ex, 0, "typed storage stand-in is unavailable");
                goto done;
            }
            choice->descriptor = (VkDescriptorImageInfo){VK_NULL_HANDLE, selected_view, VK_IMAGE_LAYOUT_GENERAL};
            binding_manifest_select(ex,selected,choice->image);
            if (!view) continue;
            uint32_t j = 0;
            for (; j < cx->n_storage_writes && cx->storage_writes[j].image != img->image; j++) {}
            if (j != cx->n_storage_writes) continue;
            if (j == MAX_DESC) rt_fatal("vk: too many writable storage images in one command");
            cx->storage_writes[j].image = img->image;
            cx->storage_writes[j].addr = img->addr;
            cx->storage_writes[j].pinned = NULL;
            cx->n_storage_writes++;
        }
    }
done:
    if (locked) vk_texture_unlock();
    int ready = !vk_texture_deferred() && !vk_exec_recording_failed();
    if (!ready) cx->n_storage_writes = cx->n_storage_images = 0;
    return ready;
}

// Run immediately after the Vulkan draw/dispatch is recorded. Preparation can fail or be retried, so it must not
// claim GPU writes. Value tickets cannot accidentally mark a replacement texture after a pool was retired.
static void storage_images_written(VkExec *ex) {
    resource_effects_emitted();
    commit_recorded_writes(ex);
    vk_dlaa_hud_target_report(ex);
    vk_exec_targets_written(ex);
    vk_dlaa_hud_target_report(NULL);
    vk_dlaa_hud_draw_emitted(ex);
    DrawCtx *cx = ex->dc;
    uint32_t n = cx->n_storage_writes;
    cx->n_storage_writes = 0;
    for (uint32_t i = 0; i < n; i++) {
        const VkPinnedTextureWrite *pinned = cx->storage_writes[i].pinned;
        vk_dlaa_hud_write(pinned ? pinned->image : cx->storage_writes[i].image);
        if (pinned) {
            vk_texture_pinned_write_recorded(pinned);
        } else {
            resource_image_written((uint64_t)(uintptr_t)cx->storage_writes[i].image, cx->storage_writes[i].addr);
            vk_texture_storage_written(cx->storage_writes[i].image, cx->storage_writes[i].addr);
        }
    }
    EffectDeclaration *d = effect_current;
    for (uint32_t i = 0; d && i < d->image_count; ++i) {
        const EffectImageCapture *capture = &d->images[i];
        if (!capture->written && capture->pinned.pin && capture->descriptor.imageView)
            vk_texture_pinned_write_use(&capture->pinned);
    }
}

// Writes the pipeline's sets from the bound state: set 0, and set 1 with independent layouts. Each is pushed into the
// command buffer, or allocated, written and bound. Prepared packets can retain allocated sets through interleaved
// pipelines and command buffers in one submission. Graphics and compute track bound sets independently; unchanged
// pushes and set binds are omitted only while their pipeline layout and bind-point state remain valid.
// The descriptors go into one packed array d, a VkDescSlot per descriptor in binding order, which a set's update
// template reads directly (VkPipeInfo.tpl); write structs are filled only when a set has no template.
static void bind_resources(VkExec *ex, const VkPipeInfo *info) {
    if (vk_exec_recording_failed()) return;
    VkExecBufferScratchReceipt *buffer_scratch = buffer_scratch_recording(ex);
    if (buffer_scratch && buffer_scratch->info != info) {
        vk_exec_required_graphics_unavailable(ex, buffer_scratch->opcode, "prepared compute buffer layout changed");
        return;
    }
    int compare = twin_dispatch && twin_may_bind(info);
    TwinPlan *twins_to_prepare __attribute__((cleanup(twin_bind_cleanup))) = NULL;
    if (compare) twin_capture = &twins_to_prepare;
    VkExecGraphicsScratch *prior_payload __attribute__((cleanup(graphics_payload_bind_restore))) = graphics_payload_bound;
    VkExecGraphicsScratch *payload = graphics_payload_current;
    graphics_payload_bound = NULL;
    int payload_point = info->bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS ? 0 :
                        info->bind_point == VK_PIPELINE_BIND_POINT_COMPUTE ? ex->dc->mfb_stage : -1;
    if (payload && payload_point == payload->stage_override &&
        (info->bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS || payload_point > 0) &&
        payload->owner->fence == ex->fence && payload->ordinal == ex->resource_op) {
        if (payload->info != info) {
            vk_exec_required_graphics_unavailable(ex, payload->opcode, "prepared graphics descriptor layout changed");
            return;
        }
        if (payload->support_ready) {
            float in[3];
            support_in(ex, in);
            if (memcmp(in, payload->support_input, sizeof in)) {
                vk_exec_required_graphics_unavailable(ex, payload->opcode, "prepared graphics support inputs changed");
                return;
            }
        }
        graphics_payload_bound = payload;
    }
    RWT_CHAIN(work_bind,RWT_REGION_DRAW_BIND);
    RWT_STAGE(work_descriptors, RWT_STAGE_DESCRIPTORS);
    DrawCtx *const cx = ex->dc;
    uint64_t prep_bind_start = PC_BEGIN(cx);
    VkWriteDescriptorSet *w = cx->bind_w;
    VkDescSlot *d = cx->bind_d;
    VkBufferView *bv = cx->bind_bv;
    binding_manifest_begin(ex);
    if (info->n_bindings > MAX_BINDINGS) rt_fatal("vk: %u descriptor bindings exceed the replay's %d", info->n_bindings, MAX_BINDINGS);
    // Writable storage ranges participate even when descriptor packets or whole bindings are reused. Resolve them
    // first so no sampled binding can certify an overlapping CPU source during this command's preparation.
    cancel_unrecorded_writes(ex);
    for (uint32_t i = 0; i < info->n_bindings; i++) {
        const VkPipeBinding *b = &info->bindings[i];
        if (b->kind == GFX_RES_SSBO && (b->res->flags & 1))
            cx->storage_buffers[i] = ssbo_info(ex, nvn_stage_of(b->stage), b->res, 1);
    }
    if (vk_exec_recording_failed() || !prepare_storage_images(ex, info)) {
        binding_manifest_cancel(ex);
        cx->B.res_valid = 0;
        PC_END(cx, prep_bind_start);
        return;
    }
    bind_stats(info);
    // This fullscreen draw binds the reconstructed scene view chosen during replay.
    // Resolve its descriptors here even if a packet was prepared against the guest view.
    int pool_inputs = pool_index_bind_active(ex);
    if (pool_inputs && !pool_index_bind_layout(ex, info)) {
        binding_manifest_cancel(ex);
        cx->B.res_valid = 0;
        vk_exec_required_graphics_unavailable(ex, 0, "finite pool index inputs no longer match the bound draw");
        PC_END(cx, prep_bind_start);
        return;
    }
    int exact_inputs=buffer_scratch || pool_inputs || compare || graphics_samples_active() || storage_phase_current ||
        vk_texture_registration_scope_token()!=0 ||
        (effect_current && (effect_current->image_count || (effect_capture_enabled() && effect_current->gpa)));
    for (int st = 0; st < 8; st++) {
        const EffectInputCapture *capture = effect_scope_capture(ex, st);
        exact_inputs |= capture && (capture->narrowed || (capture->native_bindings && capture->native_storage));
    }
    int prep_mode = ex->tonemap_extent.width || exact_inputs ? 0 : resource_prep_mode();
    if(exact_inputs) cx->B.res_valid=0;
    if (ex->tonemap_extent.width) cx->B.res_valid = 0;
    // Establish the completion owner before resolving or inspecting pointers retained from a previous submission.
    if (prep_mode) cb_res(ex);
    int gfx = info->bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS;
    uint64_t prep_lookup_start = PC_NOW(cx);
    const VkBindRecipe *recipe = prep_mode ? RWT_CALL(RWT_STAGE_RECIPE, binding_recipe(ex, info)) : NULL;
    PC_TIME(cx, PCT_LOOKUP, prep_lookup_start);
    uint64_t prep_instance_start = PC_NOW(cx);
    PreparedBindings *prepared = recipe ? RWT_CALL(RWT_STAGE_INSTANCE, prepared_instance(ex, recipe)) : NULL;
    // prepared_instance rejects the old owner before any retained resource or packet is consumed. Check mode
    // independently verifies that contract without adding duplicate owner checks to every ordinary draw.
    if (prep_mode == 2 && prepared && (prepared->owner != cx->res || prepared->fence != ex->fence ||
                                     prepared->capture != vk_usnap_capture()))
        rt_fatal("vk_exec: prepared descriptor owner differs from current submission");
    PC_TIME(cx, PCT_INSTANCE, prep_instance_start);
    if (recipe && !prepared) recipe = NULL;
    DescriptorState *state = &cx->B.descriptors[!gfx];
    DsSig *sig = &cx->DS[!gfx];
    cx->B.res_valid = 0;
    cx->pb_e = NULL;
    if (!recipe && gfx && !cx->mo_ovr_on && !exact_inputs && pb_on()) {
        uint64_t g[PB_G];
        pb_globals(ex, g);
        cx->pb_e = pb_entry(cx, info, g);
    }
    uint32_t n_sets = info->n_sets ? info->n_sets : 1;
    uint32_t lo[2] = {0, 0}, hi[2] = {0, 0}, d0[2] = {0, 0};   // bindings [lo, hi) and first descriptor per set
    int need_w = 0;                                             // a set without a template: fill the write structs
    if (recipe) {
        n_sets = recipe->n_sets, need_w = recipe->need_w;
        for (uint32_t s = 0; s < n_sets; s++) {
            lo[s] = recipe->sets[s].lo, hi[s] = recipe->sets[s].hi, d0[s] = recipe->sets[s].first;
        }
        d = recipe->n_desc ? prepared->desc : cx->bind_d;
        RWT_CALL(RWT_STAGE_RESOLVE, prepared_resolve(ex, prepared, prep_mode == 2));
        if (vk_texture_deferred() || vk_exec_recording_failed()) {
            binding_manifest_cancel(ex);
            cx->B.res_valid = 0;
            PC_END(cx, prep_bind_start);
            return; // Keep prior captures, but never install an incomplete selection as a usable packet.
        }
    } else for (uint32_t s = 0, i0 = 0; s < n_sets; s++) {
        uint32_t i1 = i0;
        while (i1 < info->n_bindings && (n_sets == 1 || info->bindings[i1].set == s)) i1++;
        lo[s] = i0, hi[s] = i1, i0 = i1;
        if (i1 > lo[s] && !info->tpl[s]) need_w = 1;
    }
    uint32_t nd = recipe ? recipe->n_desc : 0;
    for (uint32_t i = 0; !recipe && i < info->n_bindings; i++) {
        const VkPipeBinding *b = &info->bindings[i];
        const GfxShaderRes *r = b->res;
        uint32_t cnt = b->count ? b->count : 1;
        if (nd + cnt > MAX_DESC) rt_fatal("vk: %u descriptors exceed the replay's %d", nd + cnt, MAX_DESC);
        if (n_sets == 2 && i == lo[1]) d0[1] = nd;
        VkDescSlot *o = &d[nd];
        int st = nvn_stage_of(b->stage), kind = 0;   // kind: 0 buffer, 1 image, 2 texel buffer view
        if (b->kind == VK_PIPE_SUPPORT) {
            o->buffer = support_descriptor(ex);
        } else if (b->kind == GFX_RES_UBO) {
            uint64_t bt = bt_now();
            for (uint32_t k = 0; k < cnt; k++) {
                if (pb_take(ex, b, nd + k, k, &o[k])) continue;
                o[k].buffer = ubo_info(ex, st, r->slot + (int)k);
                pb_keep(cx, nd + k, &o[k]);
                if (vk_exec_recording_failed()) break;
            }
            vk_exec_frame.bind_buf_ns += (uint64_t)(bt_now() - bt);
        } else if (b->kind == GFX_RES_SSBO) {
            uint64_t bt = bt_now();
            for (uint32_t k = 0; k < cnt; k++) {
                if (pb_take(ex, b, nd + k, k, &o[k])) continue;
                o[k].buffer = r->flags & 1 ? cx->storage_buffers[i] : ssbo_info(ex, st, r, 0);
                pb_keep(cx, nd + k, &o[k]);
                if (vk_exec_recording_failed()) break;
            }
            vk_exec_frame.bind_buf_ns += (uint64_t)(bt_now() - bt);
        } else if (b->kind == GFX_RES_TEX || b->kind == GFX_RES_IMG) {
            int img = b->kind == GFX_RES_IMG;
            if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || b->type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
                kind = 2;
                for (uint32_t k = 0; k < cnt; k++) {   // buffer textures are not replayed yet
                    o[k].w[0] = 0, o[k].w[1] = 0, o[k].w[2] = 0;
                    o[k].view = Z.zview;
                    if (need_w) bv[nd + k] = Z.zview;
                }
            } else {
                kind = 1;
                vk_texture_lock();
                for (uint32_t k = 0; k < cnt; k++) {
                    int slot = r->slot + (int)k;
                    uint64_t h = img ? (slot >= 0 && slot < 32 ? ex->img[st][slot] : 0)
                                     : (slot >= 0 && slot < 128 ? ex->tex[st][slot] : 0);
                    VkImage image = VK_NULL_HANDLE;
                    tex_info(ex, r, h, img, r->separate, &o[k].image, &image, NULL);
                    if (vk_exec_recording_failed()) break;
                    if (!vk_texture_deferred()) binding_manifest_select(ex, nd+k, image);
                    o[k].w[2] = (uint32_t)o[k].image.imageLayout;
                }
                vk_texture_unlock();
                if (vk_exec_recording_failed()) break;
            }
        } else {
            rt_fatal("vk: binding %u has an unknown kind %d", (unsigned)b->binding, (int)b->kind);
        }
        if (vk_exec_recording_failed()) break;
        if (need_w) {
            w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                          .dstBinding = b->binding, .descriptorCount = cnt, .descriptorType = b->type};
            if (kind == 0) w[i].pBufferInfo = &o->buffer;   // a VkDescSlot is as large as either info struct
            else if (kind == 1) w[i].pImageInfo = &o->image;
            else w[i].pTexelBufferView = &bv[nd];
        }
        nd += cnt;
    }
    cx->pb_e = NULL;
    if (vk_texture_deferred() || vk_exec_recording_failed()) {
        binding_manifest_cancel(ex);
        cx->B.res_valid = 0;
        PC_END(cx, prep_bind_start);
        return;
    }
    VkDescriptorSet pool = VK_NULL_HANDLE;
    if (info->pool) {
        PC_COUNT(cx, PC_POOL);
        uint64_t prep_pool_start = PC_NOW(cx);
        int ready = binding_manifest_prepare_pool(ex, info, &pool);
        PC_TIME(cx, PCT_POOL, prep_pool_start);
        if (!ready) {
            PC_END(cx, prep_bind_start);
            return;
        }
    }
    if (!twin_plan_record(ex, twins_to_prepare)) {
        binding_manifest_cancel(ex);
        PC_END(cx, prep_bind_start);
        return;
    }
    // Acquire native-owner and actual-batch holds before installing any descriptor bytes.
    if (prepared) prepared_publish_images(ex, prepared);
    binding_manifest_publish(ex);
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
    if (info->layout != state->layout) {
        state->layout = info->layout;
        state->bound[0] = state->bound[1] = VK_NULL_HANDLE;
        state->pushed[0] = state->pushed[1] = 0;
        set1_first = gfx && n_sets == 2 && vk_ctx()->validation;
    }
    for (uint32_t k = 0; k < n_sets; k++) {
        uint32_t s = set1_first ? 1 - k : k, i0 = lo[s], i1 = hi[s];
        const VkDescSlot *ds = &d[d0[s]];
        uint32_t dbytes = (uint32_t)(((s + 1 < n_sets ? d0[s + 1] : nd) - d0[s]) * sizeof *d);
        if (s && i1 == i0) {
            if (set1_first) {
                VkDescriptorSet set = alloc_set(ex, info->set_layout1);
                vkCmdBindDescriptorSets(ex->cb, info->bind_point, info->layout, 1, 1, &set, 0, NULL);
                state->bound[1] = set, state->pushed[1] = 0;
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
                continue;
            }
            if (info->tpl[s]) {
                if (packet) rec_push_tpl_retained(vk_pipeline_push_tpl_fn(), ex->cb, info->tpl[s], info->layout,
                                                   s, packet->data, packet->bytes);
                else rec_push_tpl(vk_pipeline_push_tpl_fn(), ex->cb, info->tpl[s], info->layout, s, ds, dbytes);
            } else rec_push(vk_pipeline_push_fn(), ex->cb, info->bind_point, info->layout, s, i1 - i0, w + i0);
            BS.push++;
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
            } else BS.set_reuse++;
            if (packet) prepared->set[s].allocated = set;
            state->last[s] = set, state->last_layout[s] = sl, state->last_packet[s] = packet;
            sig->n[s] = dbytes;
            if (!packet) memcpy(sig->sig[s], ds, dbytes);
            if (!reuse || state->bound[s] != set) {
                vkCmdBindDescriptorSets(ex->cb, info->bind_point, info->layout, s, 1, &set, 0, NULL);
                state->bound[s] = set, state->pushed[s] = 0;
            }
        }
    }
    PC_TIME(cx, PCT_PACKET_PUSH, prep_packet_start);
    if (info->pool) {   // set 2: the texture and sampler pools
        vkCmdBindDescriptorSets(ex->cb, info->bind_point, info->layout, 2, 1, &pool, 0, NULL);
    }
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

typedef struct {
    NVNbufferRange input;
    VkMemSpan span;
    VkMemSpanCapture *hold;
} GraphicsVertex;

typedef struct {
    GraphicsVertex *streams;
    uint32_t used;
    uint32_t exact;
} GraphicsVertices;

static void bind_vertex_buffers(VkExec *ex, const GraphicsVertices *inputs) {
    CbState *held = &ex->dc->B;
    VkBuffer vb[17];
    VkDeviceSize vo[17], vsz[17], vstr[17];
    int vcls[17] = {0};
    void *vpool[17] = {0};
    int dyn = vk_pipeline_vertex_input_dynamic();
    // A stream whose range is the one its bound buffer was resolved from, with no pool or mirror change since
    // (vk_mem_gen, read before any resolve), resolves to that buffer again: most draws change one stream or none.
    uint64_t gen = vk_mem_gen();
    int same_gen = held->vb_valid && held->vgen == gen;
    uint32_t legacy = inputs ? inputs->used & ~inputs->exact : 0xffffu;
    // Only compatibility inputs use the address-generation memo. An exact input binds the prepared span.
    if (legacy == 0xffffu && held->vlegacy == legacy && same_gen &&
        !memcmp(held->vin, ex->vbuf, sizeof held->vin)) {
        int same = 1;
        for (int b = 0; !dyn && b < 16 && same; b++) same = held->vstr[b] == ex->pipe.vstream[b].stride;
        if (same) return;
    }
    const GraphicsVertex *vertex = inputs ? inputs->streams : NULL;
    for (int b = 0; b < 17; b++) {
        vb[b] = Z.zbuf, vo[b] = 0, vsz[b] = ZERO_BYTES, vstr[b] = b < 16 ? ex->pipe.vstream[b].stride : 0;
        uint32_t bit = 1u << b;
        if (inputs && (inputs->used & bit)) {
            const VkMemSpan *span = &vertex++->span;
            if (inputs->exact & bit) {
                vb[b] = span->buffer, vo[b] = span->offset, vsz[b] = span->avail;
                vcls[b] = span->cls, vpool[b] = span->pool;
                continue;
            }
        }
        if (!(legacy & bit)) continue;
        const NVNbufferRange *r = &ex->vbuf[b];
        if (same_gen && (held->vlegacy & bit) && held->vin[b].address == r->address && held->vin[b].size == r->size) {
            vb[b] = held->vb[b], vo[b] = held->vo[b], vsz[b] = held->vsz[b];
            vcls[b] = held->vcls[b], vpool[b] = held->vpool[b];
            continue;
        }
        VkMemSpan sp;
        if (!r->address || !vk_mem_resolve(r->address, 1, &sp)) continue;
        VK_MEM_USE(sp);
        uint64_t n = r->size && r->size < sp.avail ? r->size : sp.avail;
        vb[b] = sp.buffer, vo[b] = sp.offset, vsz[b] = n, vcls[b] = sp.cls, vpool[b] = sp.pool;
    }
    memcpy(held->vcls, vcls, sizeof vcls), memcpy(held->vpool, vpool, sizeof vpool);
    memcpy(held->vin, ex->vbuf, sizeof held->vin);
    held->vgen = gen;
    held->vlegacy = legacy;
    if (held->vb_valid && !memcmp(held->vb, vb, sizeof vb) && !memcmp(held->vo, vo, sizeof vo) &&
        !memcmp(held->vsz, vsz, sizeof vsz) &&
        (dyn || !memcmp(held->vstr, vstr, sizeof vstr)))
        return;
    vkCmdBindVertexBuffers2(ex->cb, 0, 17, vb, vo, vsz, dyn ? NULL : vstr);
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
    k->texture_pool = ex->tex_pool;
    k->registration_scope = vk_texture_registration_scope_token();
    memcpy(k->tex[0], ex->tex[NVN_STAGE_VS], sizeof k->tex[0]), memcpy(k->tex[1], ex->tex[NVN_STAGE_FS], sizeof k->tex[1]);
    memcpy(k->img[0], ex->img[NVN_STAGE_VS], sizeof k->img[0]), memcpy(k->img[1], ex->img[NVN_STAGE_FS], sizeof k->img[1]);
    memcpy(&k->pipe, &ex->pipe, sizeof k->pipe);
}

static int memo_match(const VkExec *ex, uint32_t gen, MemoKey *k) {
    if (k->prog != ex->prog || k->serial != ex->prog->serial || k->gen != gen || k->texture_pool != ex->tex_pool ||
        k->registration_scope != vk_texture_registration_scope_token() || memcmp(&k->pipe, &ex->pipe, sizeof k->pipe))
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

// A flat 2D source sampled as 3D needs a derived image copied AFTER earlier scene producers. Only this
// specialty path visits candidate slots; normal shaders return before acquiring a texture lock. Probe first so
// an already current CPU source does not break rendering. Pool descriptors can reach every registered slot.
static int flat3d_history_changed(void *plan) {
    return !vk_texture_history_flat3d_current(plan);
}

static int flat3d_history_prepare(VkExec *ex, VkTextureHistorical3D *plan) {
    uint64_t observed_prior = 0;
    while (!vk_sync_stopping() && !vk_device_is_lost() && vk_texture_history_flat3d_current(plan)) {
        RcVmaDependency dependency = {0};
        VkResult status = vk_texture_history_flat3d_prepare(plan, &dependency);
        if (status == VK_ERROR_DEVICE_LOST) vk_device_lost_check(status, "preparing exact historical 3D texture");
        if (status == VK_SUCCESS) return 1;
        VkSyncProgressResult progress = vk_exec_texture_capacity(ex, &dependency, status,
            flat3d_history_changed, plan, &observed_prior);
        if (progress != VK_SYNC_PROGRESS_COMPLETE) break;
    }
    return 0;
}

static int flat3d_history_pool_changed(VkExec *ex, uint32_t id, VkImage image) {
    int usable = 1;
    plat_mutex_lock(&pool_mt);
    if (PL.ready && id < (uint32_t)PL.registration_live && PL.registration_pool == ex->tex_pool &&
        PL.registration_scope == vk_texture_registration_scope_token()) {
        int changed = 0, replaced = 0;
        for (uint32_t k = 0; k < VK_POOL_KINDS; ++k) if ((PL.kinds >> k & 1) && (pool_kind_type(k) & 0xff) == 4) {
            VkImage old = PL.image[(size_t)k * VK_POOL_TEX + id];
            changed |= old != image;
            replaced |= old && old != image;
        }
        if (changed) {
            if (replaced && PL.cur_fence == ex->fence && PL.registration_bound) {
                usable = 0;
                for (int i = 0; i < PL.nsets; ++i) if (PL.set_fence[i] != ex->fence) { usable = 1; break; }
                if (usable) PL.sealed = 1;
            }
            if (usable) {
                pool_member_invalidate(id);
                pool_defer[id] = 0;
                vk_pool_retry_add(&pool_retry, id);
                PL.retry = 1;
                __atomic_store_n(&pool_ready_generation, 0, __ATOMIC_RELEASE);
            }
        }
    }
    plat_mutex_unlock(&pool_mt);
    return usable;
}

static int flat3d_stage(VkExec *ex, const GfxShader *shader, int stage, int prepare, int history_only, int *needed) {
    if (!shader) return 1;
    const GfxShaderRes *resources;
    int nr = gfx_shader_resources(shader, GFX_RES_TEX, &resources), locked = 0, pooled = 0;
    for (int i = 0; i < nr; i++) {
        const GfxShaderRes *r = &resources[i];
        if ((r->type & 0xff) != 4 || (r->type & 0x200) || r->pool == 2) continue;
        if (r->pool && !history_only) ex->dc->flat3d_pool_ready = 1;
        if (r->pool) {
            int bit = r->exact ? 2 : 1;
            if ((pooled & 2) || (pooled & bit)) continue;
            pooled |= bit;
        }
        if (!locked) vk_texture_lock(), locked = 1;
        int count = r->pool ? vk_texture_pool_count_locked(ex->tex_pool) : r->count ? r->count : 1;
        if (r->pool && count > VK_POOL_TEX) count = VK_POOL_TEX;
        for (int k = 0; k < count; k++) {
            int slot = r->slot + k;
            uint64_t handle = r->pool ? (uint64_t)k : slot >= 0 && slot < 128 ? ex->tex[stage][slot] : 0;
            if (!r->pool && !handle) continue;
            int id = r->pool ? k : NVN_HANDLE_TEX(handle);
            if (vk_texture_registration_scope_token()) {
                VkTextureHistorical3D *history = NULL;
                const VkTexImage *child;
                VkTextureSampleStatus result = vk_texture_history_flat3d_locked(id, &child,
                    prepare && !vk_exec_in_chunk() ? &history : NULL);
                if (result == VK_TEXTURE_SAMPLE_READY) {
                    if (r->pool && !history_only) {
                        VkImage image = child->image;
                        vk_texture_unlock();
                        int usable = flat3d_history_pool_changed(ex, (uint32_t)id, image);
                        vk_texture_lock();
                        if (!usable) {
                            vk_exec_registration_gone(ex, -id - 1);
                            goto deferred;
                        }
                    }
                    continue;
                }
                if (result == VK_TEXTURE_SAMPLE_ABSENT) continue;
                if (!prepare && (result == VK_TEXTURE_SAMPLE_PREPARE ||
                                 (history_only && result != VK_TEXTURE_SAMPLE_FALLBACK))) {
                    *needed = 1;
                    continue;
                }
                if (history) {
                    vk_texture_unlock();
                    int admitted = flat3d_history_prepare(ex, history);
                    vk_texture_lock();
                    int installed = admitted && !vk_sync_stopping() && !vk_device_is_lost() &&
                        vk_texture_history_flat3d_record_locked(history, ex->cb);
                    vk_texture_unlock();
                    vk_texture_history_flat3d_cancel(history);
                    vk_texture_lock();
                    if (installed && !r->pool) continue;
                    if (installed && vk_texture_history_flat3d_locked(id, &child, NULL) == VK_TEXTURE_SAMPLE_READY) {
                        VkImage image = child->image;
                        vk_texture_unlock();
                        int usable = flat3d_history_pool_changed(ex, (uint32_t)id, image);
                        vk_texture_lock();
                        if (usable) continue;
                    }
                }
                if (result != VK_TEXTURE_SAMPLE_FALLBACK) {
                    if (!vk_sync_stopping() && !vk_device_is_lost()) vk_exec_registration_gone(ex, r->pool ? -id - 1 : id);
                    goto deferred;
                }
            }
            if (history_only) continue;
            VkTexImage metadata; view_t view; int has_view;
            int known = vk_texture_metadata_locked(id, &metadata, &view, &has_view);
            if (!known || (known > 0 && metadata.type != VK_IMAGE_TYPE_2D)) continue;
            VkTextureReadKey key;
            const VkTexImage *source = vk_texture_current_registration_read_locked(id, &view, &has_view, &key);
            if (source && source->skip && r->exact) {
                source = vk_texture_exact_by_id_locked(registered_slot_locked(id), &view, &has_view);
                key = (VkTextureReadKey){0};
            }
            if (vk_texture_deferred()) goto deferred;
            if (!source || source->type != VK_IMAGE_TYPE_2D) continue;
            uint32_t layer = has_view && view.set_layers ? view.min_layer : 0;
            // Strict preflight sees writes between internal dispatches sharing a logical game operation. Final
            // binding instead consumes this operation's prepared snapshot, even when opening the pass marks targets.
            const VkTexImage *copy = vk_texture_flat3d_selected_locked(source, key, layer,
                prepare ? ex->cb : VK_NULL_HANDLE, prepare ? 1 : 2);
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
    for (int i = 0; i < count; i++) if (!flat3d_stage(ex, shaders[i], stages[i], 0, 0, &needed)) return 0;
    if (!needed) return 1;
    // Never wait while holding the texture lock. Specialty preparation is serialized behind earlier chunks;
    // immutable operation-scoped GPU copies do not mistake later workers' recorded revisions for GPU order.
    vk_exec_turn();
    vk_exec_barrier(ex);
    // The helpers can emit partial copy work before a later source defers. Keep that work submit-visible and
    // prevent the following barrier from collapsing with the one preceding these copies.
    ex->recorded++;
    for (int i = 0; i < count; i++) if (!flat3d_stage(ex, shaders[i], stages[i], 1, 0, &needed)) return 0;
    return !vk_texture_deferred();
}

// The submitting thread retains this selection across compiler pressure. Workers only receive a Ready draw.
typedef struct {
    const GfxShader *shader;
    const GfxShaderRes *resource;
    uint64_t handle, token;
    VkTextureSample sample;
    VkTexImage image;
    VkTexturePresentSource *hold;
    VkTextureAliasRead *alias;
    int stage, member, seen;
} GraphicsSample;

typedef struct {
    const GfxShader *shader;
    VkPipeline pipeline;
    const VkPipeInfo *info;
    VkExecGraphicsScratch *scratch;
} MfbPhaseUse;

typedef struct MfbCs MfbCs;
typedef enum {
    MFB_FINAL_EXACT,
    MFB_FINAL_PASS_COMPAT,
    MFB_FINAL_PHASE_DEPENDENT,
    MFB_FINAL_SAMPLE_COMPAT,
} MfbFinalMode;
typedef struct {
    MfbCs *transform;
    const GfxShader *ms, *ts;
    MfbPhaseUse task, mesh;
    VkExecGraphicsScratch *scratch_owner;
    VkExecGraphicsScratch spans[3];
    VkCommandBuffer selected_cb;
    VkDeviceSize late_offset, late_capacity;
    int scratch_prepared;
    MfbFinalMode final_mode;
    int final_disabled, uncertain_phase_writes;
} MfbDraw;

static VkExecGraphicsResult mfb_draw_prepare(VkExec *, VkExecGraphicsDraw *, int,
                                             RcRegistryPosition, VkExecGpaSampleScope **);
static int mfb_draw_current(const VkExec *, const VkExecGraphicsDraw *, int check_pool_order);
static VkExecGraphicsResult mfb_scratch_cohort_ready(VkExec *, VkExecGraphicsDraw *);
static VkExecGraphicsResult mfb_late_scratch_ready(VkExec *, VkExecGraphicsDraw *);

typedef enum { POOL_INDEX_C0, POOL_INDEX_UNIFORM, POOL_INDEX_INLINE, POOL_INDEX_STORAGE } PoolIndexInputKind;

typedef struct {
    uint32_t refs;
    VkBuffer buffer;
    VmaAllocation allocation;
} PoolIndexSnapshot;

typedef struct PoolIndexInput {
    const GfxShaderRes *resource;
    struct PoolIndexInput *source;
    p_bind_buf bound;
    VkDescriptorBufferInfo descriptor;
    VkUsnapLease lease;
    VkMemSpan span;
    VkMemSpanCapture *native;
    RcInterval *ranges;
    uint32_t range_count;
    PoolIndexSnapshot *snapshot;
    const uint8_t *bytes;
    uint32_t byte_offset, word;
    uint32_t offsets[16], words[16], word_count;
    int gpu_words_ready, recorded_copy;
    int stage, slot, recorded;
    PoolIndexInputKind kind;
} PoolIndexInput;

struct PoolIndexInputs {
    PoolIndexInput values[16];
    uint32_t count;
    int finite;
};
typedef struct PoolIndexInputs PoolIndexInputs;

struct VkExecGraphicsDraw {
    PoolIndexInputs *pool_index_inputs;
    const prog_t *program;
    uint64_t program_serial, registration, scene;
    RcRegistryPosition read_position;
    uint32_t opcode, tex_serial;
    uint64_t texture_pool;
    const dpool_t *sampler_pool;
    const void *payload;
    VkExecGraphicsPass *pass;
    MfbDraw *fallback;
    VkExecStoragePhase *storage;
    DeviceStoragePointer *pointer_sources;
    const GfxShader *pointer_shaders[8];
    uint32_t pointer_count;
    int pointer_target_refused;
    VkPipeState state;
    GraphicsFeedback feedback;
    GraphicsSample *samples;
    uint32_t sample_count;
    VkTextureRestore *sample_restore;
    const GfxShader *restore_shader;
    const GfxShaderRes *restore_resource;
    uint64_t restore_handle;
    int restore_stage, restore_member;
    VkGraphicsPipelineUse use;
    VkExecPoolGrant *pool_grant;
    VkExecPoolIndices pool_indices;
    const GfxShader *pool_index_shaders[3];
    RcRegistryPosition pool_index_read;
    VkGraphicsPipelineWait *wait;
    VkExecGraphicsScratch *scratch;
    VkMemSpan index, indirect;
    VkMemSpanCapture *index_hold, *indirect_hold;
    GraphicsVertices vertices;
    int exact_index, exact_indirect;
    VkDeviceSize mesh_ring_offset;
    int mesh, direct_mesh, prim, restart, feedback_selected, hud_incomplete, compatibility, activated;
    int byte_index_compat, byte_index_qualified;
};

static _Thread_local VkExecGraphicsDraw *graphics_current;
static _Thread_local VkExecPoolBindScope pool_binding;

typedef enum {
    DEVICE_POINTER_COMPUTE,
    DEVICE_POINTER_GRAPHICS,
    DEVICE_POINTER_TRANSFORM_READONLY,
    DEVICE_POINTER_PHASE_DEPENDENT,
} DevicePointerMode;

static VkExecGraphicsResult device_shader_pointers_prepare(VkExec *, const GfxShader *, int stage,
    RcRegistryPosition, DeviceStoragePointer **, uint32_t *, int ordered, DevicePointerMode);

static void graphics_device_pointers_release(VkExecGraphicsDraw *draw) {
    device_storage_pointers_free(draw->pointer_sources, draw->pointer_count);
    draw->pointer_sources = NULL;
    draw->pointer_count = 0;
    draw->pointer_target_refused = 0;
    memset(draw->pointer_shaders, 0, sizeof draw->pointer_shaders);
}

static void graphics_select_pointer_shaders(VkExecGraphicsDraw *draw, const GfxShader *const selected[8]) {
    if (memcmp(selected, draw->pointer_shaders, sizeof draw->pointer_shaders)) {
        graphics_device_pointers_release(draw);
        memcpy(draw->pointer_shaders, selected, sizeof draw->pointer_shaders);
    }
}

static VkExecGraphicsResult graphics_device_pointers_prepare(VkExec *ex, VkExecGraphicsDraw *draw, int ordered) {
    int vertex = draw->mesh ? NVN_STAGE_MESH : NVN_STAGE_VS;
    const GfxShader *selected[8] = {[NVN_STAGE_FS]=draw->state.fs, [NVN_STAGE_TASK]=draw->state.ts};
    selected[vertex] = draw->state.vs;
    graphics_select_pointer_shaders(draw, selected);
    for (uint32_t stage = 0; stage < sizeof selected / sizeof selected[0]; stage++) {
        VkExecGraphicsResult result = device_shader_pointers_prepare(ex, selected[stage], (int)stage, draw->read_position,
            &draw->pointer_sources, &draw->pointer_count, ordered, DEVICE_POINTER_GRAPHICS);
        if (result != VK_EXEC_GRAPHICS_READY) return result;
    }
    return VK_EXEC_GRAPHICS_READY;
}

static void pool_index_snapshot_release(void *arg) {
    PoolIndexSnapshot *snapshot = arg;
    if (!snapshot || __atomic_sub_fetch(&snapshot->refs, 1, __ATOMIC_ACQ_REL)) return;
    resource_core_vma_destroy_buffer(vk_ctx()->vma, snapshot->buffer, snapshot->allocation);
    free(snapshot);
}

static void pool_index_snapshot_cancel(void *arg, int may_have_executed) {
    (void)may_have_executed;
    pool_index_snapshot_release(arg);
}

int vk_exec_pool_index_inputs_begin(VkExecGraphicsDraw *draw) {
    if (!draw) return 0;
    if (draw->pool_index_inputs) return 1;
    draw->pool_index_inputs = calloc(1, sizeof *draw->pool_index_inputs);
    return draw->pool_index_inputs != NULL;
}

void vk_exec_pool_index_inputs_commit(VkExecGraphicsDraw *draw, int finite) {
    PoolIndexInputs *inputs = draw->pool_index_inputs;
    if (finite) {
        if (inputs) inputs->finite = 1;
        return;
    }
    // The computed indices are only reusable while the exact shader inputs are still owned.
    draw->pool_indices = (VkExecPoolIndices){0};
    draw->pool_index_read = (RcRegistryPosition){0};
    memset(draw->pool_index_shaders, 0, sizeof draw->pool_index_shaders);
    if (!inputs) return;
    for (uint32_t i = 0; i < inputs->count; i++) {
        PoolIndexInput *input = &inputs->values[i];
        pool_index_snapshot_release(input->snapshot);
        vk_mem_span_capture_release(&input->native);
        free(input->ranges);
    }
    free(inputs);
    draw->pool_index_inputs = NULL;
}

static int pool_index_c0_word(const VkExec *ex, int stage, uint32_t offset, uint32_t *out) {
    int base = c0_ssbo_base(stage);
    // Restrict this evaluation to authored direct storage rows in the ordinary graphics bank.
    if (!c0_on() || (stage != NVN_STAGE_FS && stage != NVN_STAGE_VS) ||
        offset < (uint32_t)base || offset > (uint32_t)base + 16 * 16 - sizeof *out) return 0;
    uint8_t bank[VK_C0_BYTES];
    const uint32_t groups[3] = {0};
    c0_capture_bytes(bank, ex, stage, groups, 0, 0, NULL);
    memcpy(out, bank + offset, sizeof *out);
    return 1;
}

static int pool_index_input_current(const VkExec *ex, RcRegistryPosition read, const PoolIndexInput *input) {
    if (input->kind == POOL_INDEX_C0) {
        uint32_t word;
        return pool_index_c0_word(ex, input->stage, input->byte_offset, &word) && word == input->word;
    }
    const p_bind_buf *bound = input->kind == POOL_INDEX_STORAGE ? &ex->ssbo[input->stage][input->slot] :
                                                                &ex->ubo[input->stage][input->slot - 3];
    if (bound->addr != input->bound.addr || bound->size != input->bound.size) return 0;
    if (input->kind == POOL_INDEX_UNIFORM) return vk_usnap_lease_valid_at(&input->lease, read);
    if (!input->native || !vk_mem_span_capture_current(input->native, &input->span)) return 0;
    return input->kind != POOL_INDEX_INLINE ||
        vk_exec_uniform_update_native(ex, bound->addr, input->descriptor.range, &input->span, input->native) ==
            VK_EXEC_UNIFORM_UPDATE_READY;
}

int vk_exec_pool_index_inputs_current(const VkExec *ex, const VkExecGraphicsDraw *draw) {
    const PoolIndexInputs *inputs = draw ? draw->pool_index_inputs : NULL;
    if (!inputs || rc_registry_position_compare(draw->read_position, vk_exec_resource_position())) return 0;
    for (uint32_t i = 0; i < inputs->count; i++)
        if (!pool_index_input_current(ex, draw->read_position, &inputs->values[i])) return 0;
    return 1;
}

static int pool_index_uniform_capture(VkExec *ex, RcRegistryPosition read, PoolIndexInput *input) {
    if (input->slot < 3 || input->slot - 3 >= 18) return 0;
    input->bound = ex->ubo[input->stage][input->slot - 3];
    uint64_t size = input->bound.size < LIM.ubo_max ? input->bound.size : LIM.ubo_max;
    if (!input->bound.addr || !size) return 0;
    VkUsnapResolveResult result = vk_usnap_resolve_at(input->bound.addr, size, LIM.ubo_align, read,
                                                    &input->descriptor, &input->lease);
    if (result == VK_USNAP_RESOLVE_READY) {
        const uint8_t *map = vk_usnap_map();
        if (!map) return 0;
        input->kind = POOL_INDEX_UNIFORM;
        input->bytes = map + input->descriptor.offset;
        return 1;
    }
    if (result != VK_USNAP_RESOLVE_ORDERED_PRODUCER && result != VK_USNAP_RESOLVE_SOURCE_ADVANCED) return 0;
    if (vk_mem_span_native_input(input->bound.addr, size, 0, &input->span, &input->native) != RC_REGISTRY_OK ||
        input->span.offset % LIM.ubo_align ||
        vk_exec_uniform_update_native(ex, input->bound.addr, size, &input->span, input->native) !=
            VK_EXEC_UNIFORM_UPDATE_READY) return 0;
    input->kind = POOL_INDEX_INLINE;
    input->descriptor = (VkDescriptorBufferInfo){input->span.buffer, input->span.offset, size};
    return 1;
}

static PoolIndexSnapshot *pool_index_host_snapshot_create(uint64_t bytes, VmaAllocationInfo *mapped) {
    PoolIndexSnapshot *snapshot = calloc(1, sizeof *snapshot);
    if (!snapshot) return NULL;
    snapshot->refs = 1;
    VkBufferCreateInfo info;
    VmaAllocationCreateInfo placement;
    scratch_chunk_specs(bytes, &info, &placement);
    RcVmaRequest request = {.producer = RC_BUDGET_BUFFER};
    VkResult result = resource_core_vma_create_buffer(&request, vk_ctx()->vma, &info, &placement,
                                                      &snapshot->buffer, &snapshot->allocation, mapped, NULL);
    if (result == VK_SUCCESS) return snapshot;
    if (result == VK_ERROR_DEVICE_LOST) vk_device_lost_check(result, "allocating a finite bindless storage input");
    free(snapshot);
    return NULL;
}

static PoolIndexInput *pool_index_storage_alias(PoolIndexInputs *inputs, const PoolIndexInput *input) {
    for (uint32_t i = 0; i < inputs->count; i++) {
        PoolIndexInput *bound = &inputs->values[i];
        if (bound->kind == POOL_INDEX_STORAGE && bound->native &&
            bound->span.buffer == input->span.buffer && bound->span.alloc == input->span.alloc &&
            bound->span.offset == input->span.offset && bound->descriptor.range == input->descriptor.range)
            return bound->source ? bound->source : bound;
    }
    return NULL;
}

static int pool_index_storage_capture(VkExec *ex, RcRegistryPosition read, PoolIndexInputs *inputs,
                                      PoolIndexInput *input) {
    const GfxShaderRes *res = input->resource;
    const p_bind_buf *bound = effect_storage_fixed(ex, input->stage, res);
    if (!bound || (res->flags & 1) || !rc_registry_provisional_read_current(rc_registry_runtime(), read)) return 0;
    int uniform;
    input->slot = ssbo_slot(res, input->stage, &uniform);
    input->bound = *bound;
    input->kind = POOL_INDEX_STORAGE;
    EffectStorageCapture storage;
    if (!effect_storage_capture_span(res, bound->addr, bound->size,
                                     vk_exec_mirror_input_policy(ex, 1), &storage)) return 0;
    input->native = storage.native;
    input->span = storage.span;
    input->ranges = storage.mapped;
    input->range_count = storage.mapped_count;
    input->descriptor.range = storage.size;
    input->source = pool_index_storage_alias(inputs, input);
    if (input->source) {
        return 1;
    }
    if (!storage.visible) return 1;

    VmaAllocationInfo mapped;
    PoolIndexSnapshot *snapshot = pool_index_host_snapshot_create(storage.size, &mapped);
    if (!snapshot) return 0;
    VkExecHostInputRead hold = {0};
    if (mapped.pMappedData &&
        vk_exec_host_input_begin(input->native, &input->span, storage.addr, storage.size, read, &hold) ==
            VK_EXEC_HOST_INPUT_READY) {
        memcpy(mapped.pMappedData, hold.bytes, storage.size);
        if (vk_exec_host_input_finish(&hold) == VK_EXEC_HOST_INPUT_READY) {
            input->snapshot = snapshot;
            input->descriptor.buffer = snapshot->buffer;
            input->bytes = mapped.pMappedData;
            return 1;
        }
    }
    pool_index_snapshot_release(snapshot);
    // If CPU bytes are not visible, the retained native binding can still supply an ordered GPU snapshot.
    return 1;
}

static void pool_index_snapshot_record(uint64_t fence, void *context) {
    PoolIndexSnapshot *snapshot = context;
    __atomic_add_fetch(&snapshot->refs, 1, __ATOMIC_RELAXED);
    vk_completion_add_owned(fence, pool_index_snapshot_release, pool_index_snapshot_cancel, snapshot);
}

typedef struct {
    uint32_t refs;
    VkPreparedStaging stage;
} PoolIndexReadback;

typedef struct {
    PoolIndexReadback *readback;
    PoolIndexSnapshot *snapshots[VK_EXEC_NATIVE_INPUT_COPY_LIMIT];
    uint32_t count;
    int recorded;
} PoolIndexBatchOwner;

static void pool_index_readback_release(void *arg) {
    PoolIndexReadback *owner = arg;
    if (!__atomic_sub_fetch(&owner->refs, 1, __ATOMIC_ACQ_REL)) {
        vk_staging_prepare_cancel(&owner->stage);
        free(owner);
    }
}

static void pool_index_readback_cancel(void *arg, int may_have_executed) {
    (void)may_have_executed;
    pool_index_readback_release(arg);
}

static void pool_index_batch_record(uint64_t fence, void *context) {
    PoolIndexBatchOwner *owner = context;
    owner->recorded = 1;
    for (uint32_t i = 0; i < owner->count; i++)
        if (owner->snapshots[i]) pool_index_snapshot_record(fence, owner->snapshots[i]);
    __atomic_add_fetch(&owner->readback->refs, 1, __ATOMIC_RELAXED);
    vk_completion_add_owned(fence, pool_index_readback_release, pool_index_readback_cancel, owner->readback);
}

typedef struct {
    PoolIndexInput *input;
    DeviceStoragePointer *pointer;
    VkBufferCreateInfo info;
    VmaAllocationCreateInfo placement;
    VkBufferCopy words[VK_EXEC_NATIVE_INPUT_WORD_LIMIT];
} PoolIndexCopyPreparation;

static int graphics_device_inputs_pending(const VkExecGraphicsDraw *draw) {
    for (uint32_t i = 0; i < draw->pointer_count; i++)
        if (!draw->pointer_sources[i].prepared) return 1;
    return 0;
}

int vk_exec_pool_index_inputs_resolve(VkExec *ex, VkExecGraphicsDraw *draw) {
    PoolIndexInputs *inputs = draw->pool_index_inputs;
    PoolIndexCopyPreparation plan[VK_EXEC_NATIVE_INPUT_COPY_LIMIT];
    uint32_t count = 0;
    VkDeviceSize readback_bytes = 0;
    VkResult result = VK_SUCCESS;
    RcAdmissionVector peak = {{0}};
    RcVmaRequest request = {.producer = RC_BUDGET_BUFFER};
    const VmaAllocationCreateInfo device = {.usage=VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    for (uint32_t i = 0; inputs && i < inputs->count; i++) {
        PoolIndexInput *input = &inputs->values[i];
        if (!input->word_count || input->gpu_words_ready) continue;
        if (count == VK_EXEC_NATIVE_INPUT_COPY_LIMIT || input->word_count > VK_EXEC_NATIVE_INPUT_WORD_LIMIT ||
            !pool_index_input_current(ex, draw->read_position, input)) return 0;
        PoolIndexCopyPreparation *item = &plan[count++];
        item->input = input;
        item->pointer = NULL;
        item->info = (VkBufferCreateInfo){.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size=input->descriptor.range,
            .usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        RcAdmissionVector component;
        result = resource_core_vma_buffer_peak(&request, &item->info, &device, &item->placement, &component);
        if (result != VK_SUCCESS || !fixed_peak_add(&peak, &component)) return 0;
        for (uint32_t j = 0; j < input->word_count; j++, readback_bytes += 4)
            item->words[j] = (VkBufferCopy){input->offsets[j], readback_bytes, 4};
    }
    request.required = !count && draw->pointer_count != 0;
    for (uint32_t i = 0; i < draw->pointer_count; i++) {
        DeviceStoragePointer *pointer = &draw->pointer_sources[i];
        if (pointer->prepared) continue;
        if (count == VK_EXEC_NATIVE_INPUT_COPY_LIMIT || !device_storage_pointer_current(pointer)) return 0;
        PoolIndexCopyPreparation *item = &plan[count++];
        *item = (PoolIndexCopyPreparation){.pointer=pointer};
        for (uint32_t j = 0; j < 2; j++, readback_bytes += 4)
            item->words[j] = (VkBufferCopy){(VkDeviceSize)j * 4, readback_bytes, 4};
    }
    if (!count) return 1;
    PoolIndexReadback *readback = calloc(1, sizeof *readback);
    if (!readback) return 0;
    readback->refs = 1;
    PoolIndexBatchOwner owner = {.readback=readback,.count=count};
    VkExecNativeInputCopy copies[VK_EXEC_NATIVE_INPUT_COPY_LIMIT];
    RcBudgetTicket joint = {0};
    RcAdmissionVector staging_peak;
    result = vk_staging_prepare_plan(readback_bytes, &readback->stage, &staging_peak);
    if (result == VK_SUCCESS && (!fixed_peak_add(&peak, &staging_peak) ||
        resource_core_budget_reserve(request.producer, request.required, &peak, &joint) != RC_ADMISSION_OK)) result = VK_NOT_READY;
    if (result != VK_SUCCESS) goto fail;
    request.peak_ticket = &joint;
    for (uint32_t i = 0; i < count && result == VK_SUCCESS; i++) {
        PoolIndexCopyPreparation *item = &plan[i];
        PoolIndexInput *input = item->input;
        if (item->pointer) {
            DeviceStoragePointer *pointer = item->pointer;
            copies[i] = (VkExecNativeInputCopy){&pointer->span,pointer->capture,pointer->ranges,pointer->count,
                VK_NULL_HANDLE,sizeof pointer->value,item->words,2};
            continue;
        }
        PoolIndexSnapshot *snapshot = calloc(1, sizeof *snapshot);
        if (!snapshot) {
            result = VK_ERROR_OUT_OF_HOST_MEMORY;
            break;
        }
        snapshot->refs = 1;
        result = resource_core_vma_create_buffer(&request, vk_ctx()->vma, &item->info, &item->placement,
                                                  &snapshot->buffer, &snapshot->allocation, NULL, NULL);
        if (result != VK_SUCCESS) {
            free(snapshot);
            break;
        }
        owner.snapshots[i] = snapshot;
        copies[i] = (VkExecNativeInputCopy){&input->span,input->native,input->ranges,input->range_count,
            snapshot->buffer,input->descriptor.range,item->words,input->word_count};
    }
    if (result == VK_SUCCESS) result = vk_staging_prepare_allocate(&readback->stage, &joint, request.required);
    if (resource_core_budget_cancel(&joint) != RC_ADMISSION_OK)
        rt_fatal("vk: finite bindless copy batch lost its capacity reservation");
    if (result != VK_SUCCESS) goto fail;

    VkSyncProgressResult progress = vk_exec_copy_native_inputs(ex, draw->read_position, copies, count,
        readback->stage.buffer, pool_index_batch_record, &owner);
    if (progress != VK_SYNC_PROGRESS_COMPLETE) {
        if (owner.recorded && graphics_device_inputs_pending(draw)) draw->pointer_target_refused = 1;
        goto fail;
    }
    result = vmaInvalidateAllocation(vk_ctx()->vma, readback->stage.allocation, 0, readback_bytes);
    if (result != VK_SUCCESS) {
        if (graphics_device_inputs_pending(draw)) draw->pointer_target_refused = 1;
        goto fail;
    }
    for (uint32_t i = 0; i < count; i++) {
        DeviceStoragePointer *pointer = plan[i].pointer;
        if (!pointer) continue;
        const uint8_t *words = readback->stage.map;
        memcpy(&pointer->value, words + plan[i].words[0].dstOffset, sizeof pointer->value);
        if (pointer->value && !effect_storage_capture_span(pointer->resource, pointer->value, 0,
            vk_exec_mirror_input_policy(ex, 1), &pointer->output)) {
            draw->pointer_target_refused = 1;
            goto fail;
        }
        pointer->prepared = 1;
    }
    for (uint32_t i = 0; i < count; i++) {
        PoolIndexInput *input = plan[i].input;
        if (!input) continue;
        const uint8_t *words = readback->stage.map;
        memcpy(input->words, words + plan[i].words[0].dstOffset, (size_t)input->word_count * 4);
        input->snapshot = owner.snapshots[i];
        input->descriptor.buffer = input->snapshot->buffer;
        input->recorded_copy = input->gpu_words_ready = 1;
    }
    vk_staging_prepare_cancel(&readback->stage);
    pool_index_readback_release(readback);
    return 1;

fail:
    if (result == VK_ERROR_DEVICE_LOST) vk_device_lost_check(result, "capturing finite bindless input words");
    for (uint32_t i = 0; i < count; i++) pool_index_snapshot_release(owner.snapshots[i]);
    pool_index_readback_release(readback);
    return 0;
}

int vk_exec_pool_index_read_word(VkExec *ex, VkExecGraphicsDraw *draw, int stage, int resource_kind,
                                 const GfxShaderRes *resource, uint32_t byte_offset, uint32_t *out) {
    if (!draw || !resource || !out || stage < 0 || stage >= 8 || draw->fallback ||
        ex->dc->mo_ovr_on || ex->dc->sf_mvprev || (byte_offset & 3) ||
        rc_registry_position_compare(draw->read_position, vk_exec_resource_position())) return 0;
    if (!__atomic_load_n(&LIM.ubo_max, __ATOMIC_ACQUIRE)) limits_init();
    PoolIndexInputs *inputs = draw->pool_index_inputs;
    if (!inputs) return 0;
    PoolIndexInput *input = NULL;
    for (uint32_t i = 0; i < inputs->count; i++) {
        PoolIndexInput *entry = &inputs->values[i];
        if (entry->resource == resource && entry->stage == stage &&
            (entry->kind != POOL_INDEX_C0 || entry->byte_offset == byte_offset)) {
            input = entry;
            break;
        }
    }
    if (!input) {
        if (inputs->count == sizeof inputs->values / sizeof inputs->values[0]) return 0;
        input = &inputs->values[inputs->count];
        *input = (PoolIndexInput){.resource=resource,.stage=stage,.slot=resource->slot,.byte_offset=byte_offset};
        int valid = 0;
        if (resource_kind == GFX_RES_UBO && input->slot == 0) {
            valid = pool_index_c0_word(ex, stage, byte_offset, &input->word);
        } else if (resource_kind == GFX_RES_UBO) {
            valid = pool_index_uniform_capture(ex, draw->read_position, input);
        } else if (resource_kind == GFX_RES_SSBO) {
            valid = pool_index_storage_capture(ex, draw->read_position, inputs, input);
        }
        if (!valid) {
            pool_index_snapshot_release(input->snapshot);
            vk_mem_span_capture_release(&input->native);
            free(input->ranges);
            return 0;
        }
        inputs->count++;
    }
    if (!pool_index_input_current(ex, draw->read_position, input)) return 0;
    if (input->source) {
        input = input->source;
        if (!pool_index_input_current(ex, draw->read_position, input)) return 0;
    }
    if (input->kind == POOL_INDEX_C0) {
        *out = input->word;
        return 1;
    }
    uint64_t range = input->descriptor.range;
    if (byte_offset > range || sizeof *out > range - byte_offset) return 0;
    if (input->kind == POOL_INDEX_INLINE)
        return upd_read_uniform(ex, input->bound.addr + byte_offset, sizeof *out, out) == VK_EXEC_UNIFORM_UPDATE_READY;
    if (input->bytes) {
        memcpy(out, input->bytes + byte_offset, sizeof *out);
        return 1;
    }
    for (uint32_t i = 0; i < input->word_count; i++) if (input->offsets[i] == byte_offset) {
        if (!input->gpu_words_ready) return 2;
        *out = input->words[i];
        return 1;
    }
    if (input->gpu_words_ready || input->word_count == sizeof input->offsets / sizeof input->offsets[0]) return 0;
    input->offsets[input->word_count++] = byte_offset;
    return 2;
}

static int pool_index_bind_active(const VkExec *ex) {
    const VkExecGraphicsDraw *draw = graphics_current;
    return draw && draw->pool_index_inputs && draw->pool_index_inputs->finite &&
        !ex->dc->mo_ovr_on && !ex->dc->sf_mvprev;
}

static int pool_index_bind_layout(VkExec *ex, const VkPipeInfo *info) {
    VkExecGraphicsDraw *draw = graphics_current;
    if (!vk_exec_pool_index_inputs_current(ex, draw) || info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS) return 0;
    const PoolIndexInputs *inputs = draw->pool_index_inputs;
    for (uint32_t i = 0; i < inputs->count; i++) {
        const PoolIndexInput *input = &inputs->values[i];
        int found = 0;
        for (uint32_t j = 0; j < info->n_bindings; j++) {
            const VkPipeBinding *b = &info->bindings[j];
            if (b->res == input->resource && nvn_stage_of(b->stage) == input->stage) {
                found = 1;
                break;
            }
        }
        if (!found) return 0;
        for (uint32_t j = 0; j < input->range_count; j++)
            if (!vk_exec_effects_read_allowed_range(input->ranges[j].range, 0)) return 0;
    }
    return 1;
}

static int pool_index_bind_input(VkExec *ex, int stage, int slot, const GfxShaderRes *resource,
                                  VkDescriptorBufferInfo *out) {
    if (!pool_index_bind_active(ex)) return 0;
    VkExecGraphicsDraw *draw = graphics_current;
    PoolIndexInputs *inputs = draw->pool_index_inputs;
    for (uint32_t i = 0; i < inputs->count; i++) {
        PoolIndexInput *input = &inputs->values[i];
        if (input->stage != stage || input->kind == POOL_INDEX_C0 ||
            (resource ? (input->kind != POOL_INDEX_STORAGE || input->resource != resource) :
                        (input->kind == POOL_INDEX_STORAGE || input->slot != slot))) continue;
        int valid = pool_index_input_current(ex, draw->read_position, input);
        if (input->source) {
            input = input->source;
            valid = valid && pool_index_input_current(ex, draw->read_position, input);
        }
        if (valid && input->kind == POOL_INDEX_INLINE && !input->recorded) {
            VkMemSpanCapture *hold = vk_mem_span_capture_retain(input->native);
            valid = vk_mem_span_record_input(hold, &input->span);
            if (valid) vk_exec_record_native_input_provider(ex, &hold);
            vk_mem_span_capture_release(&hold);
        }
        if (!valid || !input->descriptor.buffer) {
            vk_exec_required_graphics_unavailable(ex, draw->opcode, "finite pool input descriptor changed");
            *out = (VkDescriptorBufferInfo){0};
            return 1;
        }
        if (input->snapshot && !input->recorded_copy) {
            pool_index_snapshot_record(ex->fence, input->snapshot);
            input->recorded_copy = 1;
        }
        input->recorded = 1;
        *out = input->descriptor;
        ex->dc->pb_spoiled = 1;
        return 1;
    }
    return 0;
}



static int graphics_pool_identity_locked(const VkExec *ex, const VkExecPoolGrant *grant) {
    if (!grant->generation || grant->index >= (uint32_t)PL.nsets || grant->scene != ex->fence ||
        grant->pool != ex->tex_pool || grant->scope_lease != vk_exec_texture_registration_scope() ||
        grant->publication != vk_texture_registration_publication()) return 0;
    uint32_t i = grant->index;
    return PL.cur == (int)i && PL.sets[i] == grant->set && PL.cur_fence == grant->scene &&
        PL.set_fence[i] == grant->scene && PL.set_generation[i] == grant->generation &&
        PL.registration_pool == grant->pool && PL.registration_scope == grant->scope &&
        PL.registration_publication == grant->publication && PL.publication[i] &&
        !PL.set_rebuild[i] && !PL.wanted_reconcile && PL.set_synced[i] == PL.logn && !pool_nw &&
        (PL.kinds & grant->kinds) == grant->kinds;
}

static int graphics_pool_grant_read_current(const VkExecPoolGrant *grant) {
    if (!grant->finite) return pool_order_current();
    RcRegistryPosition read=vk_exec_resource_position();
    if (rc_registry_position_compare(read, grant->read) ||
        !rc_registry_position_open(rc_registry_runtime(), read)) return 0;
    const TextureImagePublication *images = PL.publication[grant->index];
    int current = 1;
    vk_texture_lock();
    for (uint32_t i = 0; current && i < grant->indices.count; ++i) {
        uint32_t id = grant->indices.entries[i].slot;
        uint32_t kinds = grant->indices.entries[i].kinds;
        for (uint32_t k = 0; current && k < VK_POOL_KINDS; ++k) if (kinds >> k & 1) {
            uint32_t at = k * VK_POOL_TEX + id;
            VkTextureAliasRead *alias = vk_texture_publication_alias_locked(images, at, PL.image[at]);
            if (alias) current = vk_texture_alias_published_current_locked((int)id, alias, read);
        }
    }
    vk_texture_unlock();
    return current;
}

int vk_exec_pool_grant_current(const VkExec *ex, const VkExecPoolGrant *grant) {
    if (!grant || !grant->held) return 0;
    plat_mutex_lock(&pool_mt);
    int current = graphics_pool_identity_locked(ex, grant) && graphics_pool_grant_read_current(grant);
    plat_mutex_unlock(&pool_mt);
    return current;
}

static void graphics_pool_release_locked(VkExecPoolGrant *grant) {
    uint32_t i = grant->index;
    if (i >= (uint32_t)PL.nsets || !PL.set_prepare_refs[i] || PL.set_generation[i] != grant->generation)
        rt_fatal("vk: prepared bindless publication lifetime changed");
    if (!--PL.set_prepare_refs[i] && PL.set_prefix_complete[i]) pool_release_completed_set((int)i);
    grant->held = 0;
}

void vk_exec_pool_grant_release(VkExecPoolGrant **out) {
    VkExecPoolGrant *grant = *out;
    if (!grant) return;
    *out = NULL;
    if (grant->held) {
        plat_mutex_lock(&pool_mt);
        graphics_pool_release_locked(grant);
        plat_mutex_unlock(&pool_mt);
        vk_texture_registration_scope_end(grant->scope_lease);
    }
    free(grant);
}

VkExecPoolBindScope vk_exec_pool_bind_enter(VkExecPoolBindScope scope) {
    VkExecPoolBindScope old = pool_binding;
    pool_binding = scope;
    return old;
}

static int graphics_pool_layout_matches(const VkExec *ex,const VkExecPoolGrant *grant) {
    if (!grant->finite)
        return vk_texture_pool_gpu_layout_current(PL.publication[grant->index],ex->fbl_img,(uint32_t)ex->nfbl);
    for (uint32_t i=0;i<grant->indices.count;++i) {
        uint32_t id=grant->indices.entries[i].slot, kinds=grant->indices.entries[i].kinds;
        for (uint32_t k=0;k<VK_POOL_KINDS;++k)
            if ((kinds>>k&1) && in_fbl(ex,PL.image[k*VK_POOL_TEX+id])) return 0;
    }
    return 1;
}

static uint64_t pool_finite_native_bindings;

uint64_t vk_exec_pool_probe_finite_bindings(void) {
    return __atomic_load_n(&pool_finite_native_bindings, __ATOMIC_ACQUIRE);
}

static int graphics_pool_bind(VkExec *ex, const VkPipeInfo *info, VkDescriptorSet *out) {
    if (!pool_binding.info) return 0;
    *out = VK_NULL_HANDLE;
    VkExecPoolGrant *grant = pool_binding.grant;
    plat_mutex_lock(&pool_mt);
    int same_info = pool_binding.info == info;
    int held = grant && grant->held;
    int identity = same_info && held && graphics_pool_identity_locked(ex, grant);
    unsigned missing = identity && !grant->finite ? PL.set_registration_gone[grant->index] : 0;
    int layout = identity && !missing && (!grant->finite || graphics_pool_grant_read_current(grant)) &&
        graphics_pool_layout_matches(ex,grant);
    if (layout) {
        vk_texture_publication_use(PL.publication[grant->index]);
        PL.sealed = PL.registration_bound = 1;
        PL.set_prefix_complete[grant->index] = 0;
        if (grant->finite) __atomic_fetch_add(&pool_finite_native_bindings, 1, __ATOMIC_RELAXED);
        *out = grant->set;
    }
    plat_mutex_unlock(&pool_mt);
    if (!*out) vk_exec_required_graphics_unavailable(ex, pool_binding.opcode, "prepared bindless descriptor publication changed");
    return 1;
}

static int graphics_samples_active(void) {
    return graphics_current && !graphics_current->compatibility && graphics_current->sample_count;
}

VkExecGraphicsDraw *vk_exec_graphics_draw_enter(VkExecGraphicsDraw *draw) {
    VkExecGraphicsDraw *old = graphics_current;
    graphics_current = draw;
    return old;
}

void vk_exec_graphics_draw_cancel(VkExecGraphicsDraw **out) {
    VkExecGraphicsDraw *draw = *out;
    if (!draw) return;
    *out = NULL;
    vk_exec_graphics_draw_release_gpa_inputs(draw);
    free(draw);
}

static PFN_vkCmdDrawMeshTasksEXT draw_mesh_fn(void);
static PFN_vkCmdDrawMeshTasksIndirectEXT draw_mesh_ind_fn(void);
static VkExecGraphicsResult mesh_ring_ready(VkExec *ex, int ordered);
static int mesh_ring_entry(VkExec *ex, const p_draw_mesh_ind *d, const VkMemSpan *src, VkDeviceSize *at);
static int restart_for(const VkExec *ex, int prim, int itype);

static int graphics_argument_span(uint64_t address, uint64_t size, uint32_t alignment,
                                  VkMemSpan *span, VkMemSpanCapture **hold) {
    if (*hold) return vk_mem_span_capture_current(*hold, span);
    if (!vk_mem_lookup(address, size, span) || span->offset % alignment) return 0;
    *hold = vk_mem_span_capture(address, size, span);
    return *hold != NULL;
}

static VkExecGraphicsResult graphics_indirect_select(VkExecGraphicsDraw *draw, uint64_t address, uint64_t size) {
    if (draw->indirect_hold)
        return vk_mem_span_capture_current(draw->indirect_hold, &draw->indirect) ?
               VK_EXEC_GRAPHICS_READY : VK_EXEC_GRAPHICS_INVALIDATED;
    if (!address) return VK_EXEC_GRAPHICS_COMPAT;
    RcRegistryResult retained = vk_mem_span_native_input(address, size, 0, &draw->indirect, &draw->indirect_hold);
    if (retained == RC_REGISTRY_UNSUPPORTED)
        return graphics_argument_span(address, size, 4, &draw->indirect, &draw->indirect_hold) ?
               VK_EXEC_GRAPHICS_READY : VK_EXEC_GRAPHICS_COMPAT;
    if (retained != RC_REGISTRY_OK)
        return retained == RC_REGISTRY_STALE ? VK_EXEC_GRAPHICS_INVALIDATED : VK_EXEC_GRAPHICS_UNAVAILABLE;
    if (draw->indirect.offset % 4) {
        vk_mem_span_capture_release(&draw->indirect_hold);
        return VK_EXEC_GRAPHICS_COMPAT;
    }
    draw->exact_indirect = 1;
    return VK_EXEC_GRAPHICS_READY;
}

static void graphics_argument_release(void *opaque) {
    VkMemSpanCapture *hold = opaque;
    vk_mem_span_capture_release(&hold);
}

static void graphics_argument_cancel(void *opaque, int may_have_executed) {
    (void)may_have_executed;
    graphics_argument_release(opaque);
}

static void graphics_argument_record(VkExec *ex, VkMemSpanCapture **hold) {
    vk_completion_add_owned(ex->fence, graphics_argument_release, graphics_argument_cancel, *hold);
    *hold = NULL;
}

void vk_exec_record_native_input_provider(VkExec *ex, VkMemSpanCapture **hold) {
    if (!ex->cb || !ex->fence || vk_exec_recording_fence() != ex->fence)
        rt_fatal("vk: native buffer use requires its active recording scene");
    if (!ex->dc) ex->dc = dc;
    CbRes *resources = cb_res(ex);
    VkMemInputProvider provider = vk_mem_span_take_input_provider(hold);
    if (!provider.pool) rt_fatal("vk: recorded graphics binding had no owned native provider");
    for (int i = 0; i < resources->ninput_providers; i++) {
        const VkMemInputProvider *old = &resources->input_providers[i];
        if (old->pool != provider.pool || old->mirror_incarnation != provider.mirror_incarnation) continue;
        vk_mem_input_provider_release(provider);
        return;
    }
    if (resources->ninput_providers == resources->cinput_providers)
        resources->input_providers = grow(resources->input_providers, &resources->cinput_providers,
                                           sizeof *resources->input_providers);
    resources->input_providers[resources->ninput_providers++] = provider;
}

static int graphics_argument_use(VkExec *ex, uint32_t opcode, uint64_t address, uint64_t size,
                                 VkMemSpan *span, VkMemSpanCapture **hold) {
    if (!vk_mem_resolve(address, size, span) || !vk_mem_span_capture_current(*hold, span)) {
        vk_exec_required_graphics_unavailable(ex, opcode, "retained graphics argument mapping changed");
        return 0;
    }
    graphics_argument_record(ex, hold);
    return 1;
}

static VkExecGraphicsResult graphics_byte_index_select(VkExecGraphicsDraw *draw, const p_draw_idx *indices) {
    if (draw->byte_index_compat) return VK_EXEC_GRAPHICS_COMPAT;
    if (draw->index_hold) {
        if (!vk_mem_span_capture_current(draw->index_hold, &draw->index)) return VK_EXEC_GRAPHICS_INVALIDATED;
    } else {
        RcRegistryResult result = indices->ibuf ?
            vk_mem_span_native_input(indices->ibuf, (uint64_t)indices->count, 0, &draw->index, &draw->index_hold) :
            RC_REGISTRY_UNSUPPORTED;
        if (result == RC_REGISTRY_STALE) return VK_EXEC_GRAPHICS_INVALIDATED;
        if (result != RC_REGISTRY_OK && result != RC_REGISTRY_UNSUPPORTED) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    }
    if (draw->index_hold && !draw->index.alloc) return VK_EXEC_GRAPHICS_READY;
    if (draw->byte_index_qualified) return VK_EXEC_GRAPHICS_INVALIDATED;
    draw->byte_index_compat = 1;
    return VK_EXEC_GRAPHICS_COMPAT;
}

static VkExecGraphicsResult graphics_arguments(VkExec *ex, VkExecGraphicsDraw *draw) {
    const void *payload = draw->payload;
    switch (draw->opcode) {
    case OP_DRAW: {
        const p_draw *d = payload;
        draw->prim = d->prim;
        return d->count > 0 ? VK_EXEC_GRAPHICS_READY : VK_EXEC_GRAPHICS_NOOP;
    }
    case OP_DRAW_IDX: {
        const p_draw_idx *d = payload;
        if (d->count <= 0) return VK_EXEC_GRAPHICS_NOOP;
        if ((unsigned)d->itype > NVN_INDEX_TYPE_UNSIGNED_INT) return VK_EXEC_GRAPHICS_COMPAT;
        uint32_t size = 1u << d->itype;
        if (size == 1) {
            VkExecGraphicsResult result = graphics_byte_index_select(draw, d);
            if (result != VK_EXEC_GRAPHICS_READY) return result;
        } else {
            uint64_t bytes = (uint64_t)d->count * size;
            if (!draw->index_hold) {
                RcRegistryResult selected = vk_mem_span_native_input(d->ibuf, bytes, 0, &draw->index, &draw->index_hold);
                if (selected == RC_REGISTRY_OK) draw->exact_index = 1;
                else if (selected == RC_REGISTRY_STALE) return VK_EXEC_GRAPHICS_INVALIDATED;
                else if (selected == RC_REGISTRY_CAPACITY) return VK_EXEC_GRAPHICS_UNAVAILABLE;
            }
            if (!graphics_argument_span(d->ibuf, bytes, size, &draw->index, &draw->index_hold) ||
                draw->index.offset % size) return VK_EXEC_GRAPHICS_COMPAT;
        }
        draw->prim = d->prim;
        draw->restart = restart_for(ex, d->prim, d->itype);
        return VK_EXEC_GRAPHICS_READY;
    }
    case OP_DRAW_IDX_IND: {
        const p_draw_idx_ind *d = payload;
        if (d->itype != NVN_INDEX_TYPE_UNSIGNED_SHORT && d->itype != NVN_INDEX_TYPE_UNSIGNED_INT)
            return VK_EXEC_GRAPHICS_COMPAT;
        if (!graphics_argument_span(d->ibuf, 1, 1u << d->itype, &draw->index, &draw->index_hold))
            return VK_EXEC_GRAPHICS_COMPAT;
        VkExecGraphicsResult args = graphics_indirect_select(draw, d->ind, sizeof(VkDrawIndexedIndirectCommand));
        if (args != VK_EXEC_GRAPHICS_READY) return args;
        draw->prim = d->prim;
        draw->restart = restart_for(ex, d->prim, d->itype);
        return VK_EXEC_GRAPHICS_READY;
    }
    case OP_DRAW_MESH: case OP_DRAW_MESH_IND: {
        static int enabled = -1;
        if (enabled < 0) enabled = rt_knob("MESH", "1");
        draw->mesh = 1;
        draw->direct_mesh = draw->opcode == OP_DRAW_MESH;
        draw->prim = NVN_DRAW_PRIMITIVE_TRIANGLES;
        if (!enabled || (draw->direct_mesh && !((const p_draw_mesh *)payload)->count))
            return VK_EXEC_GRAPHICS_NOOP;
        if (vk_ctx()->mesh_fallback) return VK_EXEC_GRAPHICS_READY;
        if (draw->direct_mesh)
            return draw_mesh_fn() ? VK_EXEC_GRAPHICS_READY : VK_EXEC_GRAPHICS_COMPAT;
        const p_draw_mesh_ind *d = payload;
        return draw_mesh_ind_fn() ? graphics_indirect_select(draw, d->ind, sizeof(VkDrawMeshTasksIndirectCommandEXT)) :
               VK_EXEC_GRAPHICS_COMPAT;
    }
    default:
        rt_fatal("vk: unexpected graphics opcode %u", draw->opcode);
        return VK_EXEC_GRAPHICS_UNAVAILABLE;
    }
}

static VkExecGraphicsResult graphics_prepare_index_mirror(VkExecGraphicsDraw *draw, VkMemMirrorInputPolicy policy) {
    if (policy == VK_MEM_MIRROR_EXISTING || draw->opcode != OP_DRAW_IDX || draw->exact_index)
        return VK_EXEC_GRAPHICS_READY;
    const p_draw_idx *index = draw->payload;
    if (index->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE) return VK_EXEC_GRAPHICS_READY;
    if (!vk_mem_span_capture_current(draw->index_hold, &draw->index)) return VK_EXEC_GRAPHICS_INVALIDATED;
    uint64_t alignment = 1u << index->itype, bytes = (uint64_t)index->count * alignment;
    VkMemSpan selected;
    VkMemSpanCapture *capture = NULL;
    RcRegistryResult result = vk_mem_span_prepare_native_input(index->ibuf, bytes, 0, policy, &selected, &capture);
    if (result == RC_REGISTRY_STALE) return VK_EXEC_GRAPHICS_INVALIDATED;
    if (result == RC_REGISTRY_CAPACITY) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    if (result == RC_REGISTRY_OK) {
        if (!vk_mem_span_capture_current(draw->index_hold, &draw->index)) {
            vk_mem_span_capture_release(&capture);
            return VK_EXEC_GRAPHICS_INVALIDATED;
        }
        if (selected.offset % alignment) {
            vk_mem_span_capture_release(&capture);
            return VK_EXEC_GRAPHICS_COMPAT;
        }
        vk_mem_span_capture_release(&draw->index_hold);
        draw->index_hold = capture;
        draw->index = selected;
        draw->exact_index = 1;
    }
    return VK_EXEC_GRAPHICS_READY;
}

static uint32_t graphics_vertex_stream_mask(const VkPipeState *state, const VkPipeInfo *info) {
    uint32_t mask = 0;
    for (uint32_t loc = 0; loc < 16; loc++) {
        if (!(info->vs_inputs & (1u << loc))) continue;
        va_st attribute;
        memcpy(&attribute, &state->vattr[loc], sizeof attribute);
        if (attribute.stream < 16 && attribute.fmt && vk_vertex_format(attribute.fmt, NULL) != VK_FORMAT_UNDEFINED)
            mask |= 1u << attribute.stream;
    }
    return mask;
}

static void vk_exec_graphics_vertices_release(GraphicsVertices *vertices) {
    uint32_t count = __builtin_popcount(vertices->used);
    for (uint32_t i = 0; i < count; i++) vk_mem_span_capture_release(&vertices->streams[i].hold);
    free(vertices->streams);
    *vertices = (GraphicsVertices){0};
}

static VkExecGraphicsResult graphics_vertices_select(const VkExec *ex, VkExecGraphicsDraw *draw,
                                                      VkMemMirrorInputPolicy policy) {
    GraphicsVertices *vertices = &draw->vertices;
    if (draw->mesh || vertices->streams) return VK_EXEC_GRAPHICS_READY;
    uint32_t used = graphics_vertex_stream_mask(&draw->state, draw->use.info);
    if (!used) return VK_EXEC_GRAPHICS_READY;
    GraphicsVertex *streams = calloc(__builtin_popcount(used), sizeof *streams);
    if (!streams) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    vertices->streams = streams;
    vertices->used = used;
    for (uint32_t slot = 0; slot < 16; slot++) {
        if (!(used & (1u << slot))) continue;
        GraphicsVertex *vertex = streams++;
        vertex->input = ex->vbuf[slot];
        if (!vertex->input.address) continue;
        RcRegistryResult result = vk_mem_span_prepare_native_input(vertex->input.address, vertex->input.size, 1,
                                                                    policy, &vertex->span, &vertex->hold);
        if (result == RC_REGISTRY_OK) vertices->exact |= 1u << slot;
        else if (result == RC_REGISTRY_STALE || result == RC_REGISTRY_CAPACITY) {
            vk_exec_graphics_vertices_release(vertices);
            return result == RC_REGISTRY_STALE ? VK_EXEC_GRAPHICS_INVALIDATED : VK_EXEC_GRAPHICS_UNAVAILABLE;
        }
    }
    return VK_EXEC_GRAPHICS_READY;
}

static int graphics_vertices_current(const VkExec *ex, const VkExecGraphicsDraw *draw) {
    const GraphicsVertices *vertices = &draw->vertices;
    if (draw->mesh || !draw->use.info) return 1;
    if (memcmp(ex->pipe.vattr, draw->state.vattr, sizeof ex->pipe.vattr) ||
        memcmp(ex->pipe.vstream, draw->state.vstream, sizeof ex->pipe.vstream)) return 0;
    const GraphicsVertex *stream = vertices->streams;
    for (uint32_t b = 0; b < 16; b++) {
        if (!(vertices->used & (1u << b))) continue;
        const GraphicsVertex *vertex = stream++;
        if (vertex->input.address != ex->vbuf[b].address || vertex->input.size != ex->vbuf[b].size ||
            (vertex->hold && !vk_mem_span_capture_current(vertex->hold, &vertex->span))) return 0;
    }
    return 1;
}

static int graphics_vertices_record(VkExec *ex, VkExecGraphicsDraw *draw) {
    if (rc_registry_position_compare(draw->read_position, vk_exec_resource_position())) {
        vk_exec_required_graphics_unavailable(ex, draw->opcode, "retained graphics input reached a different operation");
        return 0;
    }
    GraphicsVertices *vertices = &draw->vertices;
    uint32_t count = __builtin_popcount(vertices->used);
    for (uint32_t i = 0; i < count; i++) {
        GraphicsVertex *vertex = &vertices->streams[i];
        if (vertex->hold && !vk_mem_span_record_input(vertex->hold, &vertex->span)) {
            vk_exec_required_graphics_unavailable(ex, draw->opcode, "retained vertex mapping changed");
            return 0;
        }
    }
    for (uint32_t i = 0; i < count; i++) {
        GraphicsVertex *vertex = &vertices->streams[i];
        if (vertex->hold) vk_exec_record_native_input_provider(ex, &vertex->hold);
    }
    return 1;
}

typedef struct {
    VkExec *ex;
    int stage, present;
    GfxShaderAnswers answers;
    const GfxShader *shader;
} GraphicsStage;

static int graphics_stage_parked(void *opaque) {
    GraphicsStage *stage = opaque;
    int pending = 0;
    do {
        stage->shader = shader_for_resolve_answers_mode(stage->ex, stage->stage, &stage->present,
                                                        &pending, 100, &stage->answers, 0);
        if (vk_sync_stopping() || vk_device_is_lost()) return 0;
    } while (pending);
    return 1;
}

static VkExecGraphicsResult graphics_stage_select(VkExec *ex, const VkPipeState *state, int st,
                                                 int ordered, const GfxShader **out) {
    const uint8_t *ctl, *code;
    uint32_t length;
    *out = NULL;
    if (!find_stage(ex->dc, ex->prog, st, &ctl, &code, &length)) return VK_EXEC_GRAPHICS_READY;
    GraphicsStage stage = {.ex = ex, .stage = st};
    if (st == NVN_STAGE_VS) vk_pipeline_answers(state, &stage.answers, NULL);
    else if (st == NVN_STAGE_FS) vk_pipeline_answers(state, NULL, &stage.answers);
    else shader_answer_local(ctl, &stage.answers);
    uint32_t mask = slot_mask_of(ex->dc, ex->prog->serial, st);
    int known = 1;
    if (mask) vk_texture_lock();
    for (uint32_t slots = mask; slots && known; slots &= slots - 1) {
        int slot = __builtin_ctz(slots);
        uint8_t format;
        known = answer_of_handle(ex->tex[st][slot], 0, &stage.answers.tex_type[slot], &format, !ordered) &&
            answer_of_handle(ex->img[st][slot], 1, &stage.answers.img_type[slot], &stage.answers.img_format[slot], !ordered);
    }
    if (mask) vk_texture_unlock();
    if (!known) return ordered ? VK_EXEC_GRAPHICS_COMPAT : VK_EXEC_GRAPHICS_NEEDS_ORDERED;

    int pending = 0;
    stage.shader = shader_for_resolve_answers_mode(ex, st, &stage.present, &pending, 0, &stage.answers, 1);
    if (pending) {
        if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
        VkSyncProgressResult progressed = vk_exec_graphics_progress_prepare(ex, graphics_stage_parked, &stage);
        if (progressed != VK_SYNC_PROGRESS_COMPLETE) {
            if (progressed == VK_SYNC_PROGRESS_UNAVAILABLE)
                rt_log("vk: required graphics shader cannot park: stage %d program %llu submission %llu operation %llu",
                       st, (unsigned long long)ex->prog->serial, (unsigned long long)ex->fence,
                       (unsigned long long)ex->resource_op);
            return progressed == VK_SYNC_PROGRESS_UNAVAILABLE ? VK_EXEC_GRAPHICS_UNAVAILABLE : VK_EXEC_GRAPHICS_STOPPED;
        }
    }
    *out = stage.shader;
    if (!stage.shader)
        rt_log("vk: required graphics shader unavailable: stage %d program %llu submission %llu operation %llu",
               st, (unsigned long long)ex->prog->serial, (unsigned long long)ex->fence,
               (unsigned long long)ex->resource_op);
    return stage.shader ? VK_EXEC_GRAPHICS_READY : VK_EXEC_GRAPHICS_UNAVAILABLE;
}

static int graphics_inputs_match(const VkExec *ex, uint32_t opcode, const void *payload,
                                 const VkExecGraphicsDraw *draw) {
    return draw && draw->opcode == opcode && draw->payload == payload && draw->scene == ex->fence &&
        !ex->render_disabled && ex->prog == draw->program && ex->prog && ex->prog->serial == draw->program_serial &&
        draw->registration == vk_texture_registration_publication() && draw->tex_serial == ex->tex_serial &&
        draw->texture_pool == ex->tex_pool && draw->sampler_pool == ex->samp_pool;
}

static void graphics_log_identity(const VkExec *ex, uint32_t opcode, const void *payload,
                                  const VkExecGraphicsDraw *draw) {
    if (!draw) {
        rt_log("vk: graphics op %u has no retained input at submission %llu operation %llu", opcode,
               (unsigned long long)ex->fence, (unsigned long long)ex->resource_op);
        return;
    }
    rt_log("vk: graphics input identity changed: op %u/%u payload same %d, scene %llu/%llu, program %llu/%llu, "
           "registration %llu/%llu, texture binding serial %u/%u, same texture/sampler pool %d/%d, disabled %d",
           draw->opcode, opcode, draw->payload == payload, (unsigned long long)draw->scene,
           (unsigned long long)ex->fence, (unsigned long long)draw->program_serial,
           (unsigned long long)(ex->prog ? ex->prog->serial : 0), (unsigned long long)draw->registration,
           (unsigned long long)vk_texture_registration_publication(), draw->tex_serial, ex->tex_serial,
           draw->texture_pool == ex->tex_pool, draw->sampler_pool == ex->samp_pool, ex->render_disabled);
}

static void graphics_log_pass(const VkExec *ex, const VkExecGraphicsDraw *draw, const char *phase) {
    const VkExecGraphicsPassShape *shape = draw->pass ? vk_exec_graphics_pass_shape(draw->pass) : NULL;
    rt_log("vk: graphics %s failed: submission %llu operation %llu op %u program %llu, "
           "retained pass/revision %d/%d, target %ux%u samples %u colors %u open %d feedback %#x, "
           "recorder %ux%u samples %u colors %u open %d feedback %#x",
           phase, (unsigned long long)ex->fence, (unsigned long long)ex->resource_op, draw->opcode,
           (unsigned long long)draw->program_serial, shape != NULL, draw->use.revision != NULL,
           shape ? shape->pass_w : 0, shape ? shape->pass_h : 0, shape ? shape->pass_samples : 0,
           shape ? shape->pass_ncolor : 0, shape ? shape->in_pass : 0, shape ? shape->fbl_mask : 0,
           ex->pass_w, ex->pass_h, ex->pass_samples, ex->pass_ncolor, ex->in_pass, ex->fbl_mask);
}

static int graphics_sample_shape_current(const GraphicsSample *sample) {
    if (sample->alias)
        return vk_texture_alias_sample_current_locked(NVN_HANDLE_TEX(sample->handle), sample->alias);
    if (sample->sample.registration) {
        VkTextureReadKey key = {.registration = sample->sample.registration, .native_slot = sample->sample.native_slot,
                                .canonical = sample->sample.canonical};
        return vk_texture_resolved_receipt_locked(key, sample->image.image, NULL);
    }
    if (!sample->sample.historical)
        return sample->token && token_of(sample->handle) == sample->token &&
            vk_texture_binding_receipt_locked(sample->sample.native_slot, sample->image.image, NULL);
    VkImage exact = VK_NULL_HANDLE;
    return vk_texture_registration_expected_locked(NVN_HANDLE_TEX(sample->handle), &exact) ==
        VK_TEXTURE_REGISTRATION_EXACT && exact == sample->image.image;
}

static VkExecGraphicsResult graphics_sample_admit(const GraphicsSample *sample, int ordered) {
    if (graphics_sample_shape_current(sample)) return VK_EXEC_GRAPHICS_READY;
    if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    if (sample->sample.canonical || sample->sample.historical) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    return VK_EXEC_GRAPHICS_COMPAT;
}

static void graphics_log_sample(const VkExecGraphicsDraw *draw, const GraphicsSample *sample, const char *phase) {
    rt_log("vk: graphics sample %s: op %u submission %llu, stage %d member %d, "
           "logical slot %d native slot %d registration %llu canonical %d historical %d token %llu",
           phase, draw->opcode, (unsigned long long)draw->scene, sample->stage, sample->member,
           NVN_HANDLE_TEX(sample->handle), sample->sample.native_slot, (unsigned long long)sample->sample.registration,
           sample->sample.canonical, sample->sample.historical, (unsigned long long)sample->token);
}

static int graphics_sample_prefix_current(const VkExecGraphicsDraw *draw) {
    for (uint32_t i = 0; i < draw->sample_count; ++i) {
        const GraphicsSample *sample = &draw->samples[i];
        if (graphics_sample_shape_current(sample)) continue;
        graphics_log_sample(draw, sample, "revalidation failed");
        return 0;
    }
    return 1;
}

static void graphics_sample_release(GraphicsSample *sample) {
    vk_texture_alias_read_cancel(sample->alias);
    vk_texture_present_release(sample->hold);
}

static int graphics_prune_samples(VkExecGraphicsDraw *draw, int invalidated) {
    uint32_t kept = 0;
    for (uint32_t i = 0; i < draw->sample_count; ++i) {
        GraphicsSample *sample = &draw->samples[i];
        int keep = sample->seen;
        if (invalidated) {
            vk_texture_lock();
            keep = graphics_sample_shape_current(sample);
            vk_texture_unlock();
        }
        if (keep) draw->samples[kept++] = *sample;
        else graphics_sample_release(sample);
    }
    int changed = kept != draw->sample_count;
    draw->sample_count = kept;
    return changed;
}

int vk_exec_graphics_draw_current(const VkExec *ex, uint32_t opcode, const void *payload,
                                  const VkExecGraphicsDraw *draw) {
    if (!graphics_inputs_match(ex, opcode, payload, draw)) {
        graphics_log_identity(ex, opcode, payload, draw);
        return 0;
    }
    if (draw->pool_index_inputs && draw->pool_index_inputs->finite && !vk_exec_pool_index_inputs_current(ex, draw)) return 0;
    if (graphics_device_inputs_pending(draw) || !device_shader_pointers_current(draw->pointer_sources, draw->pointer_count))
        return 0;
    if (draw->fallback) return mfb_draw_current(ex, draw, 1);
    if (draw->compatibility)
        return !draw->index_hold || vk_mem_span_capture_current(draw->index_hold, &draw->index);
    if (!draw->pass || !draw->use.revision || !vk_exec_graphics_pass_current(ex, draw->pass)) {
        graphics_log_pass(ex, draw, "Ready pass revalidation");
        return 0;
    }
    if (draw->use.info->pool && !vk_exec_pool_grant_current(ex, draw->pool_grant)) return 0;
    int index_current = !draw->index_hold || vk_mem_span_capture_current(draw->index_hold, &draw->index);
    int indirect_current = !draw->indirect_hold || vk_mem_span_capture_current(draw->indirect_hold, &draw->indirect);
    int vertex_current = graphics_vertices_current(ex, draw);
    if (!index_current || !indirect_current || !vertex_current) {
        rt_log("vk: graphics Ready argument revalidation failed: op %u submission %llu operation %llu, "
               "index current %d indirect current %d vertex current %d", opcode, (unsigned long long)ex->fence,
               (unsigned long long)ex->resource_op, index_current, indirect_current, vertex_current);
        return 0;
    }
    if (draw->sample_count) vk_texture_lock();
    int current = graphics_sample_prefix_current(draw);
    if (draw->sample_count) vk_texture_unlock();
    return current;
}

void vk_exec_graphics_draw_release_gpa_inputs(VkExecGraphicsDraw *draw) {
    if (!draw) return;
    graphics_device_pointers_release(draw);
    vk_exec_pool_index_inputs_commit(draw, 0);
    vk_exec_storage_phase_cancel(&draw->storage);
    vk_exec_pool_grant_release(&draw->pool_grant);
    vk_exec_draw_graphics_scratch_finish(&draw->scratch);
    if (draw->fallback) {
        vk_exec_draw_graphics_scratch_finish(&draw->fallback->mesh.scratch);
        vk_exec_draw_graphics_scratch_finish(&draw->fallback->task.scratch);
        vk_exec_draw_graphics_scratch_finish(&draw->fallback->scratch_owner);
        free(draw->fallback);
        draw->fallback = NULL;
    }
    vk_pipeline_graphics_cancel(&draw->wait);
    vk_pipeline_graphics_release(&draw->use);
    vk_exec_graphics_pass_cancel(&draw->pass);
    vk_texture_restore_cancel(draw->sample_restore);
    draw->sample_restore = NULL;
    vk_mem_span_capture_release(&draw->index_hold);
    vk_mem_span_capture_release(&draw->indirect_hold);
    vk_exec_graphics_vertices_release(&draw->vertices);
    for (uint32_t i = 0; i < draw->sample_count; i++) graphics_sample_release(&draw->samples[i]);
    free(draw->samples);
    draw->samples = NULL;
    draw->sample_count = 0;
    draw->feedback_selected = 0;
    draw->state.feedback = 0;
}

int vk_exec_graphics_draw_replan(VkExec *ex, uint32_t opcode, const void *payload, VkExecGraphicsDraw *draw) {
    RcRegistryPosition now = vk_exec_resource_position();
    if (!graphics_inputs_match(ex, opcode, payload, draw) || draw->activated || draw->compatibility ||
        !rc_registry_position_valid(now) || rc_registry_position_compare(draw->read_position, now))
        return 0;
    if (draw->indirect_hold && !vk_mem_span_capture_current(draw->indirect_hold, &draw->indirect)) return 0;
    if (draw->index_hold && !vk_mem_span_capture_current(draw->index_hold, &draw->index)) {
        if (!draw->exact_index) return 0;
        vk_mem_span_capture_release(&draw->index_hold);
        draw->exact_index = 0;
    }

    vk_exec_storage_phase_cancel(&draw->storage);
    if (!device_shader_pointers_current(draw->pointer_sources, draw->pointer_count))
        graphics_device_pointers_release(draw);
    int pass_stale = draw->pass && !vk_exec_graphics_pass_current(ex, draw->pass);
    int samples_stale = graphics_prune_samples(draw, 1);
    if (draw->pool_grant && !vk_exec_pool_grant_current(ex, draw->pool_grant))
        vk_exec_pool_grant_release(&draw->pool_grant);
    if (!draw->fallback && !pass_stale && !samples_stale && graphics_vertices_current(ex, draw)) return 1;
    vk_exec_graphics_vertices_release(&draw->vertices);
    vk_exec_draw_graphics_scratch_finish(&draw->scratch);
    if (draw->fallback) {
        vk_exec_pool_grant_release(&draw->pool_grant);
        vk_exec_draw_graphics_scratch_finish(&draw->fallback->mesh.scratch);
        vk_exec_draw_graphics_scratch_finish(&draw->fallback->task.scratch);
        vk_exec_draw_graphics_scratch_finish(&draw->fallback->scratch_owner);
        free(draw->fallback);
        draw->fallback = NULL;
    }
    vk_pipeline_graphics_cancel(&draw->wait);
    vk_pipeline_graphics_release(&draw->use);
    draw->feedback_selected = 0;
    // Native texture/view answers can affect shader specialization even with unchanged logical bindings.
    draw->state = (VkPipeState){0};
    draw->hud_incomplete = 0;
    if (pass_stale) {
        vk_exec_graphics_pass_cancel(&draw->pass);
        vk_texture_restore_cancel(draw->sample_restore);
        draw->sample_restore = NULL;
    }
    return 1;
}

static const VkTextureSample *graphics_sample(VkExec *ex, const GfxShaderRes *resource, uint64_t handle,
                                               VkTextureSample *out, VkTextureAliasRead **alias) {
    const VkExecGraphicsDraw *draw = graphics_current;
    if (!draw || draw->compatibility) return NULL;
    for (uint32_t i = 0; i < draw->sample_count; i++) {
        const GraphicsSample *sample = &draw->samples[i];
        if (sample->resource != resource || sample->handle != handle) continue;
        *out = sample->sample;
        out->image = &sample->image;
        if (sample->alias) {
            *alias = sample->alias;
            vk_texture_alias_read_use(*alias, ex->fence);
        }
        return out;
    }
    return NULL;
}

static VkExecGraphicsResult graphics_restore_sample(VkExec *ex, VkExecGraphicsDraw *draw, VkTextureSample *sample) {
    const VkTexImage *selected = NULL;
    VkResult failure = VK_SUCCESS;
    VkTextureRestore *restore = draw->sample_restore;
    vk_texture_unlock();
    VkExecRestoreResult result = vk_exec_prepare_texture_restore(ex, restore, vk_texture_sample_restore_current,
                                                                 restore, &selected, &failure);
    vk_texture_lock();
    if (result == VK_EXEC_RESTORE_STOPPED) return VK_EXEC_GRAPHICS_STOPPED;
    if (result == VK_EXEC_RESTORE_FAILED) {
        rt_log("vk: required staged sample restoration failed for texture handle %#llx (%d)",
               (unsigned long long)draw->restore_handle, (int)failure);
        return VK_EXEC_GRAPHICS_UNAVAILABLE;
    }
    if (result != VK_EXEC_RESTORE_READY) {
        rt_log("vk: graphics staged sample has no Ready restore: status %d, slot %d", result,
               NVN_HANDLE_TEX(draw->restore_handle));
        return VK_EXEC_GRAPHICS_UNAVAILABLE;
    }
    VkTextureSampleStatus installed = vk_texture_sample_restore_install_locked(restore, sample);
    if (installed != VK_TEXTURE_SAMPLE_READY || !sample->image || !selected || sample->image->image != selected->image) {
        rt_log("vk: graphics staged sample installation failed: status %d, slot %d", installed,
               NVN_HANDLE_TEX(draw->restore_handle));
        return VK_EXEC_GRAPHICS_UNAVAILABLE;
    }
    return VK_EXEC_GRAPHICS_READY;
}

static VkTextureSampleStatus graphics_sample_query_locked(int native, VkTextureSample *sample) {
    VkTextureSampleStatus status = vk_texture_sample_query_locked(native, sample);
    // The read-only provider fills the image and view. Keep the same exact native slot as the lookup.
    if (status == VK_TEXTURE_SAMPLE_READY) sample->native_slot = native;
    return status;
}

static GraphicsSample *graphics_retained_sample(VkExecGraphicsDraw *draw, const GfxShader *shader,
    const GfxShaderRes *resource, int stage, int member, uint64_t handle) {
    for (uint32_t i = 0; i < draw->sample_count; ++i) {
        GraphicsSample *kept = &draw->samples[i];
        if (kept->shader == shader && kept->resource == resource && kept->stage == stage &&
            kept->member == member && kept->handle == handle) return kept;
    }
    return NULL;
}

static int graphics_sample_wait(VkExec *ex, int logical, RcRegistryPosition attempted,
                                VkExecGpaSampleScope **pending) {
    if (!pending) return 0;
    VkExecGpaSampleScope *scope = vk_exec_gpa_sample_enter(ex, attempted);
    vk_texture_sample_wait_gpa_locked(ex, logical);
    if (vk_exec_gpa_sample_leave(scope)) {
        *pending = scope;
        return 1;
    }
    vk_exec_gpa_sample_cancel(scope);
    return 0;
}

static GraphicsSample *graphics_keep_sample(VkExecGraphicsDraw *draw, GraphicsSample sample) {
    uint32_t count = draw->sample_count;
    GraphicsSample *grown = realloc(draw->samples, ((size_t)count + 1) * sizeof *grown);
    if (!grown) rt_fatal("vk: allocating graphics sample selection");
    draw->samples = grown;
    sample.sample.image = NULL;
    grown[count] = sample;
    draw->sample_count++;
    return &grown[count];
}

static int graphics_alias_samples_current(void *opaque) {
    vk_texture_lock();
    int current = graphics_sample_prefix_current(opaque);
    vk_texture_unlock();
    return current;
}

static VkExecGraphicsResult graphics_prepare_alias_samples(VkExec *ex, VkExecGraphicsDraw *draw) {
    VkTextureAliasRead *aliases[VK_EXEC_ALIAS_READ_LIMIT];
    const VkTexImage *images[VK_EXEC_ALIAS_READ_LIMIT];
    GraphicsSample *pending[VK_EXEC_ALIAS_READ_LIMIT];
    uint32_t count = 0;
    for (uint32_t i = 0; i < draw->sample_count; ++i) {
        GraphicsSample *sample = &draw->samples[i];
        if (!sample->seen || !sample->alias || sample->image.image) continue;
        if (count == VK_EXEC_ALIAS_READ_LIMIT) return VK_EXEC_GRAPHICS_UNAVAILABLE;
        pending[count] = sample;
        aliases[count++] = sample->alias;
    }
    if (!count) return VK_EXEC_GRAPHICS_READY;
    vk_texture_unlock();
    VkExecRestoreResult outcome = vk_exec_prepare_alias_texture_read(ex, aliases, count,
        graphics_alias_samples_current, draw, images);
    vk_texture_lock();
    if (outcome == VK_EXEC_RESTORE_STOPPED) return VK_EXEC_GRAPHICS_STOPPED;
    if (outcome != VK_EXEC_RESTORE_READY) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    for (uint32_t i = 0; i < count; ++i) {
        GraphicsSample *sample = pending[i];
        sample->image = *images[i];
        if (!alias_sample_view_locked(sample->alias, &sample->image, &sample->sample.view,
                                      sample->sample.has_view, sample->resource->type)) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    }
    return draw->pass && !vk_exec_graphics_pass_current(ex, draw->pass)
        ? VK_EXEC_GRAPHICS_INVALIDATED : VK_EXEC_GRAPHICS_READY;
}

static VkExecGraphicsResult graphics_stage_samples(VkExec *ex, VkExecGraphicsDraw *draw,
    const VkExecGraphicsPassShape *shape, const GfxShader *shader, int stage, int nvn_stage, int ordered,
    RcRegistryPosition attempted, VkExecGpaSampleScope **pending, uint32_t *overlap) {
    const GfxShaderRes *resources;
    int n = gfx_shader_resources(shader, GFX_RES_TEX, &resources);
    for (int r = 0; r < n; ++r) {
        const GfxShaderRes *resource = &resources[r];
        if (resource->pool || resource->slot < 0 || resource->slot >= 128) continue;
        int count = resource->count ? resource->count : 1;
        if (count > 128 - resource->slot) count = 128 - resource->slot;
        for (int k = 0; k < count; ++k) {
            uint64_t handle = ex->tex[nvn_stage][resource->slot + k];
            int restoring = draw->sample_restore && shader == draw->restore_shader && stage == draw->restore_stage &&
                resource == draw->restore_resource && k == draw->restore_member;
            if (restoring && handle != draw->restore_handle) return VK_EXEC_GRAPHICS_UNAVAILABLE;
            if (!handle) continue;
            GraphicsSample *kept = graphics_retained_sample(draw, shader, resource, stage, k, handle);
            if (kept) {
                kept->seen = 1;
            } else {
                int logical = NVN_HANDLE_TEX(handle);
                VkTextureSample sample = {0};
                int historical = vk_texture_registration_expected_locked(logical, NULL);
                int native = registered_slot_locked(logical);
                if (!restoring && (historical == VK_TEXTURE_REGISTRATION_ABSENT || (!historical && native < 0)))
                    continue;
                VkTextureAliasRead *alias = NULL;
                VkTexImage alias_shape;
                int composed = restoring || historical ? 0 :
                    vk_texture_alias_sample_capture_locked(logical, &alias, &sample, &alias_shape, 0);
                if (composed < 0) return ordered ? VK_EXEC_GRAPHICS_UNAVAILABLE : VK_EXEC_GRAPHICS_NEEDS_ORDERED;
                if (composed > 0) {
                    if (!ordered) {
                        vk_texture_alias_read_cancel(alias);
                        return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
                    }
                    graphics_keep_sample(draw, (GraphicsSample){.shader = shader, .resource = resource, .stage = stage,
                        .member = k, .handle = handle, .token = token_of(handle), .sample = sample,
                        .alias = alias, .image = alias_shape, .seen = 1});
                    continue;
                }
                VkTextureSampleStatus status = VK_TEXTURE_SAMPLE_FALLBACK;
                if (!restoring && !historical && !resource->exact) status = graphics_sample_query_locked(native, &sample);
                if (!draw->sample_restore && status == VK_TEXTURE_SAMPLE_PREPARE && !historical && !resource->exact) {
                    draw->sample_restore = vk_texture_sample_restore_capture_locked(logical);
                    if (draw->sample_restore) {
                        draw->restore_shader = shader;
                        draw->restore_handle = handle;
                        draw->restore_stage = stage;
                        draw->restore_resource = resource;
                        draw->restore_member = k;
                        restoring = 1;
                    }
                }
                if (restoring) {
                    if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
                    VkExecGraphicsResult outcome = graphics_restore_sample(ex, draw, &sample);
                    if (outcome != VK_EXEC_GRAPHICS_READY) return outcome;
                    status = VK_TEXTURE_SAMPLE_READY;
                } else if (ordered && status != VK_TEXTURE_SAMPLE_READY) {
                    status = vk_texture_resolve_sample_locked(logical,
                        VK_TEXTURE_READ_REQUIRED | (resource->exact ? VK_TEXTURE_READ_FORCE_COMPAT : 0), &sample);
                }
                if (status == VK_TEXTURE_SAMPLE_ABSENT) continue;
                if (status == VK_TEXTURE_SAMPLE_CANONICAL_REFUSED || status == VK_TEXTURE_SAMPLE_GONE) {
                    if (status == VK_TEXTURE_SAMPLE_CANONICAL_REFUSED &&
                        graphics_sample_wait(ex, logical, attempted, pending)) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
                    rt_log("vk: required graphics sample unavailable: status %d stage %d logical slot %d",
                           status, stage, logical);
                    return ordered ? VK_EXEC_GRAPHICS_UNAVAILABLE : VK_EXEC_GRAPHICS_NEEDS_ORDERED;
                }
                if (status != VK_TEXTURE_SAMPLE_READY || !sample.image ||
                    (resource->exact && sample.image->skip) ||
                    (res_view_type(resource->type) == VK_IMAGE_VIEW_TYPE_3D && sample.image->type == VK_IMAGE_TYPE_2D))
                    return ordered ? VK_EXEC_GRAPHICS_COMPAT : VK_EXEC_GRAPHICS_NEEDS_ORDERED;

                GraphicsSample selected = {.shader = shader, .resource = resource, .stage = stage, .member = k,
                    .handle = handle, .token = token_of(handle), .sample = sample, .image = *sample.image, .seen = 1};
                VkExecGraphicsResult outcome = graphics_sample_admit(&selected, ordered);
                if (outcome == VK_EXEC_GRAPHICS_UNAVAILABLE && sample.canonical && !sample.historical && !restoring) {
                    status = vk_texture_sample_prepare_locked(native, &sample);
                    if (status == VK_TEXTURE_SAMPLE_READY && sample.canonical && sample.image) {
                        selected.sample = sample;
                        selected.image = *sample.image;
                        outcome = graphics_sample_admit(&selected, ordered);
                    }
                }
                if (outcome != VK_EXEC_GRAPHICS_READY) {
                    if (outcome == VK_EXEC_GRAPHICS_UNAVAILABLE) {
                        if (!restoring && graphics_sample_wait(ex, logical, attempted, pending))
                            return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
                        graphics_log_sample(draw, &selected, "has no exact admission receipt");
                    }
                    return outcome;
                }
                selected.hold = sample.historical ? NULL :
                    vk_texture_present_retain_image(sample.image, sample.image->image);
                if (!selected.hold && !sample.historical) {
                    if (ordered && (sample.canonical || restoring)) {
                        graphics_log_sample(draw, &selected, "has no exact native owner");
                        return VK_EXEC_GRAPHICS_UNAVAILABLE;
                    }
                    return ordered ? VK_EXEC_GRAPHICS_COMPAT : VK_EXEC_GRAPHICS_NEEDS_ORDERED;
                }
                kept = graphics_keep_sample(draw, selected);
                if (restoring) {
                    // Keep the installed native owner after retiring this operation's restore.
                    VkTextureRestore *installed = draw->sample_restore;
                    draw->sample_restore = NULL;
                    vk_texture_unlock();
                    vk_texture_restore_cancel(installed);
                    vk_texture_lock();
                    if (!graphics_sample_prefix_current(draw)) return VK_EXEC_GRAPHICS_INVALIDATED;
                }
            }
            ViewKey key;
            if (!kept->alias && nvn_stage == NVN_STAGE_FS && vk_ctx()->feedback != VK_FEEDBACK_OFF &&
                texture_view_key(&kept->image, &kept->sample.view, kept->sample.has_view, resource->type, 0, &key)) {
                SubRange range = {key.image, key.level0, key.level0 + key.levels, key.layer0, key.layer0 + key.layers};
                *overlap |= feedback_overlap(shape->color, &shape->depth, shape->pass_ncolor, &range);
            }
        }
    }
    return VK_EXEC_GRAPHICS_READY;
}

static VkExecGraphicsResult graphics_feedback_select(VkExec *ex, VkExecGraphicsDraw *draw,
    const VkExecGraphicsPassShape *shape, int ordered, RcRegistryPosition attempted, VkExecGpaSampleScope **pending) {
    int mode = vk_ctx()->feedback;
    if (vk_dlaa_swap_img || shape->tonemap_extent.width)
        return ordered ? VK_EXEC_GRAPHICS_COMPAT : VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    const GfxShader *const shaders[] = {draw->state.vs, draw->state.ts, draw->state.fs};
    const int stages[] = {draw->mesh ? NVN_STAGE_MESH : NVN_STAGE_VS, NVN_STAGE_TASK, NVN_STAGE_FS};
    uint32_t overlap = 0;
    for (uint32_t i = 0; i < draw->sample_count; ++i) draw->samples[i].seen = 0;
    vk_texture_lock();
    VkExecGraphicsResult outcome = graphics_sample_prefix_current(draw) ?
        VK_EXEC_GRAPHICS_READY : VK_EXEC_GRAPHICS_INVALIDATED;
    for (int stage = 0; stage < 3 && outcome == VK_EXEC_GRAPHICS_READY; ++stage) {
        if (!shaders[stage]) continue;
        outcome = graphics_stage_samples(ex, draw, shape, shaders[stage], stage, stages[stage], ordered,
                                         attempted, pending, &overlap);
    }
    if (outcome == VK_EXEC_GRAPHICS_READY)
        outcome = graphics_prepare_alias_samples(ex, draw);
    if (outcome == VK_EXEC_GRAPHICS_READY && !graphics_sample_prefix_current(draw))
        outcome = VK_EXEC_GRAPHICS_INVALIDATED;
    vk_texture_unlock();
    if (outcome != VK_EXEC_GRAPHICS_READY) return outcome;
    if (draw->sample_restore) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    graphics_prune_samples(draw, 0);
    if (overlap && !ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    int reopen = !shape->in_pass || draw->opcode == OP_DRAW_MESH_IND;
    draw->feedback = feedback_plan_shape(shape->color, &shape->depth, shape->pass_ncolor, overlap,
        shape->feedback_dirty, shape->fbl_mask, reopen, shape->tonemap_extent.width != 0, mode);
    if (draw->feedback.restart) return VK_EXEC_GRAPHICS_COMPAT;
    uint32_t mask = draw->feedback.sampled & draw->feedback.layouts;
    draw->state.feedback = (uint8_t)((mask & 0xff ? 1 : 0) | (mask & 0x100 ? 2 : 0));
    return VK_EXEC_GRAPHICS_READY;
}

typedef struct {
    VkExecGraphicsDraw *draw;
    VkGraphicsPipelineResult result;
    VkGraphicsPipelineFailure failure;
} GraphicsCompiler;

static int graphics_pipeline_parked(void *opaque) {
    GraphicsCompiler *compiler = opaque;
    VkExecGraphicsDraw *draw = compiler->draw;
    do {
        compiler->result = vk_pipeline_graphics_prepare(&draw->state, 1, &draw->wait, &draw->use, &compiler->failure);
        if (compiler->result != VK_GRAPHICS_PENDING) return compiler->result != VK_GRAPHICS_STOPPED;
    } while (draw->wait && vk_pipeline_graphics_wait(draw->wait));
    compiler->result = VK_GRAPHICS_STOPPED;
    return 0;
}

static VkExecGraphicsResult graphics_pipeline_ready(VkExec *ex, VkExecGraphicsDraw *draw, int ordered) {
    if (draw->use.revision) return VK_EXEC_GRAPHICS_READY;
    GraphicsCompiler compiler = {.draw = draw};
    compiler.result = vk_pipeline_graphics_prepare(&draw->state, 0, &draw->wait, &draw->use, &compiler.failure);
    if (compiler.result == VK_GRAPHICS_PENDING) {
        if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
        VkSyncProgressResult progress = vk_exec_graphics_progress_prepare(ex, graphics_pipeline_parked, &compiler);
        if (progress != VK_SYNC_PROGRESS_COMPLETE) {
            if (progress == VK_SYNC_PROGRESS_UNAVAILABLE)
                rt_log("vk: required graphics pipeline cannot park: op %u program %llu", draw->opcode,
                       (unsigned long long)draw->program_serial);
            return progress == VK_SYNC_PROGRESS_UNAVAILABLE ? VK_EXEC_GRAPHICS_UNAVAILABLE : VK_EXEC_GRAPHICS_STOPPED;
        }
    }
    if (compiler.result == VK_GRAPHICS_READY)
        return draw->use.info->pool && !pool_on() ? VK_EXEC_GRAPHICS_NOOP : VK_EXEC_GRAPHICS_READY;
    if (compiler.result == VK_GRAPHICS_STOPPED) return VK_EXEC_GRAPHICS_STOPPED;
    rt_log("vk: required graphics pipeline preparation failed for program %llu, op %u (%s, VkResult %d)",
        (unsigned long long)draw->program_serial, draw->opcode,
        compiler.failure.reason ? compiler.failure.reason : "unsupported pipeline", compiler.failure.error);
    return VK_EXEC_GRAPHICS_UNAVAILABLE;
}

uint32_t vk_exec_pool_shader_kinds(const GfxShader *shader) {
    if (!shader) return 0;
    const GfxShaderRes *resources;
    int count = gfx_shader_resources(shader, GFX_RES_TEX, &resources);
    uint32_t kinds = 0;
    for (int i = 0; i < count; i++) if (resources[i].pool == 1)
        for (uint32_t k = 0; k < VK_POOL_KINDS; k++)
            if (resources[i].type == pool_kind_type(k)) kinds |= 1u << k;
    return kinds;
}

static VkExecPoolGrant graphics_pool_snapshot(VkExec *ex, uint32_t kinds) {
    // The selector's relative scope token can change when a later registration publishes. A prepared
    // read keeps the same retained command-visible horizon and physical set in either selector mode.
    return (VkExecPoolGrant){.set = PL.set, .scope_lease = vk_exec_texture_registration_scope(),
        .scene = ex->fence, .generation = PL.set_generation[PL.cur],
        .pool = ex->tex_pool, .scope = PL.registration_scope, .publication = PL.registration_publication,
        .index = (uint32_t)PL.cur, .kinds = kinds};
}

static int graphics_pool_restore_current(void *opaque) {
    GraphicsPoolRestore *request = opaque;
    plat_mutex_lock(&pool_mt);
    int current = graphics_pool_identity_locked(request->ex, &request->base) &&
        !rc_registry_position_compare(request->read, vk_exec_resource_position()) &&
        PL.registration_gone[request->logical] == POOL_SOURCE_RESTORE &&
        vk_texture_sample_restore_current(request->restore);
    plat_mutex_unlock(&pool_mt);
    return current;
}

static VkExecGraphicsResult graphics_pool_restore_member(GraphicsPoolRestore *request) {
    VkExec *ex = request->ex;
    const VkTexImage *staged = NULL;
    VkResult failure = VK_SUCCESS;
    VkExecRestoreResult result = vk_exec_prepare_texture_restore(ex, request->restore, graphics_pool_restore_current,
        request, &staged, &failure);
    if (result == VK_EXEC_RESTORE_STOPPED) return VK_EXEC_GRAPHICS_STOPPED;
    if (result != VK_EXEC_RESTORE_READY) {
        rt_log("vk: staged bindless sample unavailable: pool %llu member %u, status %d (VkResult %d)",
               (unsigned long long)request->base.pool, request->logical, result, failure);
        return VK_EXEC_GRAPHICS_UNAVAILABLE;
    }
    plat_mutex_lock(&pool_mt);
    vk_texture_lock();
    uint32_t id = request->logical;
    VkTextureSample sample;
    int ready = graphics_pool_identity_locked(ex, &request->base) &&
        !rc_registry_position_compare(request->read, vk_exec_resource_position()) &&
        vk_texture_sample_restore_install_locked(request->restore, &sample) == VK_TEXTURE_SAMPLE_READY &&
        sample.image->image == staged->image;
    if (ready) {
        uint64_t token = pool_slot_token((int)id);
        vk_texture_pool_ctx(1);
        ready = pool_fill(ex, id, PL.kinds, token) && !vk_texture_deferred();
        vk_texture_pool_ctx(0);
        for (uint32_t k = 0; ready && k < VK_POOL_KINDS; k++) if (request->restored_kinds >> k & 1)
            ready = PL.image[(size_t)k * VK_POOL_TEX + id] == staged->image;
        if (ready) {
            PL.tok[id] = token;
            pool_defer[id] = 0;
            vk_pool_retry_remove(&pool_retry, id);
        }
        // No draw has this publication yet. If an exact view failed, settle the queued writes for cleanup
        // while still withholding the grant from the required draw.
        pool_flush();
        PL.set_synced[PL.cur] = PL.logn;
    }
    vk_texture_unlock();
    plat_mutex_unlock(&pool_mt);
    return ready ? VK_EXEC_GRAPHICS_READY : VK_EXEC_GRAPHICS_UNAVAILABLE;
}

static VkExecGraphicsResult graphics_pool_missing(VkExec *ex, uint32_t id, uint8_t reason,
                                                 RcRegistryPosition attempted, VkExecGpaSampleScope **pending) {
    if (reason == POOL_SOURCE_REFUSED) {
        if (pending) {
            VkExecGpaSampleScope *scope = vk_exec_gpa_sample_enter(ex, attempted);
            vk_texture_lock();
            vk_texture_sample_wait_gpa_locked(ex, (int)id);
            vk_texture_unlock();
            if (vk_exec_gpa_sample_leave(scope)) {
                *pending = scope;
                return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
            }
            vk_exec_gpa_sample_cancel(scope);
        } else {
            // A regular compatibility draw reaches the exact key after its unrecorded declaration. The
            // enclosing ordered walker may already own a positioned GPA preparation scope for that op.
            vk_texture_lock();
            int waiting = vk_texture_sample_wait_gpa_locked(ex, (int)id);
            vk_texture_unlock();
            if (waiting) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
        }
        vk_exec_sample_source_refused(ex, -(int)(id + 1));
    } else if (reason == POOL_MISSING_HISTORY) {
        vk_exec_registration_gone(ex, -(int)(id + 1));
    }
    return VK_EXEC_GRAPHICS_UNAVAILABLE;
}

enum {
    POOL_EXACT_READY, POOL_EXACT_SET, POOL_EXACT_TOKEN, POOL_EXACT_REGISTERED_MISSING, POOL_EXACT_VIEW,
    POOL_EXACT_ABSENT_IMAGE, POOL_EXACT_IMAGE, POOL_EXACT_HISTORY, POOL_EXACT_NATIVE, POOL_EXACT_SOURCE,
    POOL_EXACT_OWNER, POOL_EXACT_EDGE, POOL_EXACT_READ
};

static unsigned pool_selected_member_status(uint32_t id,uint32_t kinds,uint32_t *failed_kind) {
    *failed_kind=UINT32_MAX;
    const TextureImagePublication *images=pool_member_installed_images();
    if (!images) return POOL_EXACT_SET;
    if (PL.registration_gone[id]) return POOL_EXACT_REGISTERED_MISSING;
    VkImage historical_image;
    int history=vk_texture_registration_expected_locked((int)id,&historical_image);
    // An unregistered slot in the retained horizon has no live token. Another thread can register
    // against a newer horizon while this immutable descriptor set still legitimately names absence.
    uint64_t installed = PL.tok[id];
    uint64_t current = history == VK_TEXTURE_REGISTRATION_ABSENT ? 0 : pool_slot_token(id);
    int address_advanced = current != installed;
    if (address_advanced && (!current || !installed || current >> 32 != installed >> 32 ||
                             history != VK_TEXTURE_REGISTRATION_CURRENT)) return POOL_EXACT_TOKEN;
    const PoolSlot *slot=&PL.ps[id];
    for (uint32_t k=0;k<VK_POOL_KINDS;++k) if (kinds>>k&1) {
        uint32_t at=k*VK_POOL_TEX+id;
        VkImage image=PL.image[at];
        *failed_kind=k;
        if (!PL.view[at]) return POOL_EXACT_VIEW;
        if (history==VK_TEXTURE_REGISTRATION_ABSENT) {
            uint16_t type=pool_kind_type(k);
            int standin=dummy_index(res_view_type(type),(type&0x200)!=0);
            if (image || PL.view[at]!=Z.img[standin].view) return POOL_EXACT_ABSENT_IMAGE;
            continue;
        }
        if (!image) return POOL_EXACT_IMAGE;
        if (history==VK_TEXTURE_REGISTRATION_GONE) return POOL_EXACT_HISTORY;
        if (history==VK_TEXTURE_REGISTRATION_EXACT) {
            // Retained exact flat-3D copies still use their existing ordered compatibility selector.
            if (image!=historical_image) return POOL_EXACT_HISTORY;
            if (!vk_texture_publication_contains_image_locked(images,at,image)) return POOL_EXACT_OWNER;
            continue;
        }
        VkTextureAliasRead *alias = vk_texture_publication_alias_locked(images, at, image);
        if (!alias && (address_advanced || PL.finite_reconcile)) {
            // A prior finite update may have kept an unselected view. Verify the current receiver's
            // actual typed interpretation before using it, even if another kind advanced the slot token.
            VkTexImage source;
            view_t view;
            int has_view;
            ViewKey key;
            if (!vk_texture_pool_current_view_locked(images, at, (int)id, image, &source, &view, &has_view) ||
                !texture_view_key(&source, &view, has_view, pool_kind_type(k), 0, &key) ||
                (VkImageView)nvn_hm_get(&view_of, &key) != PL.view[at]) return POOL_EXACT_TOKEN;
        }
        RcRegistryPosition edge={0};
        int native=pool_gpu_binding(id,k,image,&edge);
        if (native<0) return POOL_EXACT_NATIVE;
        if (!native) {
            int proof=slot->selected.registration && (slot->selected_kinds>>k&1) ?
                pool_selected_schedule(slot,at,&edge) :
                vk_texture_binding_schedule_locked(pool_native_slot((int)id),image,&edge);
            if (!proof) return POOL_EXACT_SOURCE;
        }
        if (!vk_texture_publication_contains_image_locked(images,at,image)) return POOL_EXACT_OWNER;
        if (edge.scene && rc_registry_position_compare(vk_exec_resource_position(),edge)>=0) return POOL_EXACT_EDGE;
    }
    *failed_kind=UINT32_MAX;
    return POOL_EXACT_READY;
}

// Called with the physical descriptor publication locked. A separately advancing host writer must
// not leave a certificate assembled from different authority states.
static int pool_selected_members_current(const VkExecPoolIndices *indices, RcRegistryPosition read) {
    RcRegistry *registry = rc_registry_runtime();
    uint64_t authority = rc_registry_authority_epoch(registry);
    uint64_t mapping = mem_mapping_serial(), protection = mem_protection_serial();
    int current = authority && mapping && protection && rc_registry_position_open(registry, read);
    vk_texture_lock();
    for (uint32_t i = 0; current && i < indices->count; i++) {
        uint32_t failed_kind;
        current = pool_selected_member_status(indices->entries[i].slot, indices->entries[i].kinds,
                                              &failed_kind) == POOL_EXACT_READY;
    }
    current &= authority == rc_registry_authority_epoch(registry) && mapping == mem_mapping_serial() &&
        protection == mem_protection_serial() && rc_registry_position_open(registry, read);
    vk_texture_unlock();
    return current;
}

static VkExecPoolGrant *pool_hold_grant_locked(VkExecPoolGrant base, const VkExecPoolIndices *indices,
                                              RcRegistryPosition read) {
    if (PL.set_prepare_refs[base.index] == UINT32_MAX) rt_fatal("vk: prepared bindless set reference overflow");
    VkExecPoolGrant *grant = malloc(sizeof *grant);
    if (!grant) rt_fatal("vk: allocating bindless preparation receipt");
    *grant = base;
    vk_texture_registration_scope_retain(grant->scope_lease);
    grant->held = 1;
    if (indices) {
        grant->finite = 1;
        grant->read = read;
        grant->indices = *indices;
    }
    PL.set_prepare_refs[base.index]++;
    return grant;
}

static int graphics_pool_alias_reads_current(void *opaque) {
    const PoolAliases *aliases = opaque;
    vk_texture_lock();
    int exact = !aliases->refused;
    for (uint32_t i = 0; exact && i < aliases->count; ++i)
        exact = vk_texture_alias_sample_current_locked((int)aliases->members[i].slot, aliases->members[i].read);
    vk_texture_unlock();
    return exact;
}

static VkExecGraphicsResult graphics_pool_alias_prepare(VkExec *ex, PoolAliases *aliases) {
    VkTextureAliasRead *reads[VK_EXEC_ALIAS_READ_LIMIT];
    const VkTexImage *images[VK_EXEC_ALIAS_READ_LIMIT];
    PoolAliasMember *members[VK_EXEC_ALIAS_READ_LIMIT];
    uint32_t count = 0;
    if (aliases->refused) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    for (uint32_t i = 0; i < aliases->count; ++i) {
        PoolAliasMember *member = &aliases->members[i];
        if (member->image.image) continue;
        members[count] = member;
        reads[count++] = member->read;
    }
    if (!count) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    VkExecRestoreResult result = vk_exec_prepare_alias_texture_read(ex, reads, count, graphics_pool_alias_reads_current,
                                                                   aliases, images);
    if (result == VK_EXEC_RESTORE_STOPPED) return VK_EXEC_GRAPHICS_STOPPED;
    if (result != VK_EXEC_RESTORE_READY) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    for (uint32_t i = 0; i < count; i++) members[i]->image = *images[i];
    return VK_EXEC_GRAPHICS_READY;
}

static void graphics_pool_plan_dynamic_alias(int logical, const VkTextureSample *sample, void *opaque) {
    GraphicsPoolRestore *request = opaque;
    if (request->aliases->refused || pool_alias_member(request->aliases, (uint32_t)logical)) return;
    const TextureImagePublication *images = pool_member_installed_images();
    uint32_t needed = 0;
    int stale_reconstruction = 0;
    for (uint32_t k = 0; k < VK_POOL_KINDS; ++k) if (request->kinds >> k & 1) {
        ViewKey key;
        if (!texture_view_key(sample->image, &sample->view, sample->has_view, pool_kind_type(k), 0, &key)) continue;
        const uint32_t index = k * VK_POOL_TEX + logical;
        const VkImage image = PL.image[index];
        VkTextureAliasRead *alias = vk_texture_publication_alias_locked(images, index, image);
        if (alias && vk_texture_alias_published_current_locked(logical, alias, request->read)) continue;
        needed |= 1u << k;
        stale_reconstruction |= alias != NULL;
    }
    if (needed) pool_need_alias_locked(request, (uint32_t)logical, (uint32_t)__builtin_ctz(needed), stale_reconstruction);
}

static int graphics_pool_alias_pending(const PoolAliases *aliases) {
    for (uint32_t i = 0; i < aliases->count; ++i)
        if (!aliases->members[i].installed) return 1;
    return 0;
}

static int graphics_pool_alias_install(GraphicsPoolRestore *request) {
    PoolAliases *aliases = request->aliases;
    if (PL.sealed || PL.registration_bound || PL.set_prepare_refs[PL.cur]) return 0;
    vk_texture_lock();
    int exact = 1;
    VkImageView views[VK_EXEC_ALIAS_READ_LIMIT][VK_POOL_KINDS] = {{0}};
    for (uint32_t i = 0; exact && i < aliases->count; ++i) {
        PoolAliasMember *member = &aliases->members[i];
        if (!member->image.image || !vk_texture_alias_sample_current_locked((int)member->slot, member->read)) {
            exact = 0;
            break;
        }
        for (uint32_t k = 0; exact && k < VK_POOL_KINDS; ++k) if (member->kinds >> k & 1) {
            views[i][k] = alias_sample_view_locked(member->read, &member->image, &member->sample.view,
                                                  member->sample.has_view, pool_kind_type(k));
            exact = views[i][k] != VK_NULL_HANDLE;
        }
    }
    if (exact) for (uint32_t i = 0; i < aliases->count; ++i) {
        PoolAliasMember *member = &aliases->members[i];
        const uint32_t id = member->slot;
        pool_association_detach(id);
        pool_member_invalidate(id);
        PL.ps[id].stamp = PL.ps[id].fmask = 0;
        PL.ps[id].selected = (VkTextureReadKey){.registration = member->sample.registration,
                                               .native_slot = member->sample.native_slot};
        PL.ps[id].selected_kinds = member->kinds;
        PL.tok[id] = pool_slot_token((int)id);
        pool_sample_availability(id, 0);
        for (uint32_t k = 0; k < VK_POOL_KINDS; ++k)
            if (views[i][k]) pool_set_image(k, id, member->image.image, views[i][k]);
        member->installed = 1;
    }
    if (exact) {
        pool_flush();
        PL.set_synced[PL.cur] = PL.logn;
        if (PL.set_registration_gone[PL.cur] && !PL.registration_gone[PL.set_registration_gone[PL.cur] - 1]) {
            PL.set_registration_gone[PL.cur] = 0;
            PL.set_registration_missing[PL.cur] = 0;
            if (PL.registration_gone_count)
                for (uint32_t id = 0; id < (uint32_t)PL.registration_live; ++id) if (PL.registration_gone[id]) {
                    PL.set_registration_gone[PL.cur] = id + 1;
                    PL.set_registration_missing[PL.cur] = PL.registration_gone[id];
                    break;
                }
        }
    }
    vk_texture_unlock();
    return exact;
}

static VkExecGraphicsResult pool_prepare_indices(VkExec *ex, uint32_t kinds, VkExecPoolGrant **out,
    int ordered, int allow_prefix, RcRegistryPosition attempted, VkExecGpaSampleScope **pending,
    VkExecGraphicsPass *pass, const VkExecPoolIndices *indices) {
    if (*out && ((*out)->kinds & kinds) == kinds &&
        (!(*out)->finite || (indices && (*out)->indices.count == indices->count &&
           !memcmp((*out)->indices.entries, indices->entries, indices->count * sizeof indices->entries[0]))) &&
        vk_exec_pool_grant_current(ex, *out)) return VK_EXEC_GRAPHICS_READY;
    if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    vk_exec_pool_grant_release(out);
    fixed_require();
    VkDescriptorSetLayout layout = vk_pool_set_layout();
    if (!layout || !PL.nsets) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    uint64_t waited_scene = 0;
    uint32_t restored = 0, last = UINT32_MAX;
    int covered_prefix = 0;
    PoolAliases aliases __attribute__((cleanup(pool_aliases_cancel))) = {0};
    for (;;) {
        if (vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed()) return VK_EXEC_GRAPHICS_STOPPED;
        RcRegistryPosition read = vk_exec_resource_position();
        if (!rc_registry_position_valid(read)) return VK_EXEC_GRAPHICS_UNAVAILABLE;
        plat_mutex_lock(&pool_mt);
        GraphicsPoolRestore request = {.ex = ex, .kinds = kinds, .read = read, .indices = indices, .aliases = &aliases};
        if (!indices) {
            // A per-invocation shader can reach every current member in its declared kinds. Discover exact
            // projected owners before legacy group/receipt shortcuts, even when the physical set is still cold.
            vk_texture_lock();
            vk_texture_alias_pool_members_locked(ex->tex_pool, graphics_pool_plan_dynamic_alias, &request);
            vk_texture_unlock();
        }
        if (aliases.refused) {
            plat_mutex_unlock(&pool_mt);
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        }
        // A still installed physical set can answer these exact members even when an unrelated
        // member prevents the aggregate order certificate.
        if (indices && !graphics_pool_alias_pending(&aliases) && !vk_texture_deferred() && PL.cur_fence == ex->fence) {
            VkExecPoolGrant base = graphics_pool_snapshot(ex, kinds);
            if (graphics_pool_identity_locked(ex, &base)) {
                GraphicsPoolRestore exact = {.ex = ex, .read = read, .kinds = kinds, .indices = indices, .aliases = &aliases};
                graphics_pool_restore = &exact;
                int members_current = pool_selected_members_current(indices, read);
                graphics_pool_restore = NULL;
                if (members_current) {
                    *out = pool_hold_grant_locked(base, indices, read);
                    plat_mutex_unlock(&pool_mt);
                    return VK_EXEC_GRAPHICS_READY;
                }
            }
        }
        int aliases_pending = graphics_pool_alias_pending(&aliases);
        int current = !aliases_pending && PL.cur_fence == ex->fence && pool_current();
        if (!current && PL.cur_fence == ex->fence && (PL.registration_bound || PL.set_prepare_refs[PL.cur])) PL.sealed = 1;
        int stay = pool_can_stay(ex) && !(aliases_pending && PL.sealed);
        int next = stay ? PL.cur : pool_next_set(ex);
        uint64_t prior = next >= 0 && PL.set_fence[next] < ex->fence ? PL.set_fence[next] : 0;
        if (next < 0 || (prior && prior > vk_sync_fence_done())) {
            int useful = prior && prior != waited_scene;
            if (next < 0 && allow_prefix && !covered_prefix) {
                for (int i = 0; i < PL.nsets; i++)
                    if (!PL.set_prepare_refs[i] && PL.set_fence[i] == ex->fence) useful = 1;
            }
            plat_mutex_unlock(&pool_mt);
            if (!useful) return VK_EXEC_GRAPHICS_UNAVAILABLE;
            VkSyncProgressResult progress = vk_exec_graphics_pool_progress(ex, prior);
            if (progress == VK_SYNC_PROGRESS_STOPPED || progress == VK_SYNC_PROGRESS_STOPPED_AFTER_CUT)
                return VK_EXEC_GRAPHICS_STOPPED;
            if (progress != VK_SYNC_PROGRESS_COMPLETE) return VK_EXEC_GRAPHICS_UNAVAILABLE;
            if (prior) waited_scene = prior;
            else covered_prefix = 1;
            if (pass && !vk_exec_graphics_pass_current(ex, pass)) return VK_EXEC_GRAPHICS_INVALIDATED;
            continue;
        }

        request.target_set = next;
        graphics_pool_restore = &request;
        if (!current) pool_sync(ex);
        if (aliases_pending && aliases.count && aliases.members[aliases.count - 1].image.image) {
            aliases.refused |= !graphics_pool_alias_install(&request);
            if (!aliases.refused && !indices) pool_order_publish();
        }
        request.base = graphics_pool_snapshot(ex, kinds);
        uint32_t missing = PL.set_registration_gone[PL.cur];
        uint8_t reason = PL.set_registration_missing[PL.cur];
        int eligible = graphics_pool_identity_locked(ex, &request.base);
        uint32_t count = (uint32_t)PL.registration_live;
        if (reason == POOL_SOURCE_RESTORE) for (uint32_t id = missing; id < count; id++) {
            if (PL.registration_gone[id] && PL.registration_gone[id] != POOL_SOURCE_RESTORE) {
                missing = id + 1;
                reason = PL.registration_gone[id];
                break;
            }
        }
        if (indices) {
            missing=0;
            reason=0;
            for (uint32_t i=0;i<indices->count;++i) {
                uint32_t slot=indices->entries[i].slot;
                if (PL.registration_gone[slot]) {
                    missing=slot+1;
                    reason=PL.registration_gone[slot];
                    if (reason!=POOL_SOURCE_RESTORE) break;
                }
            }
        }
        int ready=!request.restore && !missing && eligible && !vk_texture_deferred() &&
            (indices ? pool_selected_members_current(indices,read) : pool_order_current());
        graphics_pool_restore = NULL;
        if (ready && !aliases.refused && !graphics_pool_alias_pending(&aliases))
            *out = pool_hold_grant_locked(request.base, indices, read);
        plat_mutex_unlock(&pool_mt);
        if (*out) return VK_EXEC_GRAPHICS_READY;
        if (aliases.refused || graphics_pool_alias_pending(&aliases)) {
            vk_texture_restore_cancel(request.restore);
            if (!allow_prefix) return VK_EXEC_GRAPHICS_UNAVAILABLE;
            VkExecGraphicsResult prepared = graphics_pool_alias_prepare(ex, &aliases);
            if (prepared != VK_EXEC_GRAPHICS_READY) return prepared;
            continue;
        }
        if (vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed()) {
            vk_texture_restore_cancel(request.restore);
            return VK_EXEC_GRAPHICS_STOPPED;
        }
        if (missing && reason != POOL_SOURCE_RESTORE) {
            vk_texture_restore_cancel(request.restore);
            return graphics_pool_missing(ex, missing - 1, reason, attempted, pending);
        }
        if (!request.restore) return missing ? graphics_pool_missing(ex, missing - 1, reason, attempted, pending)
                                             : VK_EXEC_GRAPHICS_UNAVAILABLE;
        if (!eligible || request.logical == last || restored == count) {
            vk_texture_restore_cancel(request.restore);
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        }
        VkExecGraphicsResult result = graphics_pool_restore_member(&request);
        vk_texture_restore_cancel(request.restore);
        if (result != VK_EXEC_GRAPHICS_READY) return result;
        last = request.logical;
        restored++;
    }
}

VkExecGraphicsResult vk_exec_pool_prepare_info(VkExec *ex, uint32_t kinds, VkExecPoolGrant **out,
    int ordered, int allow_prefix, RcRegistryPosition attempted, VkExecGpaSampleScope **pending,
    VkExecGraphicsPass *pass) {
    return pool_prepare_indices(ex,kinds,out,ordered,allow_prefix,attempted,pending,pass,NULL);
}

typedef struct { VkExec *ex; VkExecGraphicsDraw *draw; int stage; } PoolIndexRead;

static int pool_draw_index_word(void *context,int kind,const GfxShaderRes *resource,uint32_t offset,uint32_t *out) {
    const PoolIndexRead *read=context;
    return vk_exec_pool_index_read_word(read->ex,read->draw,read->stage,kind,resource,offset,out);
}

static int graphics_pool_indices(VkExec *ex,VkExecGraphicsDraw *draw,const GfxShader *const shaders[3],
                                 VkExecPoolIndices *indices) {
    const int stages[]={draw->mesh?NVN_STAGE_MESH:NVN_STAGE_VS,NVN_STAGE_FS,NVN_STAGE_TASK};
    int deferred=0;
    for (uint32_t stage=0;stage<3;++stage) {
        uint32_t needed=vk_exec_pool_shader_kinds(shaders[stage]);
        if (!needed) continue;
        GfxShaderPoolIndex selected[GFX_SHADER_POOL_INDEX_LIMIT];
        uint32_t n=0,covered=0;
        PoolIndexRead read={ex,draw,stages[stage]};
        int selected_state=gfx_shader_pool_indices(shaders[stage],pool_draw_index_word,&read,selected,
                                                   GFX_SHADER_POOL_INDEX_LIMIT,&n);
        if (!selected_state) return 0;
        if (selected_state==2) {
            deferred=1;
            continue;
        }
        for (uint32_t i=0;i<n;++i) {
            uint32_t id=selected[i].index, kinds=0, pos=0;
            if (id>=VK_POOL_TEX) return 0;
            for (uint32_t k=0;k<VK_POOL_KINDS;++k)
                if (selected[i].type==pool_kind_type(k)) kinds|=1u<<k;
            if (!kinds || (kinds&needed)!=kinds) return 0;
            covered|=kinds;
            while (pos<indices->count && indices->entries[pos].slot!=id) ++pos;
            if (pos==indices->count) {
                if (indices->count==VK_EXEC_POOL_MEMBER_LIMIT) return 0;
                indices->entries[pos].slot=id;
                indices->count++;
            }
            indices->entries[pos].kinds|=kinds;
        }
        if (covered!=needed) return 0;
    }
    return deferred ? 2 : indices->count!=0;
}

static VkExecGraphicsResult graphics_required_device_inputs(VkExec *ex, VkExecGraphicsDraw *draw) {
    if (draw->pointer_target_refused) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    if (graphics_device_inputs_pending(draw)) {
        // Any optional finite capture was refused before emission. Supply only the required scalar input.
        vk_exec_pool_index_inputs_commit(draw, 0);
        if (!vk_exec_pool_index_inputs_resolve(ex, draw)) {
            if (vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed()) return VK_EXEC_GRAPHICS_STOPPED;
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        }
    }
    if (draw->pointer_count && draw->pass && !vk_exec_graphics_pass_current(ex, draw->pass))
        return VK_EXEC_GRAPHICS_INVALIDATED;
    return VK_EXEC_GRAPHICS_READY;
}

static int graphics_pool_capture_indices(VkExec *ex,VkExecGraphicsDraw *draw,const GfxShader *const shaders[3]) {
    RcRegistryPosition read=vk_exec_resource_position();
    if (!vk_pool_set_layout() || !PL.partially_bound) return 0;
    if (draw->pool_indices.count && !rc_registry_position_compare(draw->pool_index_read,read) &&
        !memcmp(draw->pool_index_shaders, shaders, sizeof draw->pool_index_shaders) &&
        vk_exec_pool_index_inputs_current(ex, draw)) return 1;
    vk_exec_pool_index_inputs_commit(draw, 0);
    if (!vk_exec_pool_index_inputs_begin(draw)) return 0;
    int available=graphics_pool_indices(ex,draw,shaders,&draw->pool_indices);
    if (available==2 || (available==1 && graphics_device_inputs_pending(draw))) {
        draw->pool_indices=(VkExecPoolIndices){0};
        // The word owner records one ordered snapshot for all independent offsets. A new dependent
        // wave falls back to full-kind coverage rather than cutting the scene a second time.
        if (vk_exec_pool_index_inputs_resolve(ex,draw) &&
            !rc_registry_position_compare(read,vk_exec_resource_position()) &&
            graphics_inputs_match(ex,draw->opcode,draw->payload,draw))
            available=graphics_pool_indices(ex,draw,shaders,&draw->pool_indices);
        else available=0;
    }
    if (available != 1 || !vk_exec_pool_index_inputs_current(ex, draw)) {
        vk_exec_pool_index_inputs_commit(draw,0);
        return 0;
    }
    draw->pool_index_read=read;
    memcpy(draw->pool_index_shaders,shaders,sizeof draw->pool_index_shaders);
    return 1;
}

// The actual shader tuple and its retained input bytes belong to this draw and its original read.
static VkExecGraphicsResult graphics_pool_prepare_selected(
    VkExec *ex, VkExecGraphicsDraw *draw, const GfxShader *const shaders[3], uint32_t kinds, int ordered,
    int allow_prefix, RcRegistryPosition attempted, VkExecGpaSampleScope **pending, int finite_only) {
    int want_finite = ordered && kinds && (allow_prefix || draw->pool_indices.count);
    int finite = want_finite && graphics_pool_capture_indices(ex, draw, shaders);
    VkExecGraphicsResult inputs = graphics_required_device_inputs(ex, draw);
    if (inputs != VK_EXEC_GRAPHICS_READY) return inputs;
    if (finite && draw->pass && !vk_exec_graphics_pass_current(ex, draw->pass)) return VK_EXEC_GRAPHICS_INVALIDATED;
    if (finite_only && !finite) return VK_EXEC_GRAPHICS_COMPAT;
    VkExecGraphicsResult result = pool_prepare_indices(ex, kinds, &draw->pool_grant, ordered, allow_prefix,
        attempted, pending, draw->pass, finite ? &draw->pool_indices : NULL);
    if (finite && (result == VK_EXEC_GRAPHICS_UNAVAILABLE ||
        (result == VK_EXEC_GRAPHICS_READY && draw->pool_grant->finite &&
         !vk_exec_pool_index_inputs_current(ex, draw)))) {
        // The original whole publication must establish its own complete authority. A tentative narrow
        // refill or its captured shader descriptors grants no permission to that path.
        vk_exec_pool_index_inputs_commit(draw, 0);
        result = pool_prepare_indices(ex, kinds, &draw->pool_grant, ordered, allow_prefix, attempted,
            pending, draw->pass, NULL);
    }
    int consumed = result == VK_EXEC_GRAPHICS_READY && draw->pool_grant && draw->pool_grant->finite;
    vk_exec_pool_index_inputs_commit(draw, consumed);
    return result;
}

static VkExecGraphicsResult graphics_pool_prepare(VkExec *ex, VkExecGraphicsDraw *draw, int ordered,
                                                 int allow_prefix, RcRegistryPosition attempted,
                                                 VkExecGpaSampleScope **pending,int finite_only) {
    if (!draw->use.info->pool) return graphics_required_device_inputs(ex, draw);
    uint32_t kinds = vk_exec_pool_shader_kinds(draw->state.vs) | vk_exec_pool_shader_kinds(draw->state.fs) |
                     vk_exec_pool_shader_kinds(draw->state.ts);
    // A late 3D view can depend on the compatibility path's actual flat-to-3D copy.
    if (!allow_prefix) for (uint32_t k = 0; k < VK_POOL_KINDS; k++)
        if ((kinds >> k & 1) && (pool_kind_type(k) & 0xff) == 4) return VK_EXEC_GRAPHICS_READY;
    const GfxShader *shaders[]={draw->state.vs,draw->state.fs,draw->state.ts};
    return graphics_pool_prepare_selected(ex, draw, shaders, kinds, ordered, allow_prefix, attempted, pending, finite_only);
}

static VkResult graphics_scratch_prepare_indexed(VkExec *, const VkPipeState *, const VkPipeInfo *, uint32_t,
                                                const void *, const VkMemSpan *, const VkMemSpanCapture *, int, int,
                                                VkExecGraphicsScratch **, uint64_t *, RcVmaDependency *,
                                                VkExecHostInputResult *);

static VkExecGraphicsResult graphics_widen_route(VkExecHostInputResult source, int ordered) {
    switch (source) {
    case VK_EXEC_HOST_INPUT_READY: return VK_EXEC_GRAPHICS_READY;
    case VK_EXEC_HOST_INPUT_UNSUPPORTED: return ordered ? VK_EXEC_GRAPHICS_COMPAT : VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    case VK_EXEC_HOST_INPUT_STALE: return VK_EXEC_GRAPHICS_INVALIDATED;
    case VK_EXEC_HOST_INPUT_STOPPED: return VK_EXEC_GRAPHICS_STOPPED;
    default: return VK_EXEC_GRAPHICS_UNAVAILABLE;
    }
}

static VkExecGraphicsResult graphics_scratch_ready(VkExec *ex, VkExecGraphicsDraw *draw, int ordered) {
    if (draw->scratch) return VK_EXEC_GRAPHICS_READY;
    if (draw->opcode == OP_DRAW_IDX) {
        const p_draw_idx *indices = draw->payload;
        if (indices->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE) {
            VkExecGraphicsResult result = graphics_byte_index_select(draw, indices);
            if (result != VK_EXEC_GRAPHICS_READY) {
                if (result != VK_EXEC_GRAPHICS_COMPAT) return result;
                if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
                if (!draw->compatibility) return result;
            }
        }
    }
    VkDrawScratchWaitContext wait = {.ex = ex};
    uint64_t observed_prior = 0;
    int tried_visible_spare = 0;
    for (;;) {
        RcVmaDependency dependency = {0};
        VkExecHostInputResult source;
        VkResult result = graphics_scratch_prepare_indexed(ex, &draw->state, draw->use.info, draw->opcode,
            draw->payload, &draw->index, draw->index_hold, ordered, draw->byte_index_compat,
            &draw->scratch, &wait.bytes, &dependency, &source);
        if (result == VK_ERROR_DEVICE_LOST) vk_device_lost_check(result, "preparing graphics binding scratch");
        if (vk_sync_stopping() || vk_device_is_lost()) return VK_EXEC_GRAPHICS_STOPPED;
        if (source != VK_EXEC_HOST_INPUT_READY) {
            if (source == VK_EXEC_HOST_INPUT_UNSUPPORTED && draw->byte_index_qualified)
                return VK_EXEC_GRAPHICS_INVALIDATED;
            VkExecGraphicsResult route = graphics_widen_route(source, ordered);
            if (route != VK_EXEC_GRAPHICS_COMPAT) return route;
            draw->byte_index_compat = 1;
            if (!draw->compatibility) return route;
            continue;
        }
        if (result == VK_SUCCESS) {
            if (draw->scratch && draw->scratch->widen_draw) draw->byte_index_qualified = 1;
            return VK_EXEC_GRAPHICS_READY;
        }
        if (result != VK_NOT_READY) {
            rt_log("vk: required graphics scratch refused: op %u program %llu, status %d, %llu bytes, selected %d",
                   draw->opcode, (unsigned long long)draw->program_serial, result,
                   (unsigned long long)wait.bytes, dependency.selected);
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        }
        if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
        if (!dependency.selected) {
            rt_log("vk: required graphics scratch has no ordered capacity dependency: op %u program %llu, %llu bytes",
                   draw->opcode, (unsigned long long)draw->program_serial, (unsigned long long)wait.bytes);
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        }
        RcBudgetReadiness now;
        resource_core_budget_readiness(1, &now);
        uint64_t older = vk_exec_draw_graphics_scratch_prior_useful(ex, wait.bytes, &dependency, &now);
        VkSyncProgressResult progress;
        if (older > observed_prior && older < ex->fence) {
            observed_prior = older;
            progress = older <= vk_sync_fence_done() ? VK_SYNC_PROGRESS_COMPLETE : vk_sync_progress_wait_prior(older);
        } else {
            // A spare that remained visible through an unsuccessful retry is no new evidence. The shared waiter
            // can still observe a later exact allocator release or increase of this request's blocked allowances.
            int (*spare_ready)(void *) = tried_visible_spare ? NULL : vk_exec_draw_graphics_scratch_spare_ready;
            progress = vk_sync_progress_wait_capacity(&dependency, spare_ready, &wait);
            if (progress == VK_SYNC_PROGRESS_COMPLETE && spare_ready && spare_ready(&wait)) tried_visible_spare = 1;
        }
        if (progress == VK_SYNC_PROGRESS_STOPPED || progress == VK_SYNC_PROGRESS_STOPPED_AFTER_CUT)
            return VK_EXEC_GRAPHICS_STOPPED;
        if (progress != VK_SYNC_PROGRESS_COMPLETE) {
            rt_log("vk: required graphics scratch capacity made no progress: op %u program %llu, %llu bytes",
                   draw->opcode, (unsigned long long)draw->program_serial, (unsigned long long)wait.bytes);
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        }
    }
}

static VkExecGraphicsResult graphics_standins_ready(VkExec *ex, const VkPipeInfo *selected, int ordered) {
    VkResult result = vk_exec_draw_storage_standins_prepare(ex, selected, ordered);
    if (result == VK_SUCCESS) return VK_EXEC_GRAPHICS_READY;
    if (vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed()) return VK_EXEC_GRAPHICS_STOPPED;
    if (result == VK_NOT_READY && !ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    rt_log("vk: required storage-image stand-ins could not be prepared (VkResult %d)", (int)result);
    return VK_EXEC_GRAPHICS_UNAVAILABLE;
}

static VkExecGraphicsResult graphics_draw_select(VkExec *ex, VkExecGraphicsDraw *draw, int ordered,
                                                 RcRegistryPosition attempted, VkExecGpaSampleScope **pending) {
    VkExecGraphicsResult result = graphics_arguments(ex, draw);
    // Compatibility may still draw from a backed, aligned argument for which exact input capture was unavailable.
    int native_indirect = draw->opcode == OP_DRAW_MESH_IND && !vk_ctx()->mesh_fallback;
    int backed_compat = native_indirect && result == VK_EXEC_GRAPHICS_COMPAT &&
                        draw->indirect.buffer && draw->indirect.avail >= 12 && !(draw->indirect.offset % 4);
    if (result != VK_EXEC_GRAPHICS_READY && !backed_compat) return result;
    if (draw->mesh && vk_ctx()->mesh_fallback)
        return mfb_draw_prepare(ex, draw, ordered, attempted, pending);
    if (native_indirect) {
        // Indirect arguments are filled in stream order. A worker cannot claim a ring offset ahead of its predecessor.
        if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
        VkExecGraphicsResult ring = mesh_ring_ready(ex, ordered);
        if (ring != VK_EXEC_GRAPHICS_READY) return ring;
        if (backed_compat) return result;
    }
    int retained_pass = draw->pass != NULL;
    if (!retained_pass) {
        switch (vk_exec_graphics_pass_capture(ex, ordered, &draw->pass)) {
        case VK_EXEC_GRAPHICS_PASS_NEEDS_ORDERED: return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
        case VK_EXEC_GRAPHICS_PASS_COMPAT: return VK_EXEC_GRAPHICS_COMPAT;
        case VK_EXEC_GRAPHICS_PASS_STOPPED: return VK_EXEC_GRAPHICS_STOPPED;
        case VK_EXEC_GRAPHICS_PASS_UNAVAILABLE:
            graphics_log_pass(ex, draw, "pass capture");
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        case VK_EXEC_GRAPHICS_PASS_READY: break;
        }
    }
    const VkExecGraphicsPassShape *shape = vk_exec_graphics_pass_shape(draw->pass);
    if (ex->has_scissor) {
        int64_t scale = shape->pass_scale, x = ex->scissor.x * scale, y = ex->scissor.y * scale;
        if (ex->scissor.w <= 0 || ex->scissor.h <= 0 || x >= shape->pass_w || y >= shape->pass_h ||
            x + ex->scissor.w * scale <= 0 || y + ex->scissor.h * scale <= 0)
            return VK_EXEC_GRAPHICS_NOOP;
    }
    if (draw->opcode == OP_DRAW_MESH_IND && shape->in_pass) return VK_EXEC_GRAPHICS_COMPAT;
    if (!vk_exec_graphics_pass_current(ex, draw->pass)) {
        graphics_log_pass(ex, draw, "pass selection revalidation");
        if (retained_pass) return VK_EXEC_GRAPHICS_INVALIDATED;
        vk_exec_graphics_pass_cancel(&draw->pass);
        return ordered ? VK_EXEC_GRAPHICS_UNAVAILABLE : VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    }
    if (!draw->state.vs) {
        VkPipeState state = ex->pipe;
        memcpy(state.color_fmt, shape->pipe_color_fmt, sizeof state.color_fmt);
        state.depth_fmt = shape->pipe_depth_fmt;
        state.samples = (uint8_t)shape->pass_samples;
        state.prim = (uint8_t)draw->prim;
        state.depth_minus_w = (uint8_t)(nvn_depth_minus_w() != 0);
        state.prim_restart = (uint8_t)draw->restart;
        state.y_flip = 1;
        state.feedback = 0;
        state.vs = state.fs = state.ts = NULL;
        result = graphics_stage_select(ex, &state, draw->mesh ? NVN_STAGE_MESH : NVN_STAGE_VS, ordered, &state.vs);
        if (result != VK_EXEC_GRAPHICS_READY) return result;
        if (!state.vs) return VK_EXEC_GRAPHICS_NOOP;
        if (draw->mesh) {
            result = graphics_stage_select(ex, &state, NVN_STAGE_TASK, ordered, &state.ts);
            if (result != VK_EXEC_GRAPHICS_READY) return result;
        }
        result = graphics_stage_select(ex, &state, NVN_STAGE_FS, ordered, &state.fs);
        if (result != VK_EXEC_GRAPHICS_READY) return result;
        if (shader_skipped(state.vs) || shader_skipped(state.fs)) return VK_EXEC_GRAPHICS_NOOP;
        if (vk_dlaa_skip_draw_depth(shape->depth.image, state.fs)) return VK_EXEC_GRAPHICS_NOOP;
        if (shape->hud_alpha_attachment && !vk_hud_alpha_pipeline(&state)) draw->hud_incomplete = 1;
        draw->state = state;
    }
    if (!ordered && vk_texture_registration_scope_token()) {
        const GfxShader *shaders[] = {draw->state.vs, draw->state.fs, draw->state.ts};
        const int stages[] = {draw->mesh ? NVN_STAGE_MESH : NVN_STAGE_VS, NVN_STAGE_FS, NVN_STAGE_TASK};
        int historical = 0;
        for (int i = 0; i < 3 && !historical; i++) flat3d_stage(ex, shaders[i], stages[i], 0, 1, &historical);
        if (historical) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    }
    if (!draw->feedback_selected) {
        result = graphics_feedback_select(ex, draw, shape, ordered, attempted, pending);
        if (result != VK_EXEC_GRAPHICS_READY) return result;
        draw->feedback_selected = 1;
    }
    result = graphics_device_pointers_prepare(ex, draw, ordered);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    result = graphics_pipeline_ready(ex, draw, ordered);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    result = graphics_standins_ready(ex, draw->use.info, ordered);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    result = graphics_pool_prepare(ex, draw, ordered, 1, attempted, pending,0);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    result = graphics_scratch_ready(ex, draw, ordered);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    // The draw and its mandatory resources are now selected. Decide optional mirror publication at this
    // actual boundary; pass or upload preparation above may have populated the part.
    VkMemMirrorInputPolicy mirror_policy = vk_exec_mirror_input_policy(ex, ordered);
    result = graphics_prepare_index_mirror(draw, mirror_policy);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    result = graphics_vertices_select(ex, draw, mirror_policy);
    if (result != VK_EXEC_GRAPHICS_READY || draw->storage) return result;
    VkExecStoragePhaseInput storage = {.info = draw->use.info};
    return vk_exec_storage_phase_prepare(ex, draw->opcode, &storage, 1, ordered, &draw->storage);
}

typedef struct {
    RcRegistryPosition attempted;
    VkExecGpaSampleScope **pending;
    VkExecGraphicsResult result;
    int saturated;
} GraphicsCompatibilityPool;

static int prepare_draw_phase(VkExec *, int, int32_t, int, int, int, GraphicsCompatibilityPool *);

static int graphics_compat_pool_saturated(const VkExec *ex) {
    if (!pool_on()) return 0;
    plat_mutex_lock(&pool_mt);
    int saturated = PL.nsets && PL.cur_fence == ex->fence && !pool_can_stay(ex) && pool_next_set(ex) < 0;
    plat_mutex_unlock(&pool_mt);
    return saturated;
}

static VkExecGraphicsResult graphics_compat_pool_prepare(VkExec *ex, VkExecGraphicsDraw *draw,
    RcRegistryPosition attempted, VkExecGpaSampleScope **pending) {
    int saturated=graphics_compat_pool_saturated(ex);
    // A non-saturated compatibility draw may still prove exact descriptor indices through the same
    // real shader selector. A closed pass can capture inputs without opening native rendering.
    int prim = draw->prim, restart = 0;
    int32_t count = INT32_MAX;
    switch (draw->opcode) {
    case OP_DRAW: {
        const p_draw *d = draw->payload;
        prim = d->prim;
        count = d->count;
        break;
    }
    case OP_DRAW_IDX: {
        const p_draw_idx *d = draw->payload;
        if ((unsigned)d->itype > NVN_INDEX_TYPE_UNSIGNED_INT) return VK_EXEC_GRAPHICS_COMPAT;
        prim = d->prim;
        restart = restart_for(ex, prim, d->itype);
        count = d->count;
        break;
    }
    case OP_DRAW_IDX_IND: {
        const p_draw_idx_ind *d = draw->payload;
        if (d->itype != NVN_INDEX_TYPE_UNSIGNED_SHORT && d->itype != NVN_INDEX_TYPE_UNSIGNED_INT)
            return VK_EXEC_GRAPHICS_COMPAT;
        VkMemSpan args, indices;
        if (!vk_mem_resolve(d->ind, sizeof(VkDrawIndexedIndirectCommand), &args) || args.offset % 4 ||
            !vk_mem_resolve(d->ibuf, 1, &indices) || indices.offset % (1u << d->itype))
            return VK_EXEC_GRAPHICS_COMPAT;
        prim = d->prim;
        restart = restart_for(ex, prim, d->itype);
        break;
    }
    case OP_DRAW_MESH:
        if (vk_ctx()->mesh_fallback || !draw_mesh_fn()) return VK_EXEC_GRAPHICS_COMPAT;
        break;
    case OP_DRAW_MESH_IND: {
        const p_draw_mesh_ind *d = draw->payload;
        VkMemSpan args;
        if (vk_ctx()->mesh_fallback || !draw_mesh_ind_fn() ||
            !vk_mem_resolve(d->ind, sizeof(VkDrawMeshTasksIndirectCommandEXT), &args) || args.offset % 4)
            return VK_EXEC_GRAPHICS_COMPAT;
        break;
    }
    default:
        rt_fatal("vk: unexpected compatibility graphics opcode %u", draw->opcode);
        return VK_EXEC_GRAPHICS_UNAVAILABLE;
    }
    // The same native shader/pipeline selector drives the entered draw. Only this original input phase
    // may give up the preceding native prefix to free a covered publication.
    GraphicsCompatibilityPool prepare = {attempted,pending,VK_EXEC_GRAPHICS_COMPAT,saturated};
    VkExecGraphicsDraw *previous = vk_exec_graphics_draw_enter(draw);
    prepare_draw_phase(ex, prim, count, restart, draw->mesh, draw->direct_mesh, &prepare);
    vk_exec_graphics_draw_enter(previous);
    return prepare.result;
}

VkExecGraphicsResult vk_exec_graphics_draw_prepare(VkExec *ex, uint32_t opcode, const void *payload,
    int ordered, RcRegistryPosition attempted, VkExecGpaSampleScope **pending, VkExecGraphicsDraw **out) {
    if (pending) *pending = NULL;
    if (vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed()) return VK_EXEC_GRAPHICS_STOPPED;
    if (ex->render_disabled) return VK_EXEC_GRAPHICS_NOOP;
    if (!ex->prog || (n_skip_prog && skip_prog_wanted(ex->prog->serial))) return VK_EXEC_GRAPHICS_NOOP;
    if (!ex->dc) ex->dc = dc;
    VkExecGraphicsDraw *draw = *out;
    if (!draw) {
        draw = *out = calloc(1, sizeof *draw);
        if (!draw) rt_fatal("vk: allocating exact graphics draw selection");
        *draw = (VkExecGraphicsDraw){.program = ex->prog, .program_serial = ex->prog->serial,
            .registration = vk_texture_registration_publication(), .scene = ex->fence, .opcode = opcode, .payload = payload,
            .tex_serial = ex->tex_serial, .texture_pool = ex->tex_pool, .sampler_pool = ex->samp_pool,
            .read_position = vk_exec_resource_position()};
    }
    if (!graphics_inputs_match(ex, opcode, payload, draw)) {
        graphics_log_identity(ex, opcode, payload, draw);
        return VK_EXEC_GRAPHICS_UNAVAILABLE;
    }
    RcRegistryPosition now = vk_exec_resource_position();
    if (!rc_registry_position_valid(now) || rc_registry_position_compare(draw->read_position, now)) {
        rt_log("vk: graphics preparation input moved: submission %llu read %llu/%llu",
               (unsigned long long)draw->scene, (unsigned long long)draw->read_position.ordinal,
               (unsigned long long)now.ordinal);
        return VK_EXEC_GRAPHICS_UNAVAILABLE;
    }
    VkExecGraphicsResult result = graphics_draw_select(ex, draw, ordered, attempted, pending);
    if (result == VK_EXEC_GRAPHICS_COMPAT) {
        if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
        VkMemSpanCapture *byte_input = NULL;
        if (draw->opcode == OP_DRAW_IDX && ((const p_draw_idx *)draw->payload)->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE &&
            !draw->index.alloc) {
            byte_input = draw->index_hold;
            draw->index_hold = NULL;
        }
        vk_exec_graphics_draw_release_gpa_inputs(draw);
        // Native compatibility may choose a different pass or shader, but it still uses the original byte input.
        draw->index_hold = byte_input;
        draw->compatibility = 1;
        result = graphics_compat_pool_prepare(ex, draw, attempted, pending);
    }
    return result;
}

// A late compatibility final phase has no typed selection. Its earlier task/mesh receipts
// stay on the draw so cancellation can distinguish issued native phases from the unfinished tail.
static VkExecStoragePhase *graphics_draw_storage(const VkExecGraphicsDraw *draw) {
    if (!draw || (draw->fallback && (draw->fallback->final_mode != MFB_FINAL_EXACT ||
                                     draw->fallback->final_disabled))) return NULL;
    return draw->storage;
}

static int graphics_storage_begin(VkExec *ex, VkExecGraphicsDraw *draw) {
    VkExecStoragePhase *storage = graphics_draw_storage(draw);
    if (!storage || vk_exec_storage_phase_begin(ex, storage, draw->fallback ? 2 : 0)) return 1;
    vk_exec_required_graphics_unavailable(ex, draw->opcode, "prepared graphics storage image input changed");
    return 0;
}

static void graphics_storage_recorded(VkExec *ex, VkExecGraphicsDraw *draw) {
    VkExecStoragePhase *storage = graphics_draw_storage(draw);
    if (storage) vk_exec_storage_phase_recorded(ex, storage, draw->fallback ? 2 : 0);
}

static int graphics_record_state(VkExec *ex, const VkPipeState *state, VkPipeline pipeline, const VkPipeInfo *info,
                                 uint32_t feedback, int mesh, int fb, int direct_mesh,
                                 VkExecPoolRequirement *requirement, VkExecGraphicsDraw *draw) {
    RWT_STAGE(work_state, RWT_STAGE_STATE);
    DrawCtx *const cx = ex->dc;
    if (draw) {
        draw->activated = 1;
        vk_pipeline_graphics_record(&draw->use, ex->fence);
    }
    bind_pipeline(ex, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    if (!cx->B.st_valid || memcmp(&cx->B.st, state, sizeof *state)) {
        static int delta = -1;
        if (delta < 0) {
            delta = cfg_bool("NX2NAVI_DYN_DELTA");
            if (!delta) rt_log("vk_exec: every dynamic state recorded after each pipeline bind (NX2NAVI_DYN_DELTA=0)");
        }
        if (delta) vk_exec_frame.dyn_calls += (uint64_t)vk_pipeline_set_dynamic_delta(ex->cb, state, &cx->B.dyn, mesh && !fb,
                                                                                       &vk_exec_frame.dyn_left);
        else vk_pipeline_set_dynamic(ex->cb, state);
        ex->recorded++;
        cx->B.st = *state, cx->B.st_valid = 1;
        if (ex->mark && vk_exec_frame.draws == ex->mark_draws0) ex->mark->first[0] = state->vs, ex->mark->first[1] = state->fs;
    }
    {
        VkExecStorageScope storage_scope = {0};
        VkExecStoragePhase *storage = graphics_draw_storage(draw);
        if (storage && !vk_exec_storage_phase_enter(ex, storage, draw->fallback ? 2 : 0, info, &storage_scope)) {
            vk_exec_required_graphics_unavailable(ex, draw->opcode, "prepared graphics storage layout changed");
            return 0;
        }
        uint64_t bt = bt_now();
        VkExecGraphicsScratch *old = draw ? vk_exec_draw_graphics_scratch_enter(draw->scratch) : NULL;
        int scoped_pool = draw && info->pool && (!draw->compatibility || draw->pool_grant);
        VkExecPoolBindScope old_pool = {0};
        if (scoped_pool) old_pool = vk_exec_pool_bind_enter((VkExecPoolBindScope){info, draw->pool_grant, draw->opcode});
        bind_resources(ex, info);
        if (scoped_pool) vk_exec_pool_bind_enter(old_pool);
        if (draw) vk_exec_draw_graphics_scratch_enter(old);
        if (storage) vk_exec_storage_phase_leave(&storage_scope);
        vk_exec_frame.bind_ns += (uint64_t)(bt_now() - bt);
        vk_exec_frame.bind_calls++;
    }
    if (vk_texture_deferred() || vk_exec_recording_failed()) return 0;
    // Observe camera and object state only on the accepted draw.
    if (!mesh) {
        vk_dlaa_draw(ex);
        vk_mvsurvey_draw(ex);
        vk_mvprev_draw(ex);
    }
    vk_dlaa_jitter_check(ex);
    record_fixed(ex);
    repeat_stats(ex, info);
    if (feedback & ex->fb_dirty) feedback_barrier(ex);
    feedback_written(ex, state, feedback);
    if (!mesh) RWT_CALL(RWT_STAGE_VERTEX, bind_vertex_buffers(ex, draw && !draw->compatibility ? &draw->vertices : NULL));
    if (vk_dump_armed) vk_dump_draw(ex, state, pipeline, info, mesh && !fb);
    if (vk_hdr_track) vk_hdr_draw(ex, info);
    if (vk_texture_deferred()) return 0;
    vk_exec_targets_prepare(ex);
    vk_exec_oq_draw(ex);
    if (requirement && info->pool && state->vs && state->fs && !cx->sf_mvprev && !n_probe_sh)
        pool_requirement_capture(requirement, ex, direct_mesh);
    RWT_COUNT(RWT_COUNT_ISSUED, 1);
    DRS.issued[mesh]++;
    draw_stats_tick();
    return 1;
}

static int graphics_draw_activate(VkExec *ex, VkExecGraphicsDraw *draw, VkExecPoolRequirement *requirement) {
    if (draw->activated || !draw->use.revision) {
        vk_exec_required_graphics_unavailable(ex, draw->opcode, "graphics draw activation has no Ready receipt");
        return 0;
    }
    if (!graphics_vertices_record(ex, draw)) return 0;
    if (draw->exact_index) {
        if (!vk_mem_span_record_input(draw->index_hold, &draw->index)) {
            vk_exec_required_graphics_unavailable(ex, draw->opcode, "retained index mapping changed");
            return 0;
        }
        vk_exec_record_native_input_provider(ex, &draw->index_hold);
    }
    if (draw->exact_indirect) {
        if (!vk_mem_span_record_input(draw->indirect_hold, &draw->indirect)) {
            vk_exec_required_graphics_unavailable(ex, draw->opcode, "retained draw argument mapping changed");
            return 0;
        }
        vk_exec_record_native_input_provider(ex, &draw->indirect_hold);
    }
    draw->activated = 1;
    if (draw->opcode == OP_DRAW_MESH_IND) {
        if (!draw->exact_indirect) {
            const p_draw_mesh_ind *indirect = draw->payload;
            if (!graphics_argument_use(ex, draw->opcode, indirect->ind, sizeof(VkDrawMeshTasksIndirectCommandEXT),
                                        &draw->indirect, &draw->indirect_hold))
                return 0;
            VK_MEM_USE(draw->indirect);
        }
        if (!mesh_ring_entry(ex, draw->payload, &draw->indirect, &draw->mesh_ring_offset)) {
            vk_exec_required_graphics_unavailable(ex, draw->opcode, "indirect mesh arguments could not be prepared");
            return 0;
        }
    }
    if (!vk_exec_graphics_pass_activate(ex, draw->pass)) {
        vk_exec_required_graphics_unavailable(ex, draw->opcode, "retained graphics pass changed before activation");
        return 0;
    }
    if (draw->hud_incomplete) vk_dlaa_hud_incomplete();
    uint32_t feedback = draw->feedback.sampled & draw->feedback.layouts;
    if ((draw->feedback.sampled & ex->fbl_mask) != feedback) {
        vk_exec_required_graphics_unavailable(ex, draw->opcode, "retained feedback layout changed before draw");
        return 0;
    }
    if (draw->feedback.dirty) vk_exec_frame.fb_draws++;
    return graphics_record_state(ex, &draw->state, draw->use.pipeline, draw->use.info, feedback,
                                 draw->mesh, 0, draw->direct_mesh, requirement, draw);
}

static int prepare_draw_phase(VkExec *ex, int prim, int32_t count, int restart, int mesh, int direct_mesh,
                              GraphicsCompatibilityPool *prepare) {
    RWT_CHAIN(work_prepare,RWT_REGION_DRAW_PREPARE);
    RWT_STAGE(work_target, RWT_STAGE_TARGET);
    DrawCtx *const cx = ex->dc;
    VkExecPoolRequirement *requirement = vk_exec_pool_requirement_begin();
    if (requirement && ((mesh && (!direct_mesh || !pool_mesh_leader)) ||
                        !resource_prep_mode() || !pool_early_on())) requirement = NULL;
    VkExecGraphicsDraw *draw = graphics_current;
    if (ex->render_disabled) {
        if (prepare) return 0;
        return vk_cond_draws_skip += ex->has_render_cond, draw_skipped(ex, mesh, SK_DISABLED);
    }
    cb_res(ex);
    fixed_require();
    if (draw && !draw->compatibility) return graphics_draw_activate(ex, draw, requirement);
    if (draw && draw->activated) {
        vk_exec_required_graphics_unavailable(ex, draw->opcode, "cannot replay an activated graphics draw");
        return 0;
    }
    int early_indices = prepare && !prepare->saturated;
    if (!early_indices && ex->pass_noatt) {   // reopen a no-attachment pass when this draw needs a larger viewport
        uint32_t w, h;
        vk_exec_noatt_dims(ex, &w, &h);
        if (ex->in_pass && (w > ex->pass_w || h > ex->pass_h)) vk_exec_pass_end(ex);
        if (!ex->in_pass) ex->rt_resolved = 0;
    }
    VkRect2D sc = {0};
    if (!early_indices) {
        if (!ex->in_pass) ex->dirty |= VK_EXEC_DIRTY_VIEWPORT | VK_EXEC_DIRTY_SCISSOR;
        vk_exec_pass_begin(ex);
        sc = vk_exec_scissor(ex);
        if (!sc.extent.width || !sc.extent.height) return prepare ? 0 : draw_skipped(ex, mesh, SK_SCISSOR);
    }
    if (!ex->prog) return prepare ? 0 : draw_skipped(ex, mesh, SK_NO_PROGRAM);
    RWT_STAGE_END(work_target);
    RWT_STAGE(work_shader, RWT_STAGE_SHADER);
    if (prog_lead_on()) prog_lead(ex->prog, mesh);
    if (n_skip_prog && skip_prog_wanted(ex->prog->serial)) return prepare ? 0 : draw_skipped(ex, mesh, SK_DISABLED);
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
        vs = shader_for(ex, vst, &has_vs, &vs_wait, 0);
        if (mesh) ts = shader_for(ex, NVN_STAGE_TASK, &has_ts, &ts_wait, 0);
        fs = shader_for(ex, NVN_STAGE_FS, &has_fs, &fs_wait, 0);
        if (memo && vs && !vs_wait && !fs_wait && (!has_fs || fs) && !vk_texture_deferred())
            memo_key(ex, gen, &cx->SM.k), cx->SM.vs = vs, cx->SM.fs = fs, cx->SM.has_fs = has_fs, cx->SM.valid = 1;
    }
    if (vk_texture_deferred()) { cx->SM.valid = 0; return 0; }
    if (!has_vs) return prepare ? 0 : draw_skipped(ex, mesh, SK_NO_VERTEX_STAGE);
    // A draw into a target the previous frame did not render (or into none) waits for a pending shader or pipeline:
    // one-shot draws (volumes and LUTs generated once, later only sampled) would leave their target empty for the
    // session. A draw into per-frame targets is skipped until they are ready and comes back next frame.
    int oneshot = -1, skip = pipe_skip_mode();   // -1: not looked up
    if (draw && (vs_wait || fs_wait || ts_wait)) {
        VkExecGraphicsResult result = VK_EXEC_GRAPHICS_READY;
        if (vs_wait) result = graphics_stage_select(ex, &ex->pipe, vst, 1, &vs);
        if (result == VK_EXEC_GRAPHICS_READY && fs_wait) result = graphics_stage_select(ex, &ex->pipe, NVN_STAGE_FS, 1, &fs);
        if (result == VK_EXEC_GRAPHICS_READY && ts_wait) result = graphics_stage_select(ex, &ex->pipe, NVN_STAGE_TASK, 1, &ts);
        if (result != VK_EXEC_GRAPHICS_READY) {
            if (prepare) prepare->result = result;
            else if (result != VK_EXEC_GRAPHICS_STOPPED)
                vk_exec_required_graphics_unavailable(ex, draw->opcode, "required graphics shader did not resolve");
            return 0;
        }
        vs_wait = fs_wait = ts_wait = 0;
    }
    if (vs_wait || fs_wait || ts_wait) {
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
    if (!vs || (has_fs && !fs) || (has_ts && !ts)) {
        if (prepare) return prepare->result = VK_EXEC_GRAPHICS_UNAVAILABLE, 0;
        if (draw) vk_exec_required_graphics_unavailable(ex, draw->opcode, "required graphics shader failed");
        return draw_skipped(ex, mesh, SK_SHADER_FAILED);
    }
    if (shader_skipped(vs) || shader_skipped(fs)) return prepare ? 0 : draw_skipped(ex, mesh, SK_POOL_OFF);
    if (vk_dlaa_skip_draw(ex, fs)) return prepare ? 0 : draw_skipped(ex, mesh, SK_DLAA);
    if (early_indices) {
        const GfxShader *selected[] = {vs, fs, ts};
        uint32_t kinds = 0;
        for (unsigned stage = 0; stage < sizeof selected / sizeof *selected; stage++) {
            uint32_t stage_kinds = vk_exec_pool_shader_kinds(selected[stage]);
            if (stage_kinds && !gfx_shader_has_pool_index_plan(selected[stage])) return 0;
            kinds |= stage_kinds;
        }
        // Flat-to-3D compatibility can select a real different image later. Its ordinary path remains separate.
        for (uint32_t kind = 0; kind < VK_POOL_KINDS; kind++)
            if ((kinds >> kind & 1) && (pool_kind_type(kind) & 0xff) == 4) return 0;
        if (kinds) {
            VkExecGraphicsResult result = graphics_pool_prepare_selected(ex, draw, selected, kinds, 1, 1,
                prepare->attempted, prepare->pending, 1);
            if (result != VK_EXEC_GRAPHICS_READY) prepare->result = result;
        }
        return 0;
    }
    const GfxShader *flat_shaders[] = {vs, fs, ts};
    const int flat_stages[] = {vst, NVN_STAGE_FS, NVN_STAGE_TASK};
    int flat_needed = 0;
    if (draw) {
        for (int i = 0; i < 3; i++)
            if (!flat3d_stage(ex, flat_shaders[i], flat_stages[i], 0, 0, &flat_needed)) return 0;
    } else if (!flat3d_preflight(ex, flat_shaders, flat_stages, 3)) return 0;
    if (!ex->in_pass) vk_exec_pass_begin(ex);
    if (vk_texture_deferred()) return 0;
    RWT_STAGE_END(work_shader);
    RWT_STAGE(work_pipeline, RWT_STAGE_PIPELINE);
    GraphicsFeedback feedback = {0};
    int indirect_mesh = draw && draw->opcode == OP_DRAW_MESH_IND;
    uint32_t fbl;
    if (draw) {
        int mode = vk_ctx()->feedback;
        uint32_t sampled = mode != VK_FEEDBACK_OFF && fs ? feedback_scan(ex, fs) : 0;
        if (vk_texture_deferred()) return 0;
        feedback = feedback_plan(ex, sampled, flat_needed || indirect_mesh, ex->tonemap_extent.width != 0, mode);
        fbl = feedback.sampled & feedback.layouts;
    } else fbl = RWT_CALL(RWT_STAGE_TARGET, feedback_prepare(ex, fs));
    VkPipeState s = ex->pipe;
    s.vs = vs, s.fs = fs, s.ts = ts;
    int hud_incomplete = ex->hud_alpha_attachment && !vk_hud_alpha_pipeline(&s);
    if (!draw && hud_incomplete) vk_dlaa_hud_incomplete();
    s.feedback = (uint8_t)((fbl & 0xff ? 1 : 0) | (fbl & 0x100 ? 2 : 0));
    s.prim = (uint8_t)prim;
    s.depth_minus_w = (uint8_t)(nvn_depth_minus_w() != 0);
    s.y_flip = 1;
    s.prim_restart = (uint8_t)(restart != 0);
    if (draw) {
        if (draw->use.revision && memcmp(&draw->state, &s, sizeof s)) {
            vk_exec_pool_grant_release(&draw->pool_grant);
            vk_pipeline_graphics_release(&draw->use);
        }
        draw->state = s;
        VkExecGraphicsResult result = graphics_pipeline_ready(ex, draw, 1);
        if (result == VK_EXEC_GRAPHICS_READY && !flat_needed)
            result = graphics_pool_prepare(ex, draw, 1, prepare != NULL,
                                           prepare ? prepare->attempted : (RcRegistryPosition){0},
                                           prepare ? prepare->pending : NULL, 0);
        if (prepare) {
            if (result != VK_EXEC_GRAPHICS_READY) prepare->result = result;
            return 0;
        }
        if (result == VK_EXEC_GRAPHICS_READY) result = graphics_scratch_ready(ex, draw, 1);
        if (result != VK_EXEC_GRAPHICS_READY) {
            int ordered_gpa = result == VK_EXEC_GRAPHICS_NEEDS_ORDERED && vk_texture_deferred();
            if (result != VK_EXEC_GRAPHICS_STOPPED && result != VK_EXEC_GRAPHICS_NOOP && !ordered_gpa)
                vk_exec_required_graphics_unavailable(ex, draw->opcode, "required graphics pipeline or bindings unavailable");
            return 0;
        }
        draw->activated = 1;
        if (flat_needed && !flat3d_preflight(ex, flat_shaders, flat_stages, 3)) {
            vk_exec_required_graphics_unavailable(ex, draw->opcode, "required graphics texture copy did not settle");
            return 0;
        }
        if (indirect_mesh) {
            VK_MEM_USE(draw->indirect);
            if (!mesh_ring_entry(ex, draw->payload, &draw->indirect, &draw->mesh_ring_offset)) {
                vk_exec_required_graphics_unavailable(ex, draw->opcode, "indirect mesh arguments could not be prepared");
                return 0;
            }
        }
        if (!ex->in_pass) vk_exec_pass_begin(ex);
        feedback_apply(ex, &feedback, 1);
        if (!ex->in_pass || vk_texture_deferred() || vk_exec_recording_failed() ||
            (feedback.sampled & ex->fbl_mask) != fbl) {
            vk_exec_required_graphics_unavailable(ex, draw->opcode, "selected graphics feedback layout changed");
            return 0;
        }
        if (hud_incomplete) vk_dlaa_hud_incomplete();
        RWT_STAGE_END(work_pipeline);
        return graphics_record_state(ex, &draw->state, draw->use.pipeline, draw->use.info, fbl, mesh, 0, direct_mesh,
                                     requirement, draw);
    }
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
    if (oneshot > 0 && oneshot_budget_on()) {
        budget = frame_wait();
        wait_ms = oneshot_ms(budget, mesh, &s);
        if (wait_ms) t0 = kern_now_ns();
    } else if (oneshot > 0) {
        wait_ms = ONESHOT_WAIT_MS;
    } else if (skip < 2 && count <= 6 && (uint64_t)sc.extent.width * sc.extent.height * 2 >= (uint64_t)ex->pass_w * ex->pass_h) {
        budget = frame_wait(), fullscreen = 1;
        wait_ms = (uint32_t)(*budget / 1000000);
        if (wait_ms) t0 = kern_now_ns();
    } else {
        budget = link_budget();
        // A frame that has left a draw out already is not shown, or is shown without that draw (pending_draws,
        // vk_backend.c frame_hold): a wait for another pipeline would only make it later.
        wait_ms = pending_draws ? 0 : (uint32_t)(*budget / 1000000);
        if (wait_ms > LINK_DRAW_MS) wait_ms = LINK_DRAW_MS;
        linking = wait_ms != 0;
        if (!wait_ms) budget = NULL;
    }
    // The previous draw's pipeline while its state repeats (PM, NX2NAVI_PIPE_MEMO=0 turns it off): the cache key is made
    // from the state alone, and a pipeline once found only changes from its fast link to its optimised build, read
    // from the info the cache entry keeps.
    VkPipeline p;
    const char *why = NULL;
    uint64_t w0 = 0, m0 = 0;   // m0: when the lookup missed (wait_note)
    int kind = WK_LINK;
    if (pipe_memo_on() && cx->PM.valid && !memcmp(&cx->PM.s, &s, sizeof s)) {
        info = cx->PM.info, pending = 0;
        p = __atomic_load_n(&info->pipeline, __ATOMIC_ACQUIRE);
    } else {
        // Nearly every draw finds its pipeline, so the first lookup waits for nothing and the clock is read only for a
        // draw that missed. A miss first has the rest of the submission read ahead (vk_exec_ahead: the stage libraries
        // of the later draws' pipelines build on the workers from here on), inside this draw's wait budget.
        p = vk_pipeline_graphics_async(&s, &info, &pending, 0);
        if (pending) {
            m0 = kern_now_ns();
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
            if (wait_ms && linking && mesh && building > MESH_WAIT_MS) wait_ms = 0;
            if (wait_ms) p = vk_pipeline_graphics_async(&s, &info, &pending, wait_ms);
        }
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
                p = vk_pipeline_graphics_async(&s, &info, &pending, oneshot_ms(pool, mesh, &s));
                pool_charge(pool, b0);
            } else {
                p = vk_pipeline_graphics_async(&s, &info, &pending, ONESHOT_WAIT_MS);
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
            p = vk_pipeline_graphics_async(&s, &info, &pending, (uint32_t)(*last / 1000000));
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
    VkExecGraphicsResult standins = graphics_standins_ready(ex, info, 1);
    if (standins != VK_EXEC_GRAPHICS_READY) {
        if (standins == VK_EXEC_GRAPHICS_STOPPED) vk_exec_cancel_temporal_preparation();
        else vk_exec_required_graphics_unavailable(ex, 0, "selected compatibility storage-image stand-ins unavailable");
        return 0;
    }
    return graphics_record_state(ex, &s, p, info, fbl, mesh, 0, direct_mesh, requirement, NULL);
}

static int prepare_draw_ex(VkExec *ex, int prim, int32_t count, int restart, int mesh, int direct_mesh) {
    return prepare_draw_phase(ex, prim, count, restart, mesh, direct_mesh, NULL);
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
    NVNbufferRange vin[16];      // compatibility inputs of MQ.vb[nvb - 1], under vk_mem_gen vgen
    uint64_t vgen;
    uint32_t vused;
    int vlegacy;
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
// being replayed (B, DS), which then stay true for its next draw: uniform buffers (through ubo_info, so with
// mo_ovr), the support buffer and sampled textures. An allocated set is written here (or the last one reused when it
// would hold the same); a pushed set is pushed by mo_emit. 0 for a pipeline with storage buffers, images or texel
// buffers (not drawn again).
static int mo_desc(VkExec *ex, const VkPipeInfo *info, MoDraw *q) {
    if (info->n_bindings > MAX_BINDINGS || info->pool) return 0;
    uint32_t total = 0;
    for (uint32_t i = 0; i < info->n_bindings; i++) total += info->bindings[i].count ? info->bindings[i].count : 1;
    if (total > MAX_DESC) return 0;
    binding_manifest_begin(ex);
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
            for (uint32_t k = 0; k < cnt; k++) {
                o[k].buffer = ubo_info(ex, st, r->slot + (int)k);
                if (!o[k].buffer.buffer) { binding_manifest_cancel(ex); return 0; }
            }
        } else if (b->kind == GFX_RES_SSBO && !(r->flags & 1)) {   // read only: instance data of foliage and such
            for (uint32_t k = 0; k < cnt; k++) {
                o[k].buffer = ssbo_info(ex, st, r, 0);
                if (!o[k].buffer.buffer) { binding_manifest_cancel(ex); return 0; }
            }
        } else if (b->kind == GFX_RES_TEX && b->type != VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER) {
            vk_texture_lock();
            for (uint32_t k = 0; k < cnt; k++) {
                int slot = r->slot + (int)k;
                VkImage image = VK_NULL_HANDLE;
                tex_info(ex, r, slot >= 0 && slot < 128 ? ex->tex[st][slot] : 0, 0, r->separate, &o[k].image, &image, NULL);
                if (vk_exec_recording_failed()) break;
                if (!vk_texture_deferred()) binding_manifest_select(ex, nd+k, image);
            }
            vk_texture_unlock();
        } else {
            binding_manifest_cancel(ex);
            return 0;
        }
        nd += cnt;
    }
    if (vk_texture_deferred() || vk_exec_recording_failed()) { binding_manifest_cancel(ex); return 0; }
    binding_manifest_publish(ex);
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

// Motion is emitted within its collection scene. Common streams already belong to that scene's native
// vertex capture. Only a transformed shader's additional inputs need the compatibility resolver.
static uint32_t mo_vertex_buffers(VkExec *ex, const VkPipeState *state, const VkPipeInfo *info) {
    const VkExecGraphicsDraw *draw = graphics_current;
    const GraphicsVertices *primary = draw && draw->activated && !draw->compatibility && MQ.fence == ex->fence &&
        !rc_registry_position_compare(draw->read_position, vk_exec_resource_position()) ? &draw->vertices : NULL;
    uint32_t used = graphics_vertex_stream_mask(state, info);
    int legacy = !primary || !(primary->exact & used);
    uint64_t gen = legacy ? vk_mem_gen() : 0;
    if (legacy && MQ.nvb && MQ.vlegacy && MQ.vused == used && MQ.vgen == gen &&
        !memcmp(MQ.vin, ex->vbuf, sizeof MQ.vin)) {
        const MoVb *last = &MQ.vb[MQ.nvb - 1];
        int same = 1;
        if (!vk_pipeline_vertex_input_dynamic())
            for (int b = 0; b < 16 && same; b++) same = last->str[b] == state->vstream[b].stride;
        if (same) return (uint32_t)MQ.nvb - 1;
    }

    MoVb candidate = {0};
    const GraphicsVertex *stream = primary ? primary->streams : NULL;
    for (uint32_t b = 0; b < 17; b++) {
        uint32_t bit = 1u << b;
        candidate.b[b] = Z.zbuf;
        candidate.sz[b] = ZERO_BYTES;
        candidate.str[b] = b < 16 ? state->vstream[b].stride : 0;
        const GraphicsVertex *captured = primary && (primary->used & bit) ? stream++ : NULL;
        if (!(used & bit)) continue;
        const NVNbufferRange *range = &ex->vbuf[b];
        if (captured && (primary->exact & bit)) {
            const VkMemSpan *span = &captured->span;
            candidate.b[b] = span->buffer, candidate.o[b] = span->offset, candidate.sz[b] = span->avail;
            continue;
        }
        VkMemSpan span;
        if (!range->address || !vk_mem_resolve(range->address, 1, &span)) continue;
        VK_MEM_USE(span);
        candidate.b[b] = span.buffer, candidate.o[b] = span.offset;
        candidate.sz[b] = range->size && range->size < span.avail ? range->size : span.avail;
    }
    memcpy(MQ.vin, ex->vbuf, sizeof MQ.vin);
    MQ.vused = used;
    MQ.vgen = gen;
    MQ.vlegacy = legacy;
    if (MQ.nvb && !memcmp(&MQ.vb[MQ.nvb - 1], &candidate, sizeof candidate)) return (uint32_t)MQ.nvb - 1;
    MQ.vb = mo_grow(MQ.vb, &MQ.cvb, MQ.nvb + 1, sizeof *MQ.vb);
    MQ.vb[MQ.nvb] = candidate;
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
static int mo_prev_block(int index, const p_bind_buf *u, VkDescriptorBufferInfo *out,
                         VkUsnapLease leases[2], int *changed) {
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
    RcRegistryPosition position = vk_exec_resource_position();
    if (!found || vk_usnap_resolve_at(pa, n, LIM.ubo_align, position, out, &leases[0]) !=
        VK_USNAP_RESOLVE_READY) return 0;
    if (how == MVPREV_SELF) return 1;   // bound at the same address last frame: not written again
    VkDescriptorBufferInfo current;
    const uint8_t *map = vk_usnap_map();
    if (!map || vk_usnap_resolve_at(u->addr, n, 1, position, &current, &leases[1]) != VK_USNAP_RESOLVE_READY ||
        !vk_usnap_lease_valid_at(&leases[0], position)) return 0;
    uint64_t c2 = __builtin_ia32_rdtsc();
    MO.cyc[1] += c2 - c1;
    const uint8_t *cur = map + current.offset, *old = map + out->offset;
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
    static struct {
        uint64_t gen, addr, size;
        int index, r, changed;
        VkDescriptorBufferInfo out;
        VkUsnapLease leases[2];
    } bc[4096];
    uint32_t i = (uint32_t)((u->addr ^ (uint64_t)index << 56 ^ u->size << 40) * 0x9E3779B97F4A7C15ull >> 52);
    if (bc[i].r && bc[i].gen == mo_gen && bc[i].addr == u->addr && bc[i].size == u->size &&
        bc[i].index == index && vk_usnap_lease_valid(&bc[i].leases[0]) &&
        (!bc[i].leases[1].capture || vk_usnap_lease_valid(&bc[i].leases[1]))) {
        *out = bc[i].out, *changed = bc[i].changed;
        return bc[i].r;
    }
    VkUsnapLease leases[2] = {0};
    if (!mo_prev_block(index, u, out, leases, changed)) return 0;
    bc[i].gen = mo_gen, bc[i].addr = u->addr, bc[i].size = u->size, bc[i].index = index;
    bc[i].r = 1, bc[i].changed = *changed, bc[i].out = *out;
    memcpy(bc[i].leases, leases, sizeof leases);
    return 1;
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
        pipe = __atomic_load_n(&info->pipeline, __ATOMIC_ACQUIRE);   // its optimised build once swapped in
        if (!pipe) return;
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
    // Resolve only the previous-bank slots this motion layout consumes. A missing current substitute
    // declines this secondary draw rather than replacing its pose with zero or live bytes.
    for (uint32_t i = 0; i < info->n_bindings; i++) {
        const VkPipeBinding *binding = &info->bindings[i];
        if (binding->kind != GFX_RES_UBO || binding->stage != GFX_STAGE_VS) continue;
        uint32_t count = binding->count ? binding->count : 1;
        for (uint32_t k = 0; k < count; k++) {
            int slot = binding->res->slot + (int)k;
            if (slot < 18 || slot > 31) continue;
            int bank = slot - 15;
            VkDescriptorBufferInfo current = bank == 4 ? cam : have >> bank & 1 ? prevb[bank] :
                ubo_info_for(ex, NVN_STAGE_VS, bank, 0);
            if (!current.buffer) return;
            cx->mo_ovr[NVN_STAGE_VS][slot] = current;
        }
    }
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
    q->vb = mo_vertex_buffers(ex, &ms, info);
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

// Native mesh pipelines declare the fragment shading rate dynamic on supported GPUs.
static void mesh_shading_rate(VkExec *ex) {
    static PFN_vkCmdSetFragmentShadingRateKHR fn;
    static int looked;
    if (!__atomic_load_n(&looked, __ATOMIC_ACQUIRE)) {   // as draw_mesh_fn: the pointer before the flag
        if (vk_ctx()->has_vrs)
            fn = (PFN_vkCmdSetFragmentShadingRateKHR)vkGetDeviceProcAddr(vk_ctx()->device, "vkCmdSetFragmentShadingRateKHR");
        __atomic_store_n(&looked, 1, __ATOMIC_RELEASE);
    }
    if (!fn) return;
    rec_shading_rate(fn, ex->cb, 1);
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
// A conversion worker owns the CPU transformations. The ordered draw obtains the resulting immutable shaders and
// prepares their native compute pipelines through the same provider as an ordinary dispatch.
typedef enum {
    MFB_TRANSFORM_PENDING, MFB_TRANSFORM_READY, MFB_TRANSFORM_STOPPED, MFB_TRANSFORM_TERMINAL,
    MFB_TRANSFORM_ATTEMPT_FAILED,
} MfbTransformResult;

typedef struct {
    const GfxShader *ms, *ts;
    MeshFbInfo mi, ti;
} MfbTransformKey;

typedef struct MfbWorker MfbWorker;
struct MfbCs {
    MfbTransformKey key;
    MfbTransformResult result;
    const GfxShader *cs_mesh, *cs_task;
    struct MfbCs *next;
    MfbWorker *worker;
    char failure[160];
};

struct MfbWorker {
    PlatThread *thread;
    int raised;
};

typedef struct {
    const MfbCs *transform;
    uint32_t mask;
    uint8_t type[32];
    const GfxShader *vs;
} MfbVs;

#define MFB_TAB 4096
static MfbCs *mfb_cs_tab[MFB_TAB];
static MfbVs mfb_vs_tab[MFB_TAB];
static struct {
    PlatMutex lock;
    PlatCond wake;
    MfbWorker workers[4];
    unsigned threads, active_inline;
    int closed, joining, joined;
    MfbCs *head, *tail;
} MFB = {.lock = PLAT_MUTEX_INIT, .wake = PLAT_COND_INIT};

static int mfb_worker_count(void);
static const GfxShader *mfb_module(const MfbTransformKey *key, int stage, char *err, size_t cap, int *retryable);

static int mfb_transform_key(VkExec *ex, const GfxShader *ms, const GfxShader *ts, MfbTransformKey *key,
                             char *failure, size_t capacity) {
    *key = (MfbTransformKey){.ms = ms, .ts = ts};
    const uint8_t *ctl, *code;
    uint32_t len;
    if (!find_stage_scan(ex->prog, NVN_STAGE_MESH, &ctl, &code, &len) || len < 0x80) {
        snprintf(failure, capacity, "missing mesh program header");
        return 0;
    }
    if (!meshfb_info(ctl, code, NVN_STAGE_MESH, &key->mi, failure, capacity)) return 0;
    if (key->mi.has_task != !!ts) {
        snprintf(failure, capacity, "mesh payload expects a different task stage");
        return 0;
    }
    if (ts) {
        if (!find_stage_scan(ex->prog, NVN_STAGE_TASK, &ctl, &code, &len)) {
            snprintf(failure, capacity, "missing task program header");
            return 0;
        }
        if (!meshfb_info(ctl, code, NVN_STAGE_TASK, &key->ti, failure, capacity)) return 0;
    }
    return 1;
}

// The only persistent cache key is the immutable original shader pair plus the validated program layout.
static int mfb_key_equal(const MfbTransformKey *a, const MfbTransformKey *b) {
    return a->ms == b->ms && a->ts == b->ts &&
        !memcmp(&a->mi, &b->mi, sizeof a->mi) && !memcmp(&a->ti, &b->ti, sizeof a->ti);
}

static unsigned mfb_cache_index(const MfbTransformKey *key) {
    unsigned at = (unsigned)((((uintptr_t)key->ms >> 4) * 0x9e3779b1u) ^
                             (((uintptr_t)key->ts >> 4) * 0x85ebca6bu)) & (MFB_TAB - 1);
    for (unsigned n = 0; n < MFB_TAB; n++, at = (at + 1) & (MFB_TAB - 1))
        if (!mfb_cs_tab[at] || mfb_key_equal(key, &mfb_cs_tab[at]->key)) return at;
    return MFB_TAB;
}

static int mfb_transform_stopped(void) {
    return vk_sync_stopping() || vk_device_is_lost();
}

static void mfb_publish_transform(MfbCs *entry) {
    char failure[sizeof entry->failure] = {0};
    int retryable = 0;
    const GfxShader *mesh = mfb_module(&entry->key, NVN_STAGE_MESH, failure, sizeof failure, &retryable);
    const GfxShader *task = mesh && entry->key.ts ?
        mfb_module(&entry->key, NVN_STAGE_TASK, failure, sizeof failure, &retryable) : NULL;
    int complete = mesh && (!entry->key.ts || task);
    plat_mutex_lock(&MFB.lock);
    MfbWorker *worker = entry->worker;
    if (worker && worker->raised) {
        plat_thread_set_priority(worker->thread, PLAT_PRIO_BELOW_NORMAL);
        worker->raised = 0;
    }
    entry->worker = NULL;
    if (MFB.closed || mfb_transform_stopped()) entry->result = MFB_TRANSFORM_STOPPED;
    else if (complete) {
        entry->cs_mesh = mesh;
        entry->cs_task = task;
        mesh = task = NULL;
        entry->result = MFB_TRANSFORM_READY;
    } else {
        snprintf(entry->failure, sizeof entry->failure, "%s", failure[0] ? failure : "conversion refused");
        entry->result = retryable ? MFB_TRANSFORM_ATTEMPT_FAILED : MFB_TRANSFORM_TERMINAL;
    }
    plat_cond_broadcast(&MFB.wake);
    plat_mutex_unlock(&MFB.lock);

    // These shaders were never installed in a pipeline key. Published shaders are retired after that cache.
    gfx_shader_release_private(mesh);
    gfx_shader_release_private(task);
    if (!worker) {
        plat_mutex_lock(&MFB.lock);
        MFB.active_inline--;
        plat_cond_broadcast(&MFB.wake);
        plat_mutex_unlock(&MFB.lock);
    }
}

static void mfb_worker(void *context) {
    MfbWorker *worker = context;
    plat_thread_priority(PLAT_PRIO_BELOW_NORMAL);
    for (;;) {
        plat_mutex_lock(&MFB.lock);
        while (!MFB.closed && !MFB.head) plat_cond_wait(&MFB.wake, &MFB.lock);
        if (MFB.closed) { plat_mutex_unlock(&MFB.lock); return; }
        MfbCs *entry = MFB.head;
        if (!(MFB.head = entry->next)) MFB.tail = NULL;
        entry->next = NULL;
        entry->worker = worker;
        plat_mutex_unlock(&MFB.lock);
        mfb_publish_transform(entry);
    }
}

static void mfb_promote_locked(MfbCs *entry) {
    if (entry->worker) {
        MfbWorker *worker = entry->worker;
        if (!worker->raised) {
            plat_thread_set_priority(worker->thread, PLAT_PRIO_NORMAL);
            worker->raised = 1;
        }
        return;
    }
    if (entry == MFB.head) return;
    for (MfbCs *prior = MFB.head; prior && prior->next; prior = prior->next) {
        if (prior->next != entry) continue;
        prior->next = entry->next;
        if (MFB.tail == entry) MFB.tail = prior;
        entry->next = MFB.head;
        MFB.head = entry;
        break;
    }
}

// allow_start is set only inside the parked ordered owner. A frontend probe never starts native or CPU work.
static MfbTransformResult mfb_transform_prepare(const MfbTransformKey *key, int allow_start, MfbCs **use) {
    *use = NULL;
    if (mfb_transform_stopped()) return MFB_TRANSFORM_STOPPED;
    if (allow_start) plat_mutex_lock(&MFB.lock);
    else if (!plat_mutex_trylock(&MFB.lock)) return MFB_TRANSFORM_PENDING;
    if (MFB.closed || mfb_transform_stopped()) {
        plat_mutex_unlock(&MFB.lock);
        return MFB_TRANSFORM_STOPPED;
    }
    unsigned at = mfb_cache_index(key);
    if (at == MFB_TAB) {
        plat_mutex_unlock(&MFB.lock);
        return MFB_TRANSFORM_TERMINAL;
    }
    MfbCs *entry = mfb_cs_tab[at];
    int inline_conversion = 0;
    if (allow_start && (!entry || entry->result == MFB_TRANSFORM_ATTEMPT_FAILED)) {
        if (!entry) {
            entry = calloc(1, sizeof *entry);
            if (!entry) {
                plat_mutex_unlock(&MFB.lock);
                return MFB_TRANSFORM_ATTEMPT_FAILED;
            }
            mfb_cs_tab[at] = entry;
        }
        *entry = (MfbCs){.key = *key, .result = MFB_TRANSFORM_PENDING};
        if (!MFB.threads) {
            for (int i = 0, wanted = mfb_worker_count(); i < wanted; i++) {
                MfbWorker *worker = &MFB.workers[MFB.threads];
                worker->thread = plat_thread_new(mfb_worker, worker, "mesh transform");
                if (!worker->thread) break;
                MFB.threads++;
            }
        }
        if (MFB.threads) {
            if (MFB.tail) MFB.tail->next = entry;
            else MFB.head = entry;
            MFB.tail = entry;
            plat_cond_signal(&MFB.wake);
        } else {
            MFB.active_inline++;
            inline_conversion = 1;
        }
    }
    *use = entry;
    MfbTransformResult result = entry ? entry->result : MFB_TRANSFORM_PENDING;
    if (allow_start && entry && result == MFB_TRANSFORM_PENDING && !inline_conversion)
        mfb_promote_locked(entry);
    plat_mutex_unlock(&MFB.lock);
    if (!inline_conversion) return result;
    mfb_publish_transform(entry);
    plat_mutex_lock(&MFB.lock);
    result = entry->result;
    plat_mutex_unlock(&MFB.lock);
    return result;
}

static MfbTransformResult mfb_transform_wait(MfbCs *entry) {
    plat_mutex_lock(&MFB.lock);
    while (!MFB.closed && !mfb_transform_stopped() && entry->result == MFB_TRANSFORM_PENDING)
        plat_cond_wait_ms(&MFB.wake, &MFB.lock, 100);
    MfbTransformResult result = MFB.closed || mfb_transform_stopped() ? MFB_TRANSFORM_STOPPED : entry->result;
    plat_mutex_unlock(&MFB.lock);
    return result;
}

void vk_exec_draw_mfb_stop(void) {
    plat_mutex_lock(&MFB.lock);
    while (MFB.joining) plat_cond_wait(&MFB.wake, &MFB.lock);
    if (MFB.joined) { plat_mutex_unlock(&MFB.lock); return; }
    MFB.closed = MFB.joining = 1;
    for (MfbCs *entry = MFB.head; entry; entry = entry->next) entry->result = MFB_TRANSFORM_STOPPED;
    MFB.head = MFB.tail = NULL;
    unsigned threads = MFB.threads;
    plat_cond_broadcast(&MFB.wake);
    plat_mutex_unlock(&MFB.lock);
    for (unsigned i = 0; i < threads; i++) plat_thread_join(MFB.workers[i].thread);
    plat_mutex_lock(&MFB.lock);
    while (MFB.active_inline) plat_cond_wait(&MFB.wake, &MFB.lock);
    MFB.joining = 0;
    MFB.joined = 1;
    plat_cond_broadcast(&MFB.wake);
    plat_mutex_unlock(&MFB.lock);
}

// The backend calls only after stopping replay and healthy shared pipeline teardown.
void vk_exec_draw_mfb_shutdown(void) {
    if (vk_device_is_lost()) return;
    vk_exec_draw_mfb_stop();
    for (unsigned i = 0; i < MFB_TAB; i++) {
        MfbCs *entry = mfb_cs_tab[i];
        if (entry) {
            gfx_shader_release_private(entry->cs_task);
            gfx_shader_release_private(entry->cs_mesh);
            free(entry);
            mfb_cs_tab[i] = NULL;
        }
        gfx_shader_release_private(mfb_vs_tab[i].vs);
        mfb_vs_tab[i] = (MfbVs){0};
    }
}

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

static int mfb_worker_count(void) {
    const char *v = cfg_value("NX2NAVI_MESH_FALLBACK_WORKERS");
    int n = strcmp(v, "auto") ? atoi(v) : (int)plat_cpu_usable() / 4;
    return n < 1 ? 1 : n > 4 ? 4 : n;
}

static const GfxShader *mfb_module(const MfbTransformKey *e, int stage, char *err, size_t cap, int *retryable) {
    const GfxShader *src = stage == 6 ? e->ts : e->ms;
    uint64_t n, on = 0;
    const uint32_t *w = gfx_shader_spirv(src, &n);
    uint32_t base = mfb_binding_base(src);
    uint32_t *out = stage == 6 ? meshfb_task_cs(w, n, &e->ti, base, &on, err, cap)
                               : meshfb_mesh_cs(w, n, &e->mi, base, e->ti.payload_bytes / 4, &on, err, cap);
    if (!out) {
        *retryable = !strcmp(err, "out of memory");
        return NULL;
    }
    static const int task_slots[1] = {MESHFB_CB_TASK}, mesh_slots[3] = {MESHFB_CB_TASK, MESHFB_CB_MESH, MESHFB_CB_LIST};
    char *res = stage == 6 ? meshfb_res_json(gfx_shader_res_json(src), base, task_slots, 1)
              : e->mi.has_task ? meshfb_res_json(gfx_shader_res_json(src), base, mesh_slots, 3)
                               : meshfb_res_json(gfx_shader_res_json(src), base + 1, mesh_slots + 1, 1);
    const GfxShader *s = res ? gfx_shader_own(out, on, res) : NULL;
    if (!s) {
        *retryable = 1;
        snprintf(err, cap, "could not own the transformed shader and reflection");
    }
    free(out), free(res);
    return s;
}

static const GfxShader *mfb_vs_get(const MfbCs *e, const GfxShader *fs) {
    GfxShaderIo fin[32];
    uint8_t type[32] = {0};
    uint32_t mask = fs ? gfx_shader_inputs(fs, fin) : 0;
    for (int g = 0; g < 32; g++)
        if (mask >> g & 1) type[g] = fin[g].type;
    uint32_t i = (uint32_t)((((uintptr_t)e >> 4) * 0x9e3779b1u) ^ (mask * 0x85ebca6bu)) & (MFB_TAB - 1);
    for (uint32_t k = 0; k < MFB_TAB; k++, i = (i + 1) & (MFB_TAB - 1)) {
        MfbVs *v = &mfb_vs_tab[i];
        if (v->transform && (v->transform != e || v->mask != mask || memcmp(v->type, type, 32))) continue;
        if (v->transform) return v->vs;
        static const char res[] = "{\"key\":\"meshfb\",\"stage\":\"vs\",\"notes\":[],\"cbufs\":[],\"sbufs\":[{\"binding\": 1, "
                                  "\"slot\": -1, \"cb_slot\": 66, \"cb_offset\": 0, \"flags\": 0}],\"textures\":[],\"images\":[]}";
        _Static_assert(MESHFB_CB_MESH == 66, "the vertex stage's reflection names the mesh buffer");
        uint64_t n = 0;
        uint32_t *w = meshfb_vs(&e->key.mi, mask, type, &n);
        const GfxShader *vs = w ? gfx_shader_own(w, n, res) : NULL;
        free(w);
        if (!vs) return NULL;
        *v = (MfbVs){.transform = e, .mask = mask, .vs = vs};
        memcpy(v->type, type, sizeof type);
        return vs;
    }
    rt_fatal("vk: mesh fallback: more than %d vertex stages", MFB_TAB);
}

typedef struct {
    const MfbTransformKey *key;
    MfbCs *entry;
    MfbTransformResult result;
} MfbTransformWork;

static int mfb_transform_parked(void *opaque) {
    MfbTransformWork *work = opaque;
    work->result = mfb_transform_prepare(work->key, 1, &work->entry);
    if (work->result == MFB_TRANSFORM_PENDING) work->result = mfb_transform_wait(work->entry);
    return work->result != MFB_TRANSFORM_STOPPED;
}

static VkExecGraphicsResult mfb_transform_ready(VkExec *ex, const MfbTransformKey *key, int ordered, MfbCs **out) {
    if (*out) return VK_EXEC_GRAPHICS_READY;
    MfbTransformWork work = {.key = key};
    work.result = mfb_transform_prepare(key, 0, &work.entry);
    if (work.result == MFB_TRANSFORM_PENDING || work.result == MFB_TRANSFORM_ATTEMPT_FAILED) {
        if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
        VkSyncProgressResult progress = vk_exec_graphics_progress_prepare(ex, mfb_transform_parked, &work);
        if (progress != VK_SYNC_PROGRESS_COMPLETE)
            return progress == VK_SYNC_PROGRESS_UNAVAILABLE ? VK_EXEC_GRAPHICS_UNAVAILABLE : VK_EXEC_GRAPHICS_STOPPED;
    }
    if (work.result == MFB_TRANSFORM_STOPPED) return VK_EXEC_GRAPHICS_STOPPED;
    if (work.result == MFB_TRANSFORM_READY) {
        *out = work.entry;
        return VK_EXEC_GRAPHICS_READY;
    }
    rt_log("vk: mesh stage conversion failed (%s)", work.entry && work.entry->failure[0] ?
           work.entry->failure : "no usable transform owner");
    return VK_EXEC_GRAPHICS_UNAVAILABLE;
}

typedef struct {
    MfbPhaseUse *phase;
    VkComputePipelineResult result;
    VkComputePipelinePending pending;
} MfbCompiler;

static int mfb_compute_parked(void *opaque) {
    MfbCompiler *compiler = opaque;
    MfbPhaseUse *phase = compiler->phase;
    do {
        compiler->result = vk_pipeline_compute_prepare(phase->shader, 1, &phase->pipeline, &phase->info,
                                                       &compiler->pending);
        if (compiler->result != VK_COMPUTE_PENDING) return compiler->result != VK_COMPUTE_STOPPED;
    } while (vk_pipeline_compute_wait(&compiler->pending));
    compiler->result = VK_COMPUTE_STOPPED;
    return 0;
}

static VkExecGraphicsResult mfb_compute_ready(VkExec *ex, MfbPhaseUse *phase, int ordered) {
    if (!phase->shader || (phase->pipeline && phase->info)) return VK_EXEC_GRAPHICS_READY;
    MfbCompiler compiler = {.phase = phase};
    compiler.result = vk_pipeline_compute_prepare(phase->shader, 0, &phase->pipeline, &phase->info, &compiler.pending);
    if (compiler.result == VK_COMPUTE_PENDING) {
        if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
        VkSyncProgressResult progress = vk_exec_graphics_progress_prepare(ex, mfb_compute_parked, &compiler);
        if (progress != VK_SYNC_PROGRESS_COMPLETE)
            return progress == VK_SYNC_PROGRESS_UNAVAILABLE ? VK_EXEC_GRAPHICS_UNAVAILABLE : VK_EXEC_GRAPHICS_STOPPED;
    }
    if (compiler.result == VK_COMPUTE_STOPPED) return VK_EXEC_GRAPHICS_STOPPED;
    if (compiler.result == VK_COMPUTE_READY && phase->pipeline && phase->info &&
        (!phase->info->pool || pool_on())) return VK_EXEC_GRAPHICS_READY;
    rt_log("vk: transformed mesh compute dependency failed (%s, Vulkan %d)",
           compiler.pending.failure ? compiler.pending.failure : "unusable compute layout", compiler.pending.error);
    return VK_EXEC_GRAPHICS_UNAVAILABLE;
}

typedef struct {
    VkMeshFbResult result;
    VkMeshFbFailure failure;
} MfbProviderWork;

static int mfb_allocation_ready(const VkMeshFbFailure *failure) {
    RcBudgetReadiness now;
    resource_core_budget_readiness(1, &now);
    if (failure->child.owner_full)
        return resource_core_vma_dependency_ready(&failure->child, &now);
    if (failure->child.selected && failure->admission == RC_ADMISSION_NO_RECORDS)
        // One free record cannot prove that all five children can be charged.
        return 0;
    return resource_core_budget_peak_ready(&failure->peak, &now);
}

static int mfb_storage_possible(const RcAdmissionVector *peak) {
    const VkPhysicalDeviceMemoryProperties *mem = &vk_ctx()->mem_props;
    for (uint32_t heap = 0; heap < RC_BUDGET_GPU_HEAPS; ++heap)
        if (peak->amount[RC_BUDGET_GPU_FIRST + heap] &&
            (heap >= mem->memoryHeapCount || peak->amount[RC_BUDGET_GPU_FIRST + heap] > mem->memoryHeaps[heap].size))
            return 0;
    return 1;
}

static int mfb_provider_parked(void *opaque) {
    MfbProviderWork *work = opaque;
    int retried_ready = 0;
    while (!mfb_transform_stopped()) {
        work->result = vk_meshfb_prepare(1, &work->failure);
        if (work->result != VK_MESHFB_PENDING) return work->result != VK_MESHFB_STOPPED;
        VkMeshFbFailure *failure = &work->failure;
        if ((failure->child.selected && !failure->child.owner_full && failure->admission == RC_ADMISSION_NO_RECORDS) ||
            (!failure->reason && !failure->child.selected) || !mfb_storage_possible(&failure->peak)) {
            work->result = VK_MESHFB_TERMINAL;
            return 1;
        }
        if (mfb_allocation_ready(failure)) {
            if (!retried_ready) {
                retried_ready = 1;
                continue;
            }
            work->result = VK_MESHFB_TERMINAL;
            return 1;
        }
        retried_ready = 0;
        while (!mfb_transform_stopped()) {
            RcBudgetProgress progress;
            resource_core_budget_service(1, &failure->peak, &progress);
            if (mfb_allocation_ready(failure)) break;
            resource_core_budget_wait_since(progress.event, 100);
        }
    }
    work->result = VK_MESHFB_STOPPED;
    return 0;
}

static VkExecGraphicsResult mfb_provider_ready(VkExec *ex) {
    MfbProviderWork work;
    work.result = vk_meshfb_prepare(0, &work.failure);
    if (work.result == VK_MESHFB_PENDING) {
        VkSyncProgressResult progress = vk_exec_graphics_progress_prepare(ex, mfb_provider_parked, &work);
        if (progress != VK_SYNC_PROGRESS_COMPLETE)
            return progress == VK_SYNC_PROGRESS_UNAVAILABLE ? VK_EXEC_GRAPHICS_UNAVAILABLE : VK_EXEC_GRAPHICS_STOPPED;
    }
    if (work.result == VK_MESHFB_READY) return VK_EXEC_GRAPHICS_READY;
    if (work.result == VK_MESHFB_STOPPED) return VK_EXEC_GRAPHICS_STOPPED;
    rt_log("vk: mesh fallback fixed resources (%s, admission %d, Vulkan %d)",
           work.failure.reason ? work.failure.reason : "no exact capacity progress",
           work.failure.admission, work.failure.error);
    return VK_EXEC_GRAPHICS_UNAVAILABLE;
}

static int mfb_primitive(const MfbDraw *mfb) {
    uint32_t indices = mfb->transform->key.mi.ipp;
    return indices == 1 ? NVN_DRAW_PRIMITIVE_POINTS : indices == 2 ? NVN_DRAW_PRIMITIVE_LINES : NVN_DRAW_PRIMITIVE_TRIANGLES;
}

static VkMeshFbArguments mfb_arguments(const VkExec *ex, const VkExecGraphicsDraw *draw) {
    const MfbDraw *mfb = draw->fallback;
    const MeshFbInfo *mesh = &mfb->transform->key.mi, *task = &mfb->transform->key.ti;
    uint32_t flags = mfb->ts ? VK_MESHFB_ARGUMENT_TASK : 0;
    if (vk_exec_probe_mesh_partial_allowed(draw->payload)) flags |= VK_MESHFB_ARGUMENT_PROBE_PARTIAL;
    return (VkMeshFbArguments){.scene = ex->fence, .ordinal = ex->resource_op,
        .flags = flags, .task_words = task->payload_bytes / 4, .task_fan = task->threads,
        .slot_words = meshfb_slot_words(mesh), .vertices = mesh->maxp * mesh->ipp};
}

static void mfb_final_compat(VkExecGraphicsDraw *draw, MfbFinalMode mode) {
    VkMemSpanCapture *indirect = draw->indirect_hold;
    MfbDraw *fallback = draw->fallback;
    draw->indirect_hold = NULL;
    draw->fallback = NULL;
    vk_exec_graphics_draw_release_gpa_inputs(draw);
    draw->fallback = fallback;
    draw->indirect_hold = indirect;
    fallback->final_mode = mode;
}

static VkExecGraphicsResult mfb_final_select(VkExec *ex, VkExecGraphicsDraw *draw, VkPipeState state) {
    MfbDraw *mfb = draw->fallback;
    GfxShader const *fs = NULL;
    VkExecGraphicsResult result = graphics_stage_select(ex, &state, NVN_STAGE_FS, 1, &fs);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    const GfxShader *vs = mfb_vs_get(mfb->transform, fs);
    if (!vs) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    state.vs = vs;
    state.fs = fs;
    state.ts = NULL;
    state.prim = (uint8_t)mfb_primitive(mfb);
    state.depth_minus_w = (uint8_t)(nvn_depth_minus_w() != 0);
    state.prim_restart = 0;
    state.y_flip = 1;
    state.feedback = 0;
    memset(state.vattr, 0, sizeof state.vattr);
    memset(state.vstream, 0, sizeof state.vstream);
    draw->state = state;
    return VK_EXEC_GRAPHICS_READY;
}


static VkExecGraphicsResult mfb_device_pointers_prepare(VkExec *ex, VkExecGraphicsDraw *draw, int early_final) {
    MfbDraw *mfb = draw->fallback;
    const GfxShader *selected[8] = {
        [NVN_STAGE_TASK]=mfb->task.shader, [NVN_STAGE_MESH]=mfb->mesh.shader,
        [NVN_STAGE_FS]=early_final ? draw->state.fs : NULL,
    };
    graphics_select_pointer_shaders(draw, selected);
    const int stages[] = {NVN_STAGE_TASK, NVN_STAGE_MESH, NVN_STAGE_FS};
    const GfxShader *authored[] = {mfb->ts, mfb->ms, selected[NVN_STAGE_FS]};
    int earlier_writer = 0;
    for (uint32_t i = 0; i < sizeof stages / sizeof stages[0]; i++) {
        int stage = stages[i];
        const GfxShader *shader = selected[stage];
        DevicePointerMode mode = earlier_writer ? DEVICE_POINTER_PHASE_DEPENDENT : DEVICE_POINTER_TRANSFORM_READONLY;
        VkExecGraphicsResult result = device_shader_pointers_prepare(ex, shader, stage, draw->read_position,
            &draw->pointer_sources, &draw->pointer_count, 1, mode);
        if (result != VK_EXEC_GRAPHICS_READY) return result;
        if (authored[i] && (gfx_shader_guest_writes(authored[i]) ||
            !gfx_shader_write_inventory_complete(authored[i]))) earlier_writer = 1;
    }
    VkExecGraphicsResult ready = graphics_required_device_inputs(ex, draw);
    if (ready == VK_EXEC_GRAPHICS_READY) mfb->selected_cb = ex->cb;
    return ready;
}

static VkExecGraphicsResult mfb_dependencies_ready(VkExec *ex, VkExecGraphicsDraw *draw,
                                                    RcRegistryPosition attempted, VkExecGpaSampleScope **pending) {
    MfbDraw *mfb = draw->fallback;
    const int early_final = !mfb->final_mode && !mfb->final_disabled;
    const VkPipeInfo *infos[] = {mfb->task.info, mfb->mesh.info, early_final ? draw->use.info : NULL};
    if (!infos[1] || (mfb->ts && !infos[0]) || (early_final && !infos[2])) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    VkExecGraphicsResult input = mfb_device_pointers_prepare(ex, draw, early_final);
    if (input != VK_EXEC_GRAPHICS_READY) return input;
    const GfxShader *shaders[] = {mfb->task.shader, mfb->mesh.shader, draw->state.fs};
    uint32_t kinds = 0;
    int needs_pool = 0;
    for (unsigned i = 0; i < 3; ++i) {
        if (!infos[i]) continue;
        VkExecGraphicsResult ready = graphics_standins_ready(ex, infos[i], 1);
        if (ready != VK_EXEC_GRAPHICS_READY) return ready;
        if (infos[i]->pool) {
            needs_pool = 1;
            kinds |= vk_exec_pool_shader_kinds(shaders[i]);
        }
    }
    if (needs_pool) {
        // Sampler-only pipelines still need set 2. One grant covers all actual phase bindings.
        VkExecGraphicsResult ready = vk_exec_pool_prepare_info(ex, kinds, &draw->pool_grant, 1, 1,
            attempted, pending, draw->pass);
        if (ready == VK_EXEC_GRAPHICS_COMPAT) return VK_EXEC_GRAPHICS_UNAVAILABLE;
        if (ready != VK_EXEC_GRAPHICS_READY) return ready;
    }
    VkExecGraphicsResult result = mfb_scratch_cohort_ready(ex, draw);
    if (result != VK_EXEC_GRAPHICS_READY || draw->storage) return result;
    // A missing task or disabled final is absent. A final layout chosen only after the
    // transform dispatches stays on the explicit compatibility path.
    VkExecStoragePhaseInput storage[] = {
        {.info = infos[0], .stage_override = NVN_STAGE_TASK},
        {.info = infos[1], .stage_override = NVN_STAGE_MESH},
        {.info = infos[2]},
    };
    result = vk_exec_storage_phase_prepare(ex, draw->opcode, storage,
        mfb->final_mode != MFB_FINAL_EXACT && !mfb->final_disabled ? 2 : 3, 1, &draw->storage);
    return result == VK_EXEC_GRAPHICS_COMPAT ? VK_EXEC_GRAPHICS_UNAVAILABLE : result;
}

static int mfb_draw_current(const VkExec *ex, const VkExecGraphicsDraw *draw, int check_pool_order) {
    const MfbDraw *mfb = draw->fallback;
    if (!mfb || !mfb->transform || !mfb->mesh.pipeline || (mfb->ts && !mfb->task.pipeline) || draw->activated ||
        !mfb->scratch_prepared || mfb->selected_cb != ex->cb)
        return 0;
    if (check_pool_order && draw->pool_grant && !vk_exec_pool_grant_current(ex, draw->pool_grant)) return 0;
    if (draw->indirect_hold && !vk_mem_span_capture_current(draw->indirect_hold, &draw->indirect)) return 0;
    if (mfb->final_mode) return 1;
    if (!draw->pass || (!mfb->final_disabled && !draw->use.revision) || !vk_exec_graphics_pass_current(ex, draw->pass))
        return 0;
    if (draw->sample_count) vk_texture_lock();
    int current = graphics_sample_prefix_current(draw);
    if (draw->sample_count) vk_texture_unlock();
    return current;
}

static VkExecGraphicsResult mfb_draw_prepare(VkExec *ex, VkExecGraphicsDraw *draw, int ordered,
                                             RcRegistryPosition attempted, VkExecGpaSampleScope **pending) {
    if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    if (!draw->fallback) {
        draw->fallback = calloc(1, sizeof *draw->fallback);
        if (!draw->fallback) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    }
    if (!draw->direct_mesh && !draw->indirect_hold) {
        const p_draw_mesh_ind *d = draw->payload;
        if (!graphics_argument_span(d->ind, 12, 4, &draw->indirect, &draw->indirect_hold)) {
            warn_once(W_INDIRECT, "indirect mesh draw arguments at %#llx are not backed or not aligned: skipped",
                      (unsigned long long)d->ind);
            return VK_EXEC_GRAPHICS_NOOP;
        }
    }
    MfbDraw *mfb = draw->fallback;
    mfb->selected_cb = ex->cb;
    VkExecGraphicsResult result;
    if (!mfb->transform) {
        result = graphics_stage_select(ex, &ex->pipe, NVN_STAGE_MESH, 1, &mfb->ms);
        if (result != VK_EXEC_GRAPHICS_READY) return result == VK_EXEC_GRAPHICS_COMPAT ? VK_EXEC_GRAPHICS_UNAVAILABLE : result;
        if (!mfb->ms) return VK_EXEC_GRAPHICS_NOOP;
        result = graphics_stage_select(ex, &ex->pipe, NVN_STAGE_TASK, 1, &mfb->ts);
        if (result != VK_EXEC_GRAPHICS_READY) return result == VK_EXEC_GRAPHICS_COMPAT ? VK_EXEC_GRAPHICS_UNAVAILABLE : result;
        MfbTransformKey key;
        char failure[160] = {0};
        if (!mfb_transform_key(ex, mfb->ms, mfb->ts, &key, failure, sizeof failure)) {
            rt_log("vk: transformed mesh program has no supported layout (%s)", failure);
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        }
        result = mfb_transform_ready(ex, &key, 1, &mfb->transform);
        if (result != VK_EXEC_GRAPHICS_READY) return result;
        mfb->uncertain_phase_writes = gfx_shader_guest_writes(mfb->ms) ||
                                     (mfb->ts && gfx_shader_guest_writes(mfb->ts));
        mfb->task.shader = mfb->transform->cs_task;
        mfb->mesh.shader = mfb->transform->cs_mesh;
    }
    result = mfb_provider_ready(ex);
    if (result == VK_EXEC_GRAPHICS_READY && draw->direct_mesh) {
        VkMeshFbArguments args = mfb_arguments(ex, draw);
        uint32_t requested = ((const p_draw_mesh *)draw->payload)->count;
        uint32_t available = vk_meshfb_requested_limit(&args);
        if (requested > available) {
            rt_log("vk: required mesh fallback operation %llu in scene %llu requests %u groups, current limit %u",
                   (unsigned long long)ex->resource_op, (unsigned long long)ex->fence, requested, available);
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        }
    }
    if (result == VK_EXEC_GRAPHICS_READY) result = mfb_compute_ready(ex, &mfb->task, 1);
    if (result == VK_EXEC_GRAPHICS_READY) result = mfb_compute_ready(ex, &mfb->mesh, 1);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    if (draw->pass && !vk_exec_graphics_pass_current(ex, draw->pass))
        return VK_EXEC_GRAPHICS_INVALIDATED;
    if (!draw->pass && !mfb->final_mode) {
        switch (vk_exec_graphics_pass_capture_reopen(ex, 1, &draw->pass)) {
        case VK_EXEC_GRAPHICS_PASS_READY: break;
        case VK_EXEC_GRAPHICS_PASS_NEEDS_ORDERED: return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
        case VK_EXEC_GRAPHICS_PASS_STOPPED: return VK_EXEC_GRAPHICS_STOPPED;
        case VK_EXEC_GRAPHICS_PASS_UNAVAILABLE: return VK_EXEC_GRAPHICS_UNAVAILABLE;
        case VK_EXEC_GRAPHICS_PASS_COMPAT: mfb->final_mode = MFB_FINAL_PASS_COMPAT; break;
        }
    }
    if (mfb->final_mode) return mfb_dependencies_ready(ex, draw, attempted, pending);
    const VkExecGraphicsPassShape *shape = vk_exec_graphics_pass_shape(draw->pass);
    if (ex->has_scissor) {
        int64_t scale = shape->pass_scale > 1 ? shape->pass_scale : 1;
        int64_t x = ex->scissor.x * scale, y = ex->scissor.y * scale;
        if (ex->scissor.w <= 0 || ex->scissor.h <= 0 || x >= shape->pass_w || y >= shape->pass_h ||
            x + ex->scissor.w * scale <= 0 || y + ex->scissor.h * scale <= 0) {
            mfb->final_disabled = 1;
            return mfb_dependencies_ready(ex, draw, attempted, pending);
        }
    }
    if (!draw->state.vs) {
        VkPipeState state = ex->pipe;
        memcpy(state.color_fmt, shape->pipe_color_fmt, sizeof state.color_fmt);
        state.depth_fmt = shape->pipe_depth_fmt;
        state.samples = (uint8_t)shape->pass_samples;
        result = mfb_final_select(ex, draw, state);
        if (result == VK_EXEC_GRAPHICS_COMPAT) {
            mfb_final_compat(draw, MFB_FINAL_SAMPLE_COMPAT);
            return mfb_dependencies_ready(ex, draw, attempted, pending);
        }
        if (result != VK_EXEC_GRAPHICS_READY) return result;
        if (shader_skipped(draw->state.vs) || shader_skipped(draw->state.fs) ||
            vk_dlaa_skip_draw_depth(shape->depth.image, draw->state.fs)) mfb->final_disabled = 1;
    }
    if (mfb->final_disabled) return mfb_dependencies_ready(ex, draw, attempted, pending);
    const GfxShaderRes *sample;
    if (mfb->uncertain_phase_writes && draw->state.fs &&
        gfx_shader_resources(draw->state.fs, GFX_RES_TEX, &sample)) {
        // No sample receipt captured before these dispatches can certify an overlapping source after them.
        mfb_final_compat(draw, MFB_FINAL_PHASE_DEPENDENT);
        return mfb_dependencies_ready(ex, draw, attempted, pending);
    }
    if (!draw->feedback_selected) {
        result = graphics_feedback_select(ex, draw, shape, 1, attempted, pending);
        if (result == VK_EXEC_GRAPHICS_COMPAT) {
            mfb_final_compat(draw, MFB_FINAL_SAMPLE_COMPAT);
            return mfb_dependencies_ready(ex, draw, attempted, pending);
        }
        if (result != VK_EXEC_GRAPHICS_READY) return result;
        draw->feedback_selected = 1;
    }
    result = graphics_pipeline_ready(ex, draw, 1);
    if (result == VK_EXEC_GRAPHICS_NOOP) { mfb->final_disabled = 1; return mfb_dependencies_ready(ex, draw, attempted, pending); }
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    return mfb_dependencies_ready(ex, draw, attempted, pending);
}

static int mfb_dispatch(VkExec *ex, uint32_t opcode, const MfbPhaseUse *phase, VkExecPoolGrant *pool,
                        VkExecStoragePhase *storage, uint32_t index, int stage, VkBuffer rec,
                        VkDeviceSize at, int check_pool_order) {
    const GfxShader *cs = phase->shader;
    if (!flat3d_preflight(ex, &cs, &stage, 1)) return 0;
    if (check_pool_order && phase->info->pool && !vk_exec_pool_grant_current(ex, pool)) return 0;
    VkExecStorageScope storage_scope = {0};
    ex->dc->mfb_stage = stage;
    if (storage && !vk_exec_storage_phase_enter(ex, storage, index, phase->info, &storage_scope)) {
        ex->dc->mfb_stage = 0;
        return 0;
    }
    bind_pipeline(ex, VK_PIPELINE_BIND_POINT_COMPUTE, phase->pipeline);
    VkExecGraphicsDraw *prior_draw = vk_exec_graphics_draw_enter(NULL);
    VkExecGraphicsScratch *previous = vk_exec_draw_graphics_scratch_enter(phase->scratch);
    VkExecPoolBindScope previous_pool = vk_exec_pool_bind_enter((VkExecPoolBindScope){
        .info = phase->info->pool ? phase->info : NULL, .grant = pool, .opcode = opcode});
    bind_resources(ex, phase->info);
    vk_exec_pool_bind_enter(previous_pool);
    vk_exec_draw_graphics_scratch_enter(previous);
    vk_exec_graphics_draw_enter(prior_draw);
    ex->dc->mfb_stage = 0;
    if (storage) vk_exec_storage_phase_leave(&storage_scope);
    if (vk_texture_deferred() || vk_exec_recording_failed()) return 0;
    VkPassMark *m = dispatch_mark(ex, cs, 0, 0, 0);
    if (storage && !vk_exec_storage_phase_begin(ex, storage, index)) {
        vk_pass_mark_end(ex->cb, m);
        return 0;
    }
    vkCmdDispatchIndirect(ex->cb, rec, at);
    if (storage) vk_exec_storage_phase_recorded(ex, storage, index);
    storage_images_written(ex);
    vk_pass_mark_end(ex->cb, m);
    ex->recorded++;
    return 1;
}

static VkExecGraphicsResult mfb_final_late(VkExec *ex, VkExecGraphicsDraw *draw, uint32_t *layouts) {
    if (ex->pass_noatt) ex->rt_resolved = 0;
    ex->dirty |= VK_EXEC_DIRTY_VIEWPORT | VK_EXEC_DIRTY_SCISSOR;
    vk_exec_pass_begin(ex);
    if (mfb_transform_stopped()) return VK_EXEC_GRAPHICS_STOPPED;
    if (!ex->in_pass || vk_texture_deferred() || vk_exec_recording_failed()) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    VkRect2D scissor = vk_exec_scissor(ex);
    if (!scissor.extent.width || !scissor.extent.height) return VK_EXEC_GRAPHICS_NOOP;
    VkExecGraphicsResult result = mfb_final_select(ex, draw, ex->pipe);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    if (shader_skipped(draw->state.vs) || shader_skipped(draw->state.fs) || vk_dlaa_skip_draw(ex, draw->state.fs))
        return VK_EXEC_GRAPHICS_NOOP;
    const GfxShader *fs = draw->state.fs;
    int stage = NVN_STAGE_FS, flat_needed = 0;
    if (!flat3d_stage(ex, fs, stage, 0, 0, &flat_needed) ||
        (flat_needed && !flat3d_preflight(ex, &fs, &stage, 1)))
        return VK_EXEC_GRAPHICS_UNAVAILABLE;
    if (!ex->in_pass) vk_exec_pass_begin(ex);
    if (!ex->in_pass || vk_texture_deferred() || vk_exec_recording_failed()) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    *layouts = feedback_prepare(ex, fs);
    if (!ex->in_pass || vk_texture_deferred() || vk_exec_recording_failed()) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    if (memcmp(draw->state.color_fmt, ex->pipe.color_fmt, sizeof draw->state.color_fmt) ||
        draw->state.depth_fmt != ex->pipe.depth_fmt || draw->state.samples != ex->pipe.samples)
        return VK_EXEC_GRAPHICS_UNAVAILABLE;
    draw->state.feedback = (uint8_t)((*layouts & 0xff ? 1 : 0) | (*layouts & 0x100 ? 2 : 0));
    if (ex->hud_alpha_attachment && !vk_hud_alpha_pipeline(&draw->state)) vk_dlaa_hud_incomplete();
    result = graphics_pipeline_ready(ex, draw, 1);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    // The final layout is chosen after the transformed phases. Prepare its selected formats without a prefix cut
    // or a retry of those already recorded phases.
    result = graphics_standins_ready(ex, draw->use.info, 1);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    if (draw->use.info->pool) {
        const uint32_t kinds = vk_exec_pool_shader_kinds(draw->state.fs);
        // Actual transformed output already exists. Only an earlier submitted scene can supply new pool room.
        result = vk_exec_pool_prepare_info(ex, kinds, &draw->pool_grant, 1, 0, (RcRegistryPosition){0}, NULL, NULL);
        if (result != VK_EXEC_GRAPHICS_READY) return result;
    }
    return mfb_late_scratch_ready(ex, draw);
}

static void mfb_draw(VkExec *ex, uint32_t count, const void *payload, int indirect) {
    const uint32_t opcode = indirect ? OP_DRAW_MESH_IND : OP_DRAW_MESH;
    VkExecGraphicsDraw *draw = graphics_current;
    if (!graphics_inputs_match(ex, opcode, payload, draw) || !mfb_draw_current(ex, draw, 0)) {
        vk_exec_required_graphics_unavailable(ex, opcode, "no current transformed mesh manifest");
        return;
    }
    DrawCtx *const cx = ex->dc;
    MfbDraw *mfb = draw->fallback;
    VkMemSpan *src = indirect ? &draw->indirect : NULL;
    if (src) {
        const p_draw_mesh_ind *d = payload;
        if (!graphics_argument_use(ex, opcode, d->ind, 12, src, &draw->indirect_hold)) return;
        VK_MEM_USE(*src);
    }
    cb_res(ex);
    fixed_require();
    VkMeshFbArguments args = mfb_arguments(ex, draw);
    VkBuffer rec;
    int commands;
    draw->activated = 1;
    vk_exec_barrier(ex);
    const char *failure = "transformed mesh capacity report has no recording owner";
    commands = vk_meshfb_capacity_begin(ex->cb, ex->fence);
    if (commands < 0) goto failed;
    ex->recorded += (uint32_t)commands;
    VkDeviceSize at = vk_meshfb_record(ex->cb, src ? src->buffer : VK_NULL_HANDLE, src ? src->offset : 0,
                                       count, &args, &rec, &commands);
    ex->recorded += (uint32_t)commands;
    vk_exec_barrier(ex);
    vk_meshfb_normalize(ex->cb, at, &args);
    compute_bindings_disturbed(cx);
    ex->recorded += 4;
    vk_exec_barrier(ex);
    failure = "transformed task inputs unavailable after recording";
    if (mfb->ts) {
        if (!mfb_dispatch(ex, opcode, &mfb->task, draw->pool_grant, draw->storage, 0, NVN_STAGE_TASK, rec, at, 0)) goto failed;
        vk_exec_barrier(ex);
        vk_meshfb_scan(ex->cb, at, &args);
        compute_bindings_disturbed(cx);
        ex->recorded += 4;
        vk_exec_barrier(ex);
    }
    failure = "transformed mesh inputs unavailable after recording";
    int task_may_write = mfb->ts && gfx_shader_guest_writes(mfb->ts);
    if (!mfb_dispatch(ex, opcode, &mfb->mesh, draw->pool_grant, draw->storage, 1, NVN_STAGE_MESH, rec, at + 16, task_may_write))
        goto failed;
    vk_exec_barrier(ex);
    ex->recorded += (uint32_t)vk_meshfb_note_for_scene(ex->cb, at, ex->fence);
    vk_exec_barrier(ex);
    if (src) {
        vk_mem_count(src->cls, VK_MUSE_IND, 4);
        VK_MEM_BOUND(*src);
    }

    if (storage_probe_cancel_mfb_final(payload, draw->storage)) return;
    cx->c0_binst = 0;
    uint32_t layouts = 0;
    failure = "final transformed mesh graphics inputs unavailable after recording";
    if (mfb->final_mode) {
        VkExecGraphicsResult late = mfb_final_late(ex, draw, &layouts);
        if (late == VK_EXEC_GRAPHICS_NOOP) return;
        if (late != VK_EXEC_GRAPHICS_READY) goto failed;
    } else {
        if (draw->sample_count) vk_texture_lock();
        int current = graphics_sample_prefix_current(draw);
        if (draw->sample_count) vk_texture_unlock();
        if (!current || !vk_exec_graphics_pass_activate(ex, draw->pass)) goto failed;
        VkRect2D scissor = vk_exec_scissor(ex);
        if (mfb->final_disabled || !scissor.extent.width || !scissor.extent.height) return;
        layouts = draw->feedback.sampled & draw->feedback.layouts;
        if ((draw->feedback.sampled & ex->fbl_mask) != layouts) goto failed;
    }
    if (mfb->final_mode && draw->use.info->pool && !vk_exec_pool_grant_current(ex, draw->pool_grant)) goto failed;
    if (!graphics_record_state(ex, &draw->state, draw->use.pipeline, draw->use.info, layouts, 1, 1, 0, NULL, draw))
        goto failed;
    if (!graphics_storage_begin(ex, draw)) goto failed;
    vkCmdDrawIndirect(ex->cb, rec, at + 32, 1, sizeof(VkDrawIndirectCommand));
    graphics_storage_recorded(ex, draw);
    vk_exec_frame.draws++;
    storage_images_written(ex);
    ex->recorded++;
    return;

failed:
    // The transformed output may already be in the current command buffer. Never replay the entire operation.
    vk_texture_deferred_take();
    if (mfb_transform_stopped()) vk_exec_cancel_temporal_preparation();
    else vk_exec_required_graphics_unavailable(ex, opcode, failure);
}

static void op_draw_mesh(VkExec *ex, const p_draw_mesh *d) {
    static int on = -1;
    if (on < 0) on = rt_knob("MESH", "1");   // NX2NAVI_MESH=0: mesh draws are skipped (diagnosis)
    if (!d->count || !on) return;
    if (vk_ctx()->mesh_fallback) {
        if (d->first) warn_once(W_MESH, "a mesh draw from workgroup %u: drawn from workgroup 0", d->first);
        mfb_draw(ex, d->count, d, 0);
        return;
    }
    PFN_vkCmdDrawMeshTasksEXT fn = draw_mesh_fn();
    if (!fn) return warn_once(W_MESH, "mesh draws need VK_EXT_mesh_shader: skipped");
    ex->dc->c0_binst = 0;
    if (!prepare_draw_ex(ex, NVN_DRAW_PRIMITIVE_TRIANGLES, 0x7fffffff, 0, 1, 1)) return;
    if (d->first) warn_once(W_MESH, "a mesh draw from workgroup %u: drawn from workgroup 0", d->first);
    vk_exec_frame.draws++;
    static uint32_t n_logged;
    if (n_logged < 8 && knob_log_mesh()) {
        n_logged++;
        rt_log("vk: mesh draw: %u workgroups, program %llu", d->count, (unsigned long long)ex->prog->serial);
    }
    mesh_shading_rate(ex);
    int q = vk_dump_armed ? vk_dump_mesh_begin(ex) : -1;
    if (!graphics_storage_begin(ex, graphics_current)) {
        vk_dump_mesh_end(ex, q);
        return;
    }
    rec_draw_mesh(fn, ex->cb, d->count, 1, 1);
    graphics_storage_recorded(ex, graphics_current);
    storage_images_written(ex);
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
static int mesh_ring_preparing;

// Optional GPU pass measurements retain exact source copies until the native result owner's callback.
enum { MESH_COUNTS = 4096 };
typedef struct {
    uint64_t window, ticket;
    uint32_t ordinal;
} MeshCountRow;
typedef struct {
    uint64_t id;
    uint32_t seen;
    uint32_t samples[MESH_COUNTS];
    uint8_t ready[MESH_COUNTS];
} MeshCountWindow;
static struct {
    PlatMutex lock;
    VkBuffer buffer;
    VmaAllocation allocation;
    const uint8_t *map;
    VkDeviceSize stride;
    uint64_t active, next_ticket;
    int creating, closed;
    uint32_t current, free_count;
    uint32_t free_rows[MESH_COUNTS];
    MeshCountWindow windows[2];
    MeshCountRow rows[MESH_COUNTS];
} mesh_counts = {.lock = PLAT_MUTEX_INIT};
static _Thread_local struct {
    VkCommandBuffer cb;
    VkDeviceSize at;
    uint64_t window, ticket;
    MeshCountRow *row;
} mesh_count_recording;

static MeshCountWindow *mesh_count_window(uint64_t id) {   // mesh_counts.lock
    if (!id) return NULL;
    for (unsigned i = 0; i < sizeof mesh_counts.windows / sizeof mesh_counts.windows[0]; i++)
        if (mesh_counts.windows[i].id == id) return &mesh_counts.windows[i];
    return NULL;
}

static VkResult mesh_count_create(VkCtx *c, VkBuffer *buffer, VmaAllocation *allocation,
                                  VmaAllocationInfo *info, VkDeviceSize *stride) {
    *stride = c->props.limits.nonCoherentAtomSize;
    if (*stride < sizeof(uint32_t)) *stride = sizeof(uint32_t);
    if (*stride % sizeof(uint32_t) || *stride > UINT64_MAX / MESH_COUNTS)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    // Separate atoms keep invalidation of a completed row independent of pending neighboring writes.
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = *stride * MESH_COUNTS,
                             .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    RcVmaRequest request = {.producer = RC_BUDGET_BUFFER, .required = 0};
    VkResult result = resource_core_vma_create_buffer(&request, c->vma, &bi, &ai, buffer, allocation, info, NULL);
    if (result == VK_SUCCESS && (!*buffer || !*allocation || !info->pMappedData)) {
        if (*buffer || *allocation) resource_core_vma_destroy_buffer(c->vma, *buffer, *allocation);
        *buffer = VK_NULL_HANDLE;
        *allocation = NULL;
        result = VK_ERROR_MEMORY_MAP_FAILED;
    }
    return result;
}

void vk_exec_mesh_counts_begin(uint64_t capture) {
    VkCtx *c = vk_ctx();
    if (!capture || !c || !c->has_mesh_shader || c->mesh_fallback || vk_sync_stopping() || vk_device_is_lost())
        return;
    plat_mutex_lock(&mesh_counts.lock);
    if (mesh_counts.closed || capture <= mesh_counts.windows[mesh_counts.current].id) {
        plat_mutex_unlock(&mesh_counts.lock);
        return;
    }
    mesh_counts.current ^= 1;
    mesh_counts.windows[mesh_counts.current] = (MeshCountWindow){.id = capture};
    mesh_counts.active = capture;
    int create = !mesh_counts.buffer && !mesh_counts.creating;
    if (create) mesh_counts.creating = 1;
    plat_mutex_unlock(&mesh_counts.lock);
    if (!create) return;

    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = NULL;
    VmaAllocationInfo info = {0};
    VkDeviceSize stride = 0;
    VkResult result = mesh_count_create(c, &buffer, &allocation, &info, &stride);
    plat_mutex_lock(&mesh_counts.lock);
    if (result == VK_SUCCESS) {
        mesh_counts.buffer = buffer;
        mesh_counts.allocation = allocation;
        mesh_counts.map = info.pMappedData;
        mesh_counts.stride = stride;
        for (uint32_t i = 0; i < MESH_COUNTS; i++) mesh_counts.free_rows[i] = MESH_COUNTS - i - 1;
        mesh_counts.free_count = MESH_COUNTS;
    }
    mesh_counts.creating = 0;
    plat_mutex_unlock(&mesh_counts.lock);
    if (result == VK_ERROR_DEVICE_LOST) vk_device_lost_check(result, "preparing optional native mesh counts");
}

void vk_exec_mesh_counts_end(uint64_t capture) {
    plat_mutex_lock(&mesh_counts.lock);
    if (mesh_counts.active == capture) mesh_counts.active = 0;
    plat_mutex_unlock(&mesh_counts.lock);
}

uint32_t vk_exec_mesh_counts(uint64_t capture, const uint32_t **out, uint32_t *missing) {
    static _Thread_local uint32_t report[MESH_COUNTS];
    uint32_t n = 0;
    plat_mutex_lock(&mesh_counts.lock);
    MeshCountWindow *window = mesh_count_window(capture);
    if (window) {
        uint32_t limit = window->seen < MESH_COUNTS ? window->seen : MESH_COUNTS;
        for (uint32_t i = 0; i < limit; i++)
            if (window->ready[i]) report[n++] = window->samples[i];
    }
    *missing = window ? window->seen - n : 0;
    plat_mutex_unlock(&mesh_counts.lock);
    *out = report;
    return n;
}

static void mesh_count_settle(MeshCountRow *row, int completed, int may_have_executed) {
    VkCtx *c = vk_ctx();
    VkResult invalidated = VK_SUCCESS;
    plat_mutex_lock(&mesh_counts.lock);
    if (!row->ticket || (may_have_executed && vk_device_is_lost())) {
        plat_mutex_unlock(&mesh_counts.lock);
        return;   // A possibly executed row without physical proof stays owned on the loss path.
    }
    uint32_t index = (uint32_t)(row - mesh_counts.rows);
    MeshCountWindow *window = completed ? mesh_count_window(row->window) : NULL;
    if (window && row->ordinal < MESH_COUNTS) {
        VkDeviceSize offset = index * mesh_counts.stride;
        invalidated = vmaInvalidateAllocation(c->vma, mesh_counts.allocation, offset, sizeof(uint32_t));
        if (invalidated == VK_SUCCESS && !vk_device_is_lost()) {
            memcpy(&window->samples[row->ordinal], mesh_counts.map + offset, sizeof(uint32_t));
            window->ready[row->ordinal] = 1;
        }
    }
    *row = (MeshCountRow){0};
    mesh_counts.free_rows[mesh_counts.free_count++] = index;
    plat_mutex_unlock(&mesh_counts.lock);
    if (invalidated == VK_ERROR_DEVICE_LOST) vk_device_lost_check(invalidated, "reading completed native mesh counts");
}
static void mesh_count_complete(void *row) { mesh_count_settle(row, 1, 1); }
static void mesh_count_cancel(void *row, int may_have_executed) { mesh_count_settle(row, 0, may_have_executed); }

static void mesh_count_note(VkExec *ex, const VkMemSpan *src, VkDeviceSize at) {
    mesh_count_recording.window = 0;
    uint64_t capture = vk_gpu_passes_capture_id();
    if (!ex->fence || !capture) return;
    plat_mutex_lock(&mesh_counts.lock);
    MeshCountWindow *window = mesh_counts.active == capture ? mesh_count_window(capture) : NULL;
    if (!window) {
        plat_mutex_unlock(&mesh_counts.lock);
        return;
    }
    MeshCountRow *row = NULL;
    VkDeviceSize offset = 0;
    VkBuffer buffer = mesh_counts.buffer;
    if (window->seen < MESH_COUNTS && buffer && mesh_counts.free_count && mesh_counts.next_ticket != UINT64_MAX) {
        uint32_t index = mesh_counts.free_rows[--mesh_counts.free_count];
        row = &mesh_counts.rows[index];
        *row = (MeshCountRow){.window = window->id, .ticket = ++mesh_counts.next_ticket, .ordinal = UINT32_MAX};
        offset = index * mesh_counts.stride;
    }
    mesh_count_recording.cb = ex->cb;
    mesh_count_recording.at = at;
    mesh_count_recording.window = window->id;
    mesh_count_recording.row = row;
    mesh_count_recording.ticket = row ? row->ticket : 0;
    plat_mutex_unlock(&mesh_counts.lock);
    if (!row) return;

    VkBufferCopy cp = {src->offset, offset, sizeof(uint32_t)};
    vkCmdCopyBuffer(ex->cb, src->buffer, buffer, 1, &cp);
    VkBufferMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = buffer, .offset = offset, .size = sizeof(uint32_t)};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .bufferMemoryBarrierCount = 1,
                           .pBufferMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(ex->cb, &di);
    ex->recorded += 2;
    vk_completion_add_result_owned(ex->fence, mesh_count_complete, mesh_count_cancel, row);
}

static void mesh_count_drawn(VkExec *ex, VkDeviceSize at) {
    uint64_t id = mesh_count_recording.window;
    mesh_count_recording.window = 0;
    if (!id || mesh_count_recording.cb != ex->cb || mesh_count_recording.at != at) return;
    plat_mutex_lock(&mesh_counts.lock);
    MeshCountWindow *window = mesh_count_window(id);
    if (window) {
        MeshCountRow *row = mesh_count_recording.row;
        if (row && row->ticket == mesh_count_recording.ticket) row->ordinal = window->seen;
        if (window->seen != UINT32_MAX) window->seen++;
    }
    plat_mutex_unlock(&mesh_counts.lock);
}

static void mesh_ring_release(VkCtx *c) {
    if (!c || vk_device_is_lost()) return;
    plat_mutex_lock(&mesh_counts.lock);
    if (mesh_counts.creating || __atomic_load_n(&mesh_ring_preparing, __ATOMIC_ACQUIRE) ||
        (mesh_counts.buffer && mesh_counts.free_count != MESH_COUNTS)) {
        plat_mutex_unlock(&mesh_counts.lock);
        rt_fatal("vk: native mesh shutdown requires a drained recorder and count results");
    }
    mesh_counts.closed = 1;
    mesh_counts.active = 0;
    VkBuffer counts = mesh_counts.buffer;
    VmaAllocation count_allocation = mesh_counts.allocation;
    mesh_counts.buffer = VK_NULL_HANDLE;
    mesh_counts.allocation = NULL;
    mesh_counts.map = NULL;
    plat_mutex_unlock(&mesh_counts.lock);

    VkBuffer ring = __atomic_exchange_n(&mesh_ring, VK_NULL_HANDLE, __ATOMIC_ACQ_REL);
    if (ring) resource_core_vma_destroy_buffer(c->vma, ring, mesh_ring_alloc);
    mesh_ring_alloc = NULL;
    mesh_ring_next = 0;
    if (counts) resource_core_vma_destroy_buffer(c->vma, counts, count_allocation);
}

void vk_exec_draw_native_mesh_shutdown(void) { mesh_ring_release(vk_ctx()); }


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

VkResult vk_exec_draw_native_mesh_prepare(RcVmaDependency *dependency) {
    *dependency = (RcVmaDependency){0};
    if (vk_device_is_lost()) return VK_ERROR_DEVICE_LOST;
    if (vk_sync_stopping()) return VK_NOT_READY;
    VkCtx *c = vk_ctx();
    if (!c || !c->has_mesh_shader || c->mesh_fallback) return VK_ERROR_FEATURE_NOT_PRESENT;
    if (__atomic_load_n(&mesh_ring, __ATOMIC_ACQUIRE)) return VK_SUCCESS;
    int expected = 0;
    if (!__atomic_compare_exchange_n(&mesh_ring_preparing, &expected, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return VK_NOT_READY;
    if (__atomic_load_n(&mesh_ring, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&mesh_ring_preparing, 0, __ATOMIC_RELEASE);
        return VK_SUCCESS;
    }

    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 12ull * MESH_RING,
                             .usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    RcVmaRequest request = {.producer = RC_BUDGET_BUFFER, .required = 1, .dependency = dependency};
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = NULL;
    VkResult result = resource_core_vma_create_buffer(&request, c->vma, &bi, &ai, &buffer, &allocation, NULL, NULL);
    if (result == VK_SUCCESS && (!buffer || !allocation)) {
        if (buffer || allocation) resource_core_vma_destroy_buffer(c->vma, buffer, allocation);
        result = VK_ERROR_INITIALIZATION_FAILED;
    }
    if (result == VK_SUCCESS) {
        mesh_ring_alloc = allocation;
        __atomic_store_n(&mesh_ring, buffer, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&mesh_ring_preparing, 0, __ATOMIC_RELEASE);
    return result;
}

typedef struct {
    VkResult result;
    RcVmaDependency dependency;
} NativeMeshPrepare;

static int mesh_ring_prepare_parked(void *opaque) {
    NativeMeshPrepare *pending = opaque;
    pending->result = vk_exec_draw_native_mesh_prepare(&pending->dependency);
    if (pending->result == VK_ERROR_DEVICE_LOST)
        vk_device_lost_check(pending->result, "preparing native indirect mesh arguments");
    return 1;
}

static VkExecGraphicsResult mesh_ring_ready(VkExec *ex, int ordered) {
    if (__atomic_load_n(&mesh_ring, __ATOMIC_ACQUIRE)) return VK_EXEC_GRAPHICS_READY;
    if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    for (;;) {
        NativeMeshPrepare pending = {0};
        VkSyncProgressResult progress = vk_exec_graphics_progress_prepare(ex, mesh_ring_prepare_parked, &pending);
        if (progress == VK_SYNC_PROGRESS_COMPLETE) {
            if (pending.result == VK_SUCCESS) return VK_EXEC_GRAPHICS_READY;
            if (pending.result != VK_NOT_READY || !pending.dependency.selected) {
                rt_log("vk: required native indirect mesh ring unavailable (%d, memory type %u)",
                       (int)pending.result, pending.dependency.memory_type);
                return VK_EXEC_GRAPHICS_UNAVAILABLE;
            }
            progress = vk_sync_progress_wait_capacity(&pending.dependency, NULL, NULL);
            if (progress == VK_SYNC_PROGRESS_COMPLETE) continue;
        }
        if (progress == VK_SYNC_PROGRESS_STOPPED || progress == VK_SYNC_PROGRESS_STOPPED_AFTER_CUT)
            return VK_EXEC_GRAPHICS_STOPPED;
        rt_log("vk: native indirect mesh ring preparation needs the ordered recorder");
        return VK_EXEC_GRAPHICS_UNAVAILABLE;
    }
}


static int mesh_ahead_on(void) {
    static int mode = -1;
    if (mode < 0) mode = rt_knob("MESH_AHEAD", "1");
    return RT_KNOB_ON(mode);
}

static int mesh_ring_entry(VkExec *ex, const p_draw_mesh_ind *d, const VkMemSpan *src, VkDeviceSize *at) {
    VkBuffer ring = __atomic_load_n(&mesh_ring, __ATOMIC_ACQUIRE);
    if (!ring || vk_exec_in_chunk()) return 0;
    mesh_count_recording.window = 0;
    DrawCtx *const cx = ex->dc;
    if ((rt_trace & RT_TRACE_PERF) && (mesh_ahead_taken + mesh_ahead_own) % 20000 == 19999) {
        char stops[160];
        vk_exec_mesh_run_stops(stops, sizeof stops);
        rt_log("perf: indirect mesh draws: %llu so far, %llu of them with their record filled ahead by an earlier draw of "
               "their pass; the runs ended: %s", (unsigned long long)(mesh_ahead_taken + mesh_ahead_own + 1),
               (unsigned long long)mesh_ahead_taken, stops);
    }
    if (!graphics_current && !vk_gpu_passes_capturing() && cx->ma_i < cx->ma_n) {
        if (cx->ma[cx->ma_i].d == d && cx->ma[cx->ma_i].ind == d->ind && cx->ma_brk == vk_exec_brk_now()) {
            *at = cx->ma[cx->ma_i++].at;
            __atomic_add_fetch(&mesh_ahead_taken, 1, __ATOMIC_RELAXED);
            return 1;
        }
        cx->ma_n = cx->ma_i = 0;   // the walk went another way: the entries left are never drawn from
    }
    __atomic_add_fetch(&mesh_ahead_own, 1, __ATOMIC_RELAXED);
    *at = 12ull * (mesh_ring_next++ % MESH_RING);
    vk_exec_barrier(ex);   // ends the pass (the next draw opens it again) and orders the culling's writes before the copy
    vk_gpu_gap_note(VK_GAP_MESH_RING, 12);
    vkCmdFillBuffer(ex->cb, ring, *at + 4, 8, 1);
    VkBufferCopy cp = {src->offset, *at, 4};
    vkCmdCopyBuffer(ex->cb, src->buffer, ring, 1, &cp);
    mesh_count_note(ex, src, *at);
    cx->ma_n = cx->ma_i = 0;
    if (!graphics_current && !vk_gpu_passes_capturing() && mesh_ahead_on()) {
        const void *run[MESH_AHEAD];
        int n = vk_exec_mesh_run(d, run, MESH_AHEAD);
        for (int i = 0; i < n; i++) {
            const p_draw_mesh_ind *f = run[i];
            VkMemSpan ip;
            if (!vk_mem_resolve(f->ind, 12, &ip) || ip.offset % 4) break;   // that draw reports it when the walk gets there
            VK_MEM_USE(ip);
            VkDeviceSize fa = 12ull * (mesh_ring_next++ % MESH_RING);
            vk_gpu_gap_note(VK_GAP_MESH_RING, 12);
            vkCmdFillBuffer(ex->cb, ring, fa + 4, 8, 1);
            VkBufferCopy fc = {ip.offset, fa, 4};
            vkCmdCopyBuffer(ex->cb, ip.buffer, ring, 1, &fc);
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

// DrawMeshTasksIndirect: one draw from its ring entry (mesh_ring_entry); x2-x4 of the call vary like leftovers, so they
// are not read as a count or stride.
static void op_draw_mesh_ind(VkExec *ex, const p_draw_mesh_ind *d) {
    PFN_vkCmdDrawMeshTasksIndirectEXT fn = draw_mesh_ind_fn();
    int fallback = vk_ctx()->mesh_fallback;
    if (!fn && !fallback) return warn_once(W_MESH, "mesh draws need VK_EXT_mesh_shader: skipped");
    static int on = -1;
    if (on < 0) on = rt_knob("MESH", "1");
    if (!on) return;
    if (fallback) { mfb_draw(ex, 0, d, 1); return; }
    VkMemSpan ip;
    VkExecGraphicsDraw *draw = graphics_current;
    if (draw && !draw->compatibility) ip = draw->indirect;
    else if (!vk_mem_resolve(d->ind, 12, &ip) || ip.offset % 4)
        return warn_once(W_INDIRECT, "indirect mesh draw arguments at %#llx are not backed or not aligned: skipped",
                         (unsigned long long)d->ind);
    ex->dc->c0_binst = 0;
    if (!draw) VK_MEM_USE(ip);
    VkDeviceSize at;
    if (draw) draw->indirect = ip;
    else if (!mesh_ring_entry(ex, d, &ip, &at)) {
        vk_exec_required_graphics_unavailable(ex, OP_DRAW_MESH_IND, "native indirect mesh ring was not prepared");
        return;
    }
    if (!prepare_draw_ex(ex, NVN_DRAW_PRIMITIVE_TRIANGLES, 0x7fffffff, 0, 1, 0)) return;
    if (draw) at = draw->mesh_ring_offset, ip = draw->indirect;
    vk_exec_frame.draws++;
    static uint32_t n_logged;
    if (n_logged < 8 && knob_log_mesh()) {
        n_logged++;
        rt_log("vk: indirect mesh draw: arguments at %#llx, program %llu", (unsigned long long)d->ind,
               (unsigned long long)ex->prog->serial);
    }
    mesh_shading_rate(ex);
    int q = vk_dump_armed ? vk_dump_mesh_begin(ex) : -1;
    if (!graphics_storage_begin(ex, draw)) {
        vk_dump_mesh_end(ex, q);
        return;
    }
    rec_draw_mesh_ind(fn, ex->cb, mesh_ring, at, 1, 12);
    graphics_storage_recorded(ex, draw);
    mesh_count_drawn(ex, at);
    storage_images_written(ex);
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


static int graphics_widen_bind(VkExec *ex, const p_draw_idx *draw, int restart) {
    VkExecGraphicsScratch *grant = graphics_current ? graphics_current->scratch : NULL;
    if (!grant || grant->owner->fence != ex->fence || grant->ordinal != ex->resource_op ||
        grant->opcode != OP_DRAW_IDX || grant->widen_draw != draw || grant->widen_restart != restart ||
        !grant->widen_bytes || grant->widen_consumed) {
        vk_exec_required_graphics_unavailable(ex, OP_DRAW_IDX, "byte indices lack an owned widened span");
        return 0;
    }
    grant->widen_consumed = 1;
    grant->exposed = 1;
    vkCmdBindIndexBuffer(ex->cb, grant->slab->chunk.buf, grant->start + grant->widen_offset, VK_INDEX_TYPE_UINT16);
    ex->recorded++;
    vk_mem_count(VK_MCLS_SCRATCH, VK_MUSE_IB, grant->widen_bytes);
    return 1;
}

static uint32_t *draw_index_consume(VkExec *ex, const p_draw *d, uint64_t bytes, VkBuffer *buffer, VkDeviceSize *offset);

static void op_draw(VkExec *ex, const p_draw *d) {
    ex->dc->c0_binst = (uint32_t)d->base_instance;
    if (d->count <= 0 || !prepare_draw(ex, d->prim, d->count, 0)) return;
    vk_exec_frame.draws++;
    uint32_t inst = d->instances > 0 ? (uint32_t)d->instances : 1, first = (uint32_t)d->first, n = (uint32_t)d->count;
    uint64_t bytes = nvn_generated_draw_index_bytes(d);
    if (bytes) {
        VkBuffer buffer;
        VkDeviceSize offset;
        uint32_t *ix = draw_index_consume(ex, d, bytes, &buffer, &offset);
        if (d->prim == NVN_DRAW_PRIMITIVE_QUADS) {
            for (uint32_t i = 0; i < n / 4; i++) {
                uint32_t v = first + 4 * i;
                const uint32_t k[] = {0, 1, 2, 0, 2, 3};
                for (unsigned j = 0; j < sizeof k / sizeof k[0]; j++) ix[6 * i + j] = v + k[j];
            }
        } else {
            for (uint32_t i = 0; i < n; i++) ix[i] = first + i;
            ix[n] = first;
        }
        vkCmdBindIndexBuffer(ex->cb, buffer, offset, VK_INDEX_TYPE_UINT32);
        ex->recorded++;
    }
    if (!graphics_storage_begin(ex, graphics_current)) return;
    if (bytes) vkCmdDrawIndexed(ex->cb, (uint32_t)(bytes / sizeof(uint32_t)), inst, 0, 0, (uint32_t)d->base_instance);
    else vkCmdDraw(ex->cb, n, inst, first, (uint32_t)d->base_instance);
    graphics_storage_recorded(ex, graphics_current);
    storage_images_written(ex);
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

static void graphics_widen_bytes(uint16_t *out, const uint8_t *source, uint64_t count, int restart);

static int graphics_legacy_index_current(const VkExecGraphicsDraw *draw, const VkMemSpan *legacy) {
    if (!draw || !draw->index_hold) return 1;
    // Native input selection can hold an installed mirror. The legacy host read uses its imported address.
    return draw->index.pool == legacy->pool && draw->index.offset == legacy->offset &&
        (legacy->pool || draw->index.buffer == legacy->buffer) &&
        vk_mem_span_capture_current(draw->index_hold, &draw->index);
}

static int graphics_widen_legacy(VkExec *ex, const p_draw_idx *d, int restart) {
    // A mutable host input can be read in ordered compatibility while its exact import and GPU producer are held.
    VkMemSpan span;
    uint64_t count = (uint64_t)d->count;
    if (!vk_mem_lookup(d->ibuf, count, &span)) {
        warn_once(W_INDEX, "index buffer %#llx is not backed: draws with it are skipped", (unsigned long long)d->ibuf);
        return 0;
    }
    if (span.alloc) {
        warn_once(W_INDEX, "byte indices in device-local memory: draw skipped");
        return 0;
    }
    if (!graphics_legacy_index_current(graphics_current, &span) || !vk_mem_cpu_visible_span(&span, d->ibuf, count)) {
        vk_exec_required_graphics_unavailable(ex, OP_DRAW_IDX, "legacy byte index import is not current and CPU visible");
        return 0;
    }

    const VkMemSpanCapture *hold = graphics_current ? graphics_current->index_hold : NULL;
    VkMemSpanCapture *import = NULL;
    // An installed mirror is a valid native receipt but cannot witness host bytes. Borrow its original direct import.
    if (!hold || graphics_current->index.buffer != span.buffer) {
        import = vk_mem_span_capture(d->ibuf, count, &span);
        if (!import) {
            vk_exec_required_graphics_unavailable(ex, OP_DRAW_IDX, "legacy byte index import could not be retained");
            return 0;
        }
        hold = import;
    }

    uint16_t *indices = malloc(sizeof *indices * (size_t)count);
    if (!indices) rt_fatal("vk: out of memory");
    VkExecHostInputRead read = {0};
    VkExecHostInputResult result = vk_exec_host_input_begin(hold, &span, d->ibuf, count, vk_exec_resource_position(), &read);
    if (result == VK_EXEC_HOST_INPUT_READY) {
        if (!read.bytes) rt_fatal("vk: ordered byte index input has no retained bytes");
        graphics_widen_bytes(indices, read.bytes, count, restart);
        result = vk_exec_host_input_finish(&read);
    }
    vk_mem_span_capture_release(&import);
    if (result != VK_EXEC_HOST_INPUT_READY || !graphics_legacy_index_current(graphics_current, &span)) {
        free(indices);
        if (result != VK_EXEC_HOST_INPUT_STOPPED && !vk_sync_stopping() && !vk_device_is_lost())
            vk_exec_required_graphics_unavailable(ex, OP_DRAW_IDX, "ordered byte index host producer could not be proved");
        return 0;
    }
    vk_mem_count(span.cls, VK_MUSE_CPU_READ, count);
    vk_mem_count(VK_MCLS_SCRATCH, VK_MUSE_IB, sizeof *indices * count);
    bind_index(ex, indices, sizeof *indices * count, VK_INDEX_TYPE_UINT16);
    free(indices);
    return 1;
}

static void op_draw_idx(VkExec *ex, const p_draw_idx *d) {
    ex->dc->c0_binst = (uint32_t)d->base_instance;
    static const uint32_t isize[3] = {1, 2, 4};
    if (d->itype < 0 || d->itype > 2) return warn_once(W_INDEX, "index type %d is unknown: draw skipped", d->itype);
    int restart = restart_for(ex, d->prim, d->itype);
    if (d->count <= 0 || !prepare_draw(ex, d->prim, d->count, restart)) return;
    vk_exec_frame.draws++;
    uint64_t bytes = (uint64_t)d->count * isize[d->itype];
    VkMemSpan sp;
    EffectDeclaration *decl=effect_current;
    int pinned_indices=decl && decl->index_captured && decl->capture[NVN_STAGE_VS] && decl->capture[NVN_STAGE_VS]->narrowed;
    if(pinned_indices)sp=(VkMemSpan){.buffer=decl->indices.buffer,.offset=decl->indices.offset,.avail=decl->indices.range,.cls=VK_MCLS_SCRATCH};
    int exact_index = d->itype != NVN_INDEX_TYPE_UNSIGNED_BYTE && !pinned_indices &&
        graphics_current && !graphics_current->compatibility && graphics_current->exact_index;
    if (d->itype != NVN_INDEX_TYPE_UNSIGNED_BYTE) {
        if (exact_index) sp = graphics_current->index;
        else if (!pinned_indices && graphics_current && !graphics_current->compatibility) {
            if (!graphics_argument_use(ex, OP_DRAW_IDX, d->ibuf, bytes, &sp, &graphics_current->index_hold)) return;
        } else if (!pinned_indices && !vk_mem_resolve(d->ibuf, bytes, &sp)) {
            return warn_once(W_INDEX, "index buffer %#llx is not backed: draws with it are skipped", (unsigned long long)d->ibuf);
        }
    }
    if (d->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE) {
        int legacy = !graphics_current || (graphics_current->compatibility && graphics_current->byte_index_compat);
        if (!(legacy ? graphics_widen_legacy(ex, d, restart) : graphics_widen_bind(ex, d, restart))) return;
    } else if (sp.offset % isize[d->itype]) {
        return warn_once(W_INDEX, "index buffer %#llx is not aligned to its index size: draw skipped", (unsigned long long)d->ibuf);
    } else {
        if (!exact_index) VK_MEM_USE(sp);
        vkCmdBindIndexBuffer(ex->cb, sp.buffer, sp.offset, d->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
        ex->recorded++;
        vk_mem_count(sp.cls, VK_MUSE_IB, bytes);
        VK_MEM_BOUND(sp);
    }
    if (!graphics_storage_begin(ex, graphics_current)) return;
    vkCmdDrawIndexed(ex->cb, (uint32_t)d->count, d->instances > 0 ? (uint32_t)d->instances : 1, 0, d->base_vertex,
                     (uint32_t)d->base_instance);
    graphics_storage_recorded(ex, graphics_current);
    storage_images_written(ex);
    ex->recorded++;
    if (ex->tonemap_extent.width) ex->tonemap_drawn = 1;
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
    VkExecGraphicsDraw *draw = graphics_current;
    int exact = draw && !draw->compatibility && draw->exact_indirect;
    if (draw && !draw->compatibility) {
        if (!graphics_argument_use(ex, OP_DRAW_IDX_IND, d->ibuf, 1, &ib, &draw->index_hold)) return;
        if (exact) ip = draw->indirect;
        else if (!graphics_argument_use(ex, OP_DRAW_IDX_IND, d->ind, sizeof(VkDrawIndexedIndirectCommand),
                                         &ip, &draw->indirect_hold)) return;
    } else {
        if (!vk_mem_resolve(d->ind, sizeof(VkDrawIndexedIndirectCommand), &ip) || ip.offset % 4)
            return warn_once(W_INDIRECT, "indirect draw arguments at %#llx are not backed or not aligned: draws skipped", (unsigned long long)d->ind);
        if (!vk_mem_resolve(d->ibuf, 1, &ib) || ib.offset % (d->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? 2 : 4))
            return warn_once(W_INDEX, "index buffer %#llx is not backed or not aligned: indirect draws skipped", (unsigned long long)d->ibuf);
    }
    if (!prepare_draw(ex, d->prim, 0x7fffffff, restart_for(ex, d->prim, d->itype))) return;
    vk_exec_frame.draws++;
    if (!exact) VK_MEM_USE(ip);
    VK_MEM_USE(ib);
    vkCmdBindIndexBuffer(ex->cb, ib.buffer, ib.offset, d->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
    if (!graphics_storage_begin(ex, draw)) return;
    vkCmdDrawIndexedIndirect(ex->cb, ip.buffer, ip.offset, 1, sizeof(VkDrawIndexedIndirectCommand));
    graphics_storage_recorded(ex, draw);
    storage_images_written(ex);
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

// The ordered dispatcher always overwrites these temporary images before reading them. Admission owns
// their capacity, while scene completion owns the image and its optional tonemap view.
typedef struct {
    uint32_t width, height, users;
    VkFormat format;
    VkImage image;
    VkImageView view;
    VmaAllocation allocation;
    RcAdmissionVector cost;
} FallbackScratch;

#define FALLBACK_SCRATCH_SLOTS 8
static FallbackScratch fallback_images[FALLBACK_SCRATCH_SLOTS];
static PlatMutex fallback_scratch_lock = PLAT_MUTEX_INIT;
static PlatCond fallback_scratch_idle = PLAT_COND_INIT;
static PlatOnce fallback_scratch_once = PLAT_ONCE_INIT;
static unsigned fallback_scratch_reclaiming;
static int fallback_scratch_stopped;

static void fallback_scratch_destroy(VkCtx *c, const FallbackScratch *entry) {
    if (entry->view) vkDestroyImageView(c->device, entry->view, NULL);
    if (entry->allocation) resource_core_vma_destroy_image(c->vma, entry->image, entry->allocation);
}

static unsigned fallback_scratch_reclaim(void *context, const RcAdmissionVector *deficit) {
    (void)context;
    FallbackScratch detached[FALLBACK_SCRATCH_SLOTS];
    unsigned count = 0;
    plat_mutex_lock(&fallback_scratch_lock);
    for (unsigned i = 0; !fallback_scratch_stopped && i < FALLBACK_SCRATCH_SLOTS; ++i) {
        FallbackScratch *entry = &fallback_images[i];
        if (entry->users || !entry->image) continue;
        int relevant = 0;
        for (unsigned d = 0; d < RC_ADMISSION_MAX_DOMAINS; ++d)
            relevant |= deficit->amount[d] && entry->cost.amount[d];
        if (relevant) {
            detached[count++] = *entry;
            *entry = (FallbackScratch){0};
        }
    }
    if (count) fallback_scratch_reclaiming++;
    plat_mutex_unlock(&fallback_scratch_lock);
    if (!count) return RC_BUDGET_RECLAIM_NONE;
    VkCtx *c = vk_ctx();
    for (unsigned i = 0; i < count; ++i) fallback_scratch_destroy(c, &detached[i]);
    plat_mutex_lock(&fallback_scratch_lock);
    if (!--fallback_scratch_reclaiming) plat_cond_broadcast(&fallback_scratch_idle);
    plat_mutex_unlock(&fallback_scratch_lock);
    return RC_BUDGET_RECLAIM_DESTROYED;
}

static void fallback_scratch_register(void *unused) {
    (void)unused;
    uint32_t domains = ((1u << RC_ADMISSION_MAX_DOMAINS) - 1) & ~(1u << RC_BUDGET_STAGING);
    if (resource_core_budget_register_reclaimer(RC_BUDGET_TEXTURE, domains, fallback_scratch_reclaim, NULL) != RC_ADMISSION_OK)
        rt_fatal("vk: could not register fallback scratch reclaim");
}

static void fallback_scratch_complete(void *owner) {
    FallbackScratch *entry = owner;
    plat_mutex_lock(&fallback_scratch_lock);
    if (!entry->users) rt_fatal("vk: fallback scratch completed without an owner");
    int reusable = !--entry->users;
    plat_mutex_unlock(&fallback_scratch_lock);
    if (reusable) resource_core_budget_progress();
}

static void fallback_scratch_cancel(void *owner, int may_have_executed) {
    // The completion service also proves retirement before disposing of potentially submitted work.
    (void)may_have_executed;
    fallback_scratch_complete(owner);
}

static void fallback_scratch_shutdown(VkCtx *c) {
    FallbackScratch detached[FALLBACK_SCRATCH_SLOTS];
    plat_mutex_lock(&fallback_scratch_lock);
    fallback_scratch_stopped = 1;
    while (fallback_scratch_reclaiming) plat_cond_wait(&fallback_scratch_idle, &fallback_scratch_lock);
    for (unsigned i = 0; i < FALLBACK_SCRATCH_SLOTS; ++i) {
        if (fallback_images[i].users) rt_fatal("vk: fallback scratch shut down with a live recording owner");
        detached[i] = fallback_images[i];
        fallback_images[i] = (FallbackScratch){0};
    }
    plat_mutex_unlock(&fallback_scratch_lock);
    for (unsigned i = 0; i < FALLBACK_SCRATCH_SLOTS; ++i) fallback_scratch_destroy(c, &detached[i]);
}

static VkResult fallback_scratch_materialize(VkCtx *c, FallbackScratch *entry) {
    int sampled = entry->format == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 && knob_tm_dispatch() != 2;
    VkImageCreateInfo image = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = entry->format, .extent = {entry->width, entry->height, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 (sampled ? VK_IMAGE_USAGE_SAMPLED_BIT : 0)};
    VmaAllocationCreateInfo placement = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE};
    VkResult result = resource_core_vma_create_image(&request, c->vma, &image, &placement,
                                                      &entry->image, &entry->allocation, NULL, NULL);
    if (result != VK_SUCCESS) return result;
    if (resource_core_vma_allocation_cost(entry->allocation, &entry->cost) != RC_ADMISSION_OK)
        rt_fatal("vk: fallback scratch lost its admitted allocation");
    if (sampled) {
        VkImageViewCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = entry->image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = entry->format,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        result = vkCreateImageView(c->device, &info, NULL, &entry->view);
        vk_device_lost_check(result, "creating a fallback scratch view");
        if (result != VK_SUCCESS) {
            entry->view = VK_NULL_HANDLE;
            rt_log("vk: fallback scratch tonemap view unavailable (%d), using the RGB9E5 blit", (int)result);
        }
    }
    return VK_SUCCESS;
}

static VkImage fallback_scratch(VkExec *ex, uint32_t w, uint32_t h, VkFormat format, VkImageView *view) {
    if (view) *view = VK_NULL_HANDLE;
    plat_once(&fallback_scratch_once, fallback_scratch_register, NULL);
    VkCtx *c = vk_ctx();
    FallbackScratch *entry = NULL, *empty = NULL, *unused = NULL;
    FallbackScratch old = {0};
    plat_mutex_lock(&fallback_scratch_lock);
    for (unsigned i = 0; i < FALLBACK_SCRATCH_SLOTS; ++i) {
        FallbackScratch *candidate = &fallback_images[i];
        if (candidate->image && candidate->width == w && candidate->height == h && candidate->format == format) {
            entry = candidate;
            break;
        }
        if (candidate->users) continue;
        if (!candidate->image) empty = candidate;
        else unused = candidate;
    }
    if (fallback_scratch_stopped) rt_fatal("vk: fallback scratch acquired after shutdown");
    int allocate = !entry;
    if (allocate) {
        entry = empty ? empty : unused;
        if (entry) {
            old = *entry;
            *entry = (FallbackScratch){0};
        }
    }
    if (entry) entry->users++;
    plat_mutex_unlock(&fallback_scratch_lock);

    VkResult result = entry ? VK_SUCCESS : VK_NOT_READY;
    if (entry && allocate) {
        fallback_scratch_destroy(c, &old);
        FallbackScratch fresh = {.width = w, .height = h, .format = format, .users = 1};
        result = fallback_scratch_materialize(c, &fresh);
        plat_mutex_lock(&fallback_scratch_lock);
        *entry = result == VK_SUCCESS ? fresh : (FallbackScratch){0};
        plat_mutex_unlock(&fallback_scratch_lock);
    }
    if (result != VK_SUCCESS) {
        vk_device_lost_check(result, "admitting fallback scratch");
        static volatile int32_t reported;
        if (plat_inc32(&reported) <= 16)
            rt_log("vk: fallback scratch %ux%u format %d unavailable (%d), using a simpler blit",
                   w, h, (int)format, (int)result);
        return VK_NULL_HANDLE;
    }

    VkImage image = entry->image;
    if (view) *view = entry->view;
    vk_completion_add_owned(ex->fence, fallback_scratch_complete, fallback_scratch_cancel, entry);
    // Discard previous contents on every use. A canceled scene may have recorded the first transition
    // without executing it. The source scope orders all prior transfer and shader uses of this image.
    VkImageMemoryBarrier2 bar = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &bar};
    vkCmdPipelineBarrier2(ex->cb, &dependency);
    return image;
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
        const VkTexImage *t = h ? vk_texture_current_registration_locked(NVN_HANDLE_TEX(h), &v, &hv) : NULL;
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
static int aa_dispatch(VkExec *ex, int x, int y, int z, int *specialized) {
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
                o = h ? vk_texture_current_registration_locked(NVN_HANDLE_TEX(h), &v, &hv) : NULL;
            }
            rt_log("aa: compute prog %llu guest %016llx dispatch %dx%dx%d output %ux%u fmt %d",
                   (unsigned long long)ex->prog->serial, (unsigned long long)gh, x, y, z, o ? o->width : 0,
                   o ? o->height : 0, o ? (int)o->format : 0);
            vk_texture_unlock();
        }
    }
    int role = vk_aa_role(gh);
    if (role == VK_AA_ROLE_NONE) return 0;
    *specialized = 1;
    if (role != VK_AA_ROLE_COMPOSE) return vk_aa_skip_ok();
    const VkTexImage *dst = NULL, *src = NULL;
    VkImageView dv = VK_NULL_HANDLE, sv = VK_NULL_HANDLE;
    vk_texture_lock();
    // the scene target, written as raw words: the R11G11B10F image, or at times the RGB9E5 one the same memory also
    // resolves as (raw_9e5_twin), which takes the same words
    for (int i = 0; i < 32 && !dst; i++) {
        uint64_t h = ex->img[NVN_STAGE_CS][i];
        view_t v; int hv = 0;
        const VkTexImage *t = h ? vk_texture_current_registration_locked(NVN_HANDLE_TEX(h), &v, &hv) : NULL;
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
        const VkTexImage *t = h ? vk_texture_current_registration_locked(NVN_HANDLE_TEX(h), &v, &hv) : NULL;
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
        RWT_CALL(RWT_STAGE_STATE, vk_exec_barrier_dispatch(ex));   // ends the pass; the composite's writes are visible
        ok = vk_aa_record(ex->cb, mode, sv, dv, w, hh);
        if (ok) {
            resource_effects_emitted();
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
        const VkTexImage *t=h?vk_texture_current_registration_locked(NVN_HANDLE_TEX(h),&v,&hv):NULL;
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
        vk_texture_image_write_prepare_locked(dst, captured->size);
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
        const VkTexImage *t = h ? vk_texture_current_registration_locked(NVN_HANDLE_TEX(h), &v, &hv) : NULL;
        if (t && t->image == dst->image) { dst = NULL; in_place = 1; break; }
    }
    for (int i = 0; dst && i < 128; i++) {
        uint64_t h = ex->tex[NVN_STAGE_CS][i];
        view_t v; int hv = 0;
        const VkTexImage *t = h ? vk_texture_current_registration_locked(NVN_HANDLE_TEX(h), &v, &hv) : NULL;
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
    if (vk_exec_recording_failed()) return;
    static int logged;
    if (!logged++) rt_log("vk_exec: untranslated compute dispatch: its output image (%ux%u) gets a linear blit of its "
                          "largest input (%ux%u) instead (NX2NAVI_CS_FALLBACK=0 turns this off)", dw, dh, sw, sh);
    vk_exec_pass_end(ex);
    vk_exec_barrier(ex);
    VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}};
    bl.srcOffsets[1] = (VkOffset3D){(int32_t)sw, (int32_t)sh, 1};
    bl.dstOffsets[1] = (VkOffset3D){(int32_t)dw, (int32_t)dh, 1};
    VkImage scratch = fmt_rgba8(df) && fmt_srgb(sf) != fmt_srgb(df) ? fallback_scratch(ex, dw, dh, sf, NULL) : VK_NULL_HANDLE;
    static int e5_blit = -1;   // E5B9G9R9 can be a blit source (with linear filtering)
    if (e5_blit < 0) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, &fp);
        VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        e5_blit = (fp.optimalTilingFeatures & need) == need ? 1 + !!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) : 0;
        rt_log("vk_exec: RGB9E5 fallback decode %s", e5_blit ? "on" : "unavailable (E5B9G9R9 is no blit source here)");
    }
    VkImageView e5_view = VK_NULL_HANDLE;
    VkImage e5 = scratch || !e5_blit ? VK_NULL_HANDLE : native ? si
               : raw_9e5(si, sf) ? fallback_scratch(ex, sw, sh, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, &e5_view) : VK_NULL_HANDLE;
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
    VkImage tm = e5 && dst_view && (native || e5_view)
        ? vk_tonemap_record(ex->cb, e5, e5_view, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, dw, dh) : VK_NULL_HANDLE;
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
        g8 = fallback_scratch(ex, dw, dh, VK_FORMAT_R8G8B8A8_UNORM, NULL);
        g8s = g8 ? fallback_scratch(ex, dw, dh, VK_FORMAT_R8G8B8A8_SRGB, NULL) : VK_NULL_HANDLE;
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
    resource_effects_emitted();
    resource_image_written((uint64_t)(uintptr_t)di, dst_addr);
    vk_texture_storage_written(di, dst_addr);
    ex->recorded++;
    vk_exec_barrier(ex);
}

static void dispatch_log_compute(VkExec *ex, const p_dispatch *d, const GfxShader *cs) {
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
}


static int dispatch_bind_selected_resources(VkExec *ex, uint32_t opcode, const GfxShader *shader,
                                              const VkPipeInfo *info) {
    const VkExecDispatch *dispatch = dispatch_current;
    VkExecPoolGrant *local_pool = NULL;
    if (!dispatch) {
        VkExecGraphicsResult ready = VK_EXEC_GRAPHICS_READY;
        if (info->pool)
            ready = vk_exec_pool_prepare_info(ex, vk_exec_pool_shader_kinds(shader), &local_pool,
                                               1, 0, (RcRegistryPosition){0}, NULL, NULL);
        if (ready != VK_EXEC_GRAPHICS_READY) {
            vk_exec_pool_grant_release(&local_pool);
            if (ready == VK_EXEC_GRAPHICS_STOPPED) vk_exec_cancel_temporal_preparation();
            else if (ready != VK_EXEC_GRAPHICS_NEEDS_ORDERED)
                vk_exec_required_graphics_unavailable(ex, opcode, "native compute binding inputs unavailable");
            return 0;
        }
    }
    VkExecPoolGrant *grant = dispatch ? dispatch->pool_grant : local_pool;
    // The ordered dispatch validated its input before declaring later outputs. The binder still checks
    // the retained set and publication identity when it registers the actual command-buffer use.
    if (!dispatch && info->pool && !vk_exec_pool_grant_current(ex, grant)) {
        vk_exec_pool_grant_release(&local_pool);
        vk_exec_required_graphics_unavailable(ex, opcode, "prepared native compute bindless publication changed");
        return 0;
    }
    VkExecPoolBindScope previous = vk_exec_pool_bind_enter((VkExecPoolBindScope){
        .info = info->pool ? info : NULL, .grant = grant, .opcode = opcode});
    bind_resources(ex, info);
    vk_exec_pool_bind_enter(previous);
    vk_exec_pool_grant_release(&local_pool);
    return !vk_texture_deferred() && !vk_exec_recording_failed();
}

static int storage_first_write_probe;
static uint64_t storage_first_write_count, storage_sample_alias_count;

static int dispatch_first_write_begin(VkExec *ex, uint32_t opcode) {
    VkTextureWritePlan *plan = effect_current ? &effect_current->write_plan : NULL;
    if (!plan || !plan->count) return 1;
    vk_texture_lock();
    int ready = !ex->in_pass;
    for (uint32_t i = 0; ready && i < plan->count; i++)
        ready = vk_texture_write_target_bound_current(plan->targets[i]);
    if (ready) {
        for (uint32_t i = 0; i < effect_current->image_count; i++) {
            const EffectImageCapture *capture = &effect_current->images[i];
            if (capture->sampled && capture->write_target &&
                __atomic_load_n(&storage_first_write_probe, __ATOMIC_RELAXED)) {
                if (capture->image.image != vk_texture_write_target_prepared_image(capture->write_target))
                    rt_fatal("vk: sampled storage alias changed native image before emission");
                __atomic_fetch_add(&storage_sample_alias_count, 1, __ATOMIC_RELAXED);
            }
            if (capture->read_hold && !vk_texture_transfer_read_use(capture->read_hold, capture->image.image))
                rt_fatal("vk: selected storage peer read lost its native material");
        }
        for (uint32_t i = 0; i < plan->count; i++) {
            const VkTexImage *image = vk_texture_write_target_begin(plan->targets[i], ex->cb);
            vk_dlaa_hud_write(image->image);
        }
    }
    vk_texture_unlock();
    if (!ready) vk_exec_required_graphics_unavailable(ex, opcode, "retained storage image changed before dispatch");
    return ready;
}

uint64_t vk_exec_draw_probe_storage_first_writes(void) {
    __atomic_store_n(&storage_first_write_probe, 1, __ATOMIC_RELAXED);
    return __atomic_load_n(&storage_first_write_count, __ATOMIC_RELAXED);
}

uint64_t vk_exec_draw_probe_storage_aliases(void) {
    return __atomic_load_n(&storage_sample_alias_count, __ATOMIC_RELAXED);
}

static void dispatch_first_write_recorded(void) {
    VkTextureWritePlan *plan = effect_current ? &effect_current->write_plan : NULL;
    if (!plan || !plan->count) return;
    if (__atomic_load_n(&storage_first_write_probe, __ATOMIC_RELAXED))
        __atomic_fetch_add(&storage_first_write_count, plan->count, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < plan->count; i++) vk_texture_write_target_written(plan->targets[i]);
    plan->count = 0;
}

static void dispatch_direct_emit(VkExec *ex, const p_dispatch *d, const GfxShader *cs,
                                 VkPipeline p, const VkPipeInfo *info, int specialized) {
    DrawCtx *const cx = ex->dc;
    if ((info->pool && !pool_on()) || shader_skipped(cs)) return;   // NX2NAVI_POOL=0, NX2NAVI_SKIP_SHADERS
    RWT_CALL(RWT_STAGE_STATE, vk_exec_barrier_dispatch(ex));   // ends the pass; earlier writes are visible to the shader
    int before_flat = ex->recorded;
    int flat_stage = NVN_STAGE_CS;
    if (!flat3d_preflight(ex, &cs, &flat_stage, 1)) return;
    int repeatable = !specialized && before_flat == ex->recorded;
    bind_pipeline(ex, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    cx->c0_dim[0] = (uint32_t)d->x, cx->c0_dim[1] = (uint32_t)d->y, cx->c0_dim[2] = (uint32_t)d->z;
    if (!vk_exec_gpa_dispatch_binding(ex, cs, p, info, 0, NULL, NULL, repeatable, dispatch_current != NULL)) return;
    twin_dispatch = 1;
    uint64_t bt = bt_now();
    int bound = dispatch_bind_selected_resources(ex, OP_DISPATCH, cs, info);
    vk_exec_frame.bind_ns += (uint64_t)(bt_now() - bt);
    vk_exec_frame.bind_calls++;
    twin_dispatch = 0;
    if (!bound || !dispatch_first_write_begin(ex, OP_DISPATCH)) return;
    dispatch_log_compute(ex, d, cs);
    VkPassMark *m = dispatch_mark(ex, cs, (uint32_t)d->x, (uint32_t)d->y, (uint32_t)d->z);
    vkCmdDispatch(ex->cb, (uint32_t)d->x, (uint32_t)d->y, (uint32_t)d->z);
    storage_images_written(ex);
    dispatch_first_write_recorded();
    vk_pass_mark_end(ex->cb, m);
    ex->recorded++;
    if (vk_dump_armed) vk_dump_dispatch(ex, cs, p, info, d);
}

static int buffer_scratch_indirect_c0(VkExec *ex, const VkMemSpan *argument) {
    VkExecBufferScratchReceipt *receipt = buffer_scratch_recording(ex);
    if (!receipt) return 0;
    VkDescriptorBufferInfo c0;
    if (buffer_scratch_view(receipt, NVN_STAGE_CS, &c0)) {
        if (!receipt->exposed) rt_fatal("vk: indirect dispatch has no recorded C0 scratch use");
        VkBufferCopy count = {argument->offset, c0.offset + receipt->indirect_offset, sizeof(VkDispatchIndirectCommand)};
        vkCmdCopyBuffer(ex->cb, argument->buffer, c0.buffer, 1, &count);
        ex->recorded++;
        vk_exec_barrier(ex);
    }
    return 1;
}

static void dispatch_indirect_emit(VkExec *ex, const p_dispatch_ind *d, const GfxShader *cs,
                                   VkPipeline p, const VkPipeInfo *info, VkMemSpan ip, int specialized) {
    DrawCtx *const cx = ex->dc;
    if ((info->pool && !pool_on()) || shader_skipped(cs)) return;   // NX2NAVI_POOL=0, NX2NAVI_SKIP_SHADERS
    RWT_CALL(RWT_STAGE_STATE, vk_exec_barrier_dispatch(ex));
    int before_flat = ex->recorded;
    int flat_stage = NVN_STAGE_CS;
    if (!flat3d_preflight(ex, &cs, &flat_stage, 1)) return;
    int repeatable = !specialized && before_flat == ex->recorded;
    int exact = dispatch_current && dispatch_current->indirect_native;
    VkMemSpanCapture *argument = exact ? dispatch_current->indirect_hold : NULL;
    if (exact) {
        if (!vk_mem_span_record_input(argument, &ip)) {
            vk_exec_required_graphics_unavailable(ex, OP_DISPATCH_IND, "retained dispatch argument mapping changed");
            return;
        }
    } else VK_MEM_USE(ip);
    bind_pipeline(ex, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    cx->c0_dim[0] = cx->c0_dim[1] = cx->c0_dim[2] = 0;
    cx->B.c0_valid[2] = 0;   // a fresh c0 range: the copy below must not change one an earlier dispatch reads
    if (!vk_exec_gpa_dispatch_binding(ex, cs, p, info, d->ind, &ip, argument, repeatable, dispatch_current != NULL)) return;
    TwinIndirectReceipt indirect __attribute__((cleanup(twin_indirect_end))) = {0};
    if (twin_may_bind(info)) {
        indirect.selected = ip;
        indirect.capture = exact ? argument : vk_mem_span_capture(d->ind, sizeof(VkDispatchIndirectCommand), &ip);
        indirect.owned = !exact;
        twin_indirect = &indirect;
    }
    twin_dispatch = 1;
    uint64_t bt = bt_now();
    int bound = dispatch_bind_selected_resources(ex, OP_DISPATCH_IND, cs, info);
    vk_exec_frame.bind_ns += (uint64_t)(bt_now() - bt);
    vk_exec_frame.bind_calls++;
    twin_dispatch = 0;
    if (!bound) return;
    if (argument) {
        if (!vk_mem_span_capture_current(argument, &ip)) {
            vk_exec_required_graphics_unavailable(ex, OP_DISPATCH_IND, "retained dispatch argument changed during binding");
            return;
        }
        vk_exec_record_native_input_provider(ex, &dispatch_current->indirect_hold);
    }
    if (!buffer_scratch_indirect_c0(ex, &ip) && cx->B.c0_valid[2]) {   // a compatibility bank
        // NVN2 programs read the group counts from c0 byte 0 (c0_info); at 0x200 their bank holds pushed constants
        // or the driver's tables, which the copy would overwrite
        const uint8_t *pctl, *pcode;
        uint32_t plen;
        int nvn2 = find_stage(ex->dc, ex->prog, NVN_STAGE_CS, &pctl, &pcode, &plen) && ctl_nvn2(pctl);
        VkBufferCopy cp = {ip.offset, cx->B.c0_off[2] + (nvn2 ? 0 : 0x200), sizeof(VkDispatchIndirectCommand)};
        vkCmdCopyBuffer(ex->cb, ip.buffer, cx->B.c0_buf[2], 1, &cp);
        ex->recorded++;
        vk_exec_barrier(ex);
        cx->B.c0_valid[2] = 0;   // the range no longer holds B.c0[2]
    }
    if (!dispatch_first_write_begin(ex, OP_DISPATCH_IND)) return;
    VkPassMark *m = dispatch_mark(ex, cs, 0, 0, 0);
    vkCmdDispatchIndirect(ex->cb, ip.buffer, ip.offset);
    if (n_probe_sh && info->pool && dispatch_current && dispatch_current->pool_grant)
        __atomic_fetch_add(&pool_probe_exact_dispatches, 1, __ATOMIC_RELAXED);
    storage_images_written(ex);
    dispatch_first_write_recorded();
    vk_pass_mark_end(ex->cb, m);
    ex->recorded++;
    vk_mem_count(ip.cls, VK_MUSE_IND, sizeof(VkDispatchIndirectCommand));
    VK_MEM_BOUND(ip);
    if (vk_dump_armed) vk_dump_dispatch(ex, cs, p, info, &(p_dispatch){0, 0, 0, d->caller});
}

VkExecDispatch *vk_exec_dispatch_enter(VkExecDispatch *dispatch) {
    VkExecDispatch *previous = dispatch_current;
    dispatch_current = dispatch;
    return previous;
}

static int dispatch_inputs_match(const VkExec *ex, const VkExecDispatch *dispatch, uint32_t opcode,
                                 const void *payload) {
    return dispatch->opcode == opcode && dispatch->payload == payload && ex->prog &&
           dispatch->program == ex->prog && dispatch->program_serial == ex->prog->serial &&
           dispatch->registration == vk_texture_registration_publication() && dispatch->shader;
}

void vk_exec_dispatch_cancel(VkExecDispatch *dispatch) {
    buffer_scratch_cancel(&dispatch->scratch);
    vk_exec_dispatch_effect_cancel(&dispatch->selection);
    vk_exec_pool_grant_release(&dispatch->pool_grant);
    vk_mem_span_capture_release(&dispatch->indirect_hold);
    *dispatch = (VkExecDispatch){0};
}

static int dispatch_device_pointers_current(const VkExecDispatchImages *selection) {
    if (!selection) return 1;
    for (uint32_t i = 0; i < selection->pointer_count; i++) {
        const DeviceStoragePointer *pointer = &selection->pointer_sources[i];
        if (!device_storage_pointer_current(pointer) ||
            (pointer->output.native && !vk_mem_span_capture_current(pointer->output.native, &pointer->output.span)))
            return 0;
    }
    return 1;
}

static int dispatch_read_current(VkExec *ex, const VkExecDispatch *dispatch) {
    return dispatch_inputs_match(ex, dispatch, dispatch->opcode, dispatch->payload) &&
        !rc_registry_position_compare(dispatch->read_position, vk_exec_resource_position()) &&
        (dispatch->opcode != OP_DISPATCH_IND ||
         vk_mem_span_capture_current(dispatch->indirect_hold, &dispatch->indirect)) &&
        dispatch_device_pointers_current(dispatch->selection);
}

static int storage_write_plan_current(const VkTextureWritePlan *plan) {
    for (uint32_t i = 0; i < plan->count; i++)
        if (!vk_texture_write_target_current(plan->targets[i])) return 0;
    return 1;
}

static VkExecGraphicsResult dispatch_first_write_prepare(VkExec *ex, const VkTextureWritePlan *plan) {
    if (!plan->count) return VK_EXEC_GRAPHICS_READY;
    uint64_t observed_prior = 0;
    while (!vk_sync_stopping() && !vk_device_is_lost() && !vk_exec_recording_failed()) {
        if (!storage_write_plan_current(plan)) return VK_EXEC_GRAPHICS_UNAVAILABLE;
        RcVmaDependency dependency;
        VkResult result = vk_texture_write_plan_allocate(plan, &dependency);
        if (result == VK_SUCCESS)
            return storage_write_plan_current(plan) ? VK_EXEC_GRAPHICS_READY : VK_EXEC_GRAPHICS_UNAVAILABLE;
        if (result == VK_ERROR_DEVICE_LOST) vk_device_lost_check(result, "allocating a selected storage image");
        VkSyncProgressResult progress = vk_exec_texture_capacity(ex, &dependency, result, NULL, NULL, &observed_prior);
        if (progress == VK_SYNC_PROGRESS_COMPLETE) continue;
        if (progress == VK_SYNC_PROGRESS_STOPPED || progress == VK_SYNC_PROGRESS_STOPPED_AFTER_CUT) break;
        return VK_EXEC_GRAPHICS_UNAVAILABLE;
    }
    return VK_EXEC_GRAPHICS_STOPPED;
}

static VkExecGraphicsResult device_shader_pointers_prepare(VkExec *ex, const GfxShader *shader, int stage,
    RcRegistryPosition read, DeviceStoragePointer **sources, uint32_t *used, int ordered, DevicePointerMode mode) {
    if (!shader) return VK_EXEC_GRAPHICS_READY;
    int required_target = mode != DEVICE_POINTER_COMPUTE;
    const GfxShaderRes *resources;
    int count = gfx_shader_resources(shader, GFX_RES_SSBO, &resources);
    for (int i = 0; i < count; i++) {
        const GfxShaderRes *r = &resources[i];
        if (!r->ptr) continue;
        int ubo;
        int slot = ssbo_slot(r, stage, &ubo);
        if (slot < 0 || slot >= 16) continue; // A derived base has its own input preparation.
        const p_bind_buf *bound = ubo ? &ex->ubo[stage][slot] : &ex->ssbo[stage][slot];
        uint64_t offset = r->ptr - 1u, size = sizeof(uint64_t);
        if (!bound->addr || (bound->size && (offset > bound->size || size > bound->size - offset)) ||
            offset + size > UINT64_MAX - bound->addr || !nvn_gpu_only(bound->addr + offset)) continue;
        if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
        if (mode == DEVICE_POINTER_PHASE_DEPENDENT ||
            (mode == DEVICE_POINTER_TRANSFORM_READONLY && (r->flags & 1)) || (required_target && r->count > 1))
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        const DeviceStoragePointer *already = device_storage_pointer(*sources, *used, stage, r);
        if (already) {
            if (already->binding.addr != bound->addr || already->binding.size != bound->size ||
                !device_shader_pointers_current(already, 1)) return VK_EXEC_GRAPHICS_INVALIDATED;
            continue;
        }
        if (*used >= MAX_BINDINGS) return VK_EXEC_GRAPHICS_UNAVAILABLE;
        DeviceStoragePointer *more = realloc(*sources, ((size_t)*used + 1) * sizeof *more);
        if (!more) return VK_EXEC_GRAPHICS_UNAVAILABLE;
        *sources = more;
        uint64_t address = bound->addr + offset;
        DeviceStoragePointer pointer = {.resource=r,.read=read,.stage=stage,.binding=*bound};
        if (vk_mem_span_native_input(address, size, 0, &pointer.span, &pointer.capture) != RC_REGISTRY_OK)
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        pointer.count = vk_mem_span_input_intervals(pointer.capture, address, size, &pointer.ranges);
        if (required_target && pointer.count) {
            // The selected graphics table joins the same native input batch as finite descriptor words.
            (*sources)[(*used)++] = pointer;
            continue;
        }
        VkSyncProgressResult staged = pointer.count ?
            vk_exec_read_device_pointer(ex, address, &pointer.span, pointer.capture, pointer.ranges, pointer.count,
                                        pointer.read, &pointer.value) :
            VK_SYNC_PROGRESS_UNAVAILABLE;
        if (staged != VK_SYNC_PROGRESS_COMPLETE) {
            vk_mem_span_capture_release(&pointer.capture);
            free(pointer.ranges);
            if (staged == VK_SYNC_PROGRESS_STOPPED || staged == VK_SYNC_PROGRESS_STOPPED_AFTER_CUT)
                return VK_EXEC_GRAPHICS_STOPPED;
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        }
        // A retained table value locates the descriptor. Bound its actual native storage before declaring a writer.
        // The decoded pointer carries no guest length: use the same maximum and available range as normal binding.
        if (pointer.value && r->count <= 1 && (r->flags & 1))
            effect_storage_capture_span(r, pointer.value, 0, vk_exec_mirror_input_policy(ex, 1), &pointer.output);
        pointer.prepared = 1;
        (*sources)[(*used)++] = pointer;
    }
    return VK_EXEC_GRAPHICS_READY;
}

static VkExecGraphicsResult dispatch_device_pointers_prepare(VkExec *ex, VkExecDispatch *dispatch) {
    VkExecDispatchImages *receipt = dispatch->selection;
    return device_shader_pointers_prepare(ex, dispatch->shader, NVN_STAGE_CS, dispatch->read_position,
        &receipt->pointer_sources, &receipt->pointer_count, 1, DEVICE_POINTER_COMPUTE);
}

static int buffer_scratch_fixed_dispatch(const VkPipeInfo *info) {
    if (!info || info->bind_point != VK_PIPELINE_BIND_POINT_COMPUTE ||
        info->n_bindings > MAX_BINDINGS || (info->n_bindings && !info->bindings)) return 0;
    for (uint32_t i = 0; i < info->n_bindings; ++i) {
        const VkPipeBinding *binding = &info->bindings[i];
        if (binding->kind == GFX_RES_UBO) {
            if (!binding->res || binding->res->slot != 0 || binding->count > 1) return 0;
        } else if (binding->kind == GFX_RES_SSBO) {
            if (!binding->res || binding->res->cbuf_slot != VK_GPA_CB_SLOT) return 0;
        } else if (binding->kind != VK_PIPE_SUPPORT && binding->kind != GFX_RES_TEX && binding->kind != GFX_RES_IMG) {
            return 0;
        }
    }
    return 1;
}

static int buffer_scratch_try_borrow(VkExecBufferScratchReceipt *receipt, const Chunk *chunk) {
    RcAdmissionVector cost;
    if (!graphics_payload_fit(&receipt->demand, chunk, &receipt->start) ||
        resource_core_vma_allocation_cost(chunk->alloc, &cost) != RC_ADMISSION_OK) return 0;
    receipt->prior = chunk->used;
    receipt->chunk = *chunk;
    return 1;
}

static VkResult buffer_scratch_allocate(VkExec *ex, VkExecBufferScratchReceipt *receipt,
                                        VkExecBufferScratchWait *wait) {
    VkCtx *c = vk_ctx();
    wait->bytes = receipt->demand.bytes;
    RcAdmissionVector *host = &wait->host_peak;
    host->amount[RC_BUDGET_RAM] = host->amount[RC_BUDGET_COMMIT] = sizeof *receipt;
    CbRes *owner = ex->dc && ex->dc->res_fence == ex->fence ? ex->dc->res : NULL;
    if (owner && owner->nchunks) {
        int index = owner->nchunks - 1;
        if (buffer_scratch_try_borrow(receipt, &owner->chunks[index])) {
            receipt->borrowed = owner;
            receipt->borrowed_index = index;
        }
    }
    for (UpdateSlab *slab = owner ? owner->graphics_slabs : NULL; slab && !receipt->borrowed; slab = slab->next) {
        if (buffer_scratch_try_borrow(receipt, &slab->chunk)) {
            receipt->borrowed = owner;
            receipt->borrowed_slab = slab;
        }
    }

    uint64_t bytes = wait->bytes > CHUNK_BYTES ? wait->bytes : CHUNK_BYTES;
    int spare = !receipt->borrowed && scratch_take_spare(bytes, &receipt->chunk);
    if (spare && resource_core_vma_allocation_cost(receipt->chunk.alloc, &receipt->chunk.native_cost) != RC_ADMISSION_OK) {
        resource_core_vma_destroy_buffer(c->vma, receipt->chunk.buf, receipt->chunk.alloc);
        receipt->chunk = (Chunk){0};
        spare = 0;
    }
    if (receipt->borrowed || spare) {
        if (spare) receipt->start = 0;
        resource_core_budget_readiness(1, &wait->host_before);
        RcAdmissionStatus admitted = resource_core_budget_reserve(RC_BUDGET_BUFFER, 1, host, &receipt->host);
        if (admitted == RC_ADMISSION_OK) return VK_SUCCESS;
        if (spare) scratch_return_chunk(c->vma, &receipt->chunk);
        receipt->chunk = (Chunk){0};
        wait->host_only = 1;
        if (admitted == RC_ADMISSION_NO_RECORDS) wait->host_before.records_available = 0;
        return admitted == RC_ADMISSION_REFUSED || admitted == RC_ADMISSION_NO_RECORDS ?
            VK_NOT_READY : VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    receipt->start = 0;
    VkBufferCreateInfo info;
    VmaAllocationCreateInfo allocation, placement;
    scratch_chunk_specs(bytes, &info, &allocation);
    RcVmaDependency *dependency = &wait->native;
    RcVmaRequest query = {.producer = RC_BUDGET_BUFFER, .required = 1, .dependency = dependency};
    RcAdmissionVector peak;
    VkResult result = resource_core_vma_buffer_peak(&query, &info, &allocation, &placement, &peak);
    if (result != VK_SUCCESS) return result;
    resource_core_budget_readiness(1, &dependency->before);
    if (!fixed_peak_add(&dependency->peak, host) || !fixed_peak_add(&dependency->reuse, host))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    RcAdmissionVector attempted = {{0}};
    RcVmaRequest request = {.producer = RC_BUDGET_BUFFER, .required = 1, .host_bytes = sizeof *receipt,
                            .host_ticket = &receipt->host, .refused_peak = &attempted};
    RcAdmissionStatus admitted = RC_ADMISSION_OK;
    VmaAllocationInfo mapped;
    result = resource_core_vma_create_buffer(&request, c->vma, &info, &placement,
        &receipt->chunk.buf, &receipt->chunk.alloc, &mapped, &admitted);
    if (attempted.amount[RC_BUDGET_COMMIT]) {
        dependency->peak = attempted;
        if (result == VK_NOT_READY && admitted == RC_ADMISSION_NO_RECORDS) dependency->before.records_available = 0;
    } else if (result == VK_NOT_READY && admitted == RC_ADMISSION_NO_RECORDS) {
        dependency->owner_full = 1;
    }
    if (result != VK_SUCCESS) return result;
    if (!mapped.pMappedData) return VK_ERROR_MEMORY_MAP_FAILED;
    receipt->chunk.map = mapped.pMappedData;
    receipt->chunk.size = bytes;
    if (resource_core_vma_allocation_cost(receipt->chunk.alloc, &receipt->chunk.native_cost) != RC_ADMISSION_OK)
        rt_fatal("vk: compute scratch lost its admitted allocation");
    return VK_SUCCESS;
}

VkExecBufferScratchResult vk_exec_draw_buffer_scratch_prepare(VkExec *ex, VkExecDispatch *dispatch,
                                                              VkExecBufferScratchWait *wait) {
    *wait = (VkExecBufferScratchWait){0};
    if (vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed()) return VK_EXEC_SCRATCH_STOPPED;
    uint32_t opcode = dispatch->opcode;
    if ((opcode != OP_DISPATCH && opcode != OP_DISPATCH_IND) || !dispatch->selection ||
        (opcode == OP_DISPATCH_IND && !dispatch->indirect_native) || !buffer_scratch_fixed_dispatch(dispatch->info))
        return VK_EXEC_SCRATCH_PASS;
    if (dispatch->scratch || !dispatch_read_current(ex, dispatch)) return VK_EXEC_SCRATCH_INVALIDATED;
    if (shader_skipped(dispatch->shader) || (dispatch->info->pool && !pool_on())) return VK_EXEC_SCRATCH_PASS;

    VkExecBufferScratchReceipt plan = {.read = dispatch->read_position, .info = dispatch->info,
        .shader = dispatch->shader, .program = ex->prog, .program_serial = ex->prog->serial,
        .payload = dispatch->payload, .opcode = opcode};
    if (!graphics_payload_demand_at(dispatch->info, vk_ctx()->props.limits.minUniformBufferOffsetAlignment,
                                    c0_on(), NVN_STAGE_CS, &plan.demand) || !plan.demand.bytes)
        return VK_EXEC_SCRATCH_PASS;

    VkResult result = buffer_scratch_allocate(ex, &plan, wait);
    if (result != VK_SUCCESS) {
        if (!plan.borrowed && plan.chunk.alloc)
            resource_core_vma_destroy_buffer(vk_ctx()->vma, plan.chunk.buf, plan.chunk.alloc);
        if (plan.host.token.ledger && resource_core_budget_cancel(&plan.host) != RC_ADMISSION_OK)
            rt_fatal("vk: compute scratch lost its reserved host charge");
        vk_device_lost_check(result, "preparing compute buffer scratch");
        if (vk_sync_stopping() || vk_device_is_lost()) return VK_EXEC_SCRATCH_STOPPED;
        return result == VK_NOT_READY ? VK_EXEC_SCRATCH_NEED_CAPACITY : VK_EXEC_SCRATCH_UNAVAILABLE;
    }
    VkExecBufferScratchReceipt *receipt = malloc(sizeof *receipt);
    if (!receipt) {
        if (!plan.borrowed) scratch_return_chunk(vk_ctx()->vma, &plan.chunk);
        if (resource_core_budget_cancel(&plan.host) != RC_ADMISSION_OK)
            rt_fatal("vk: compute scratch lost its reserved metadata charge");
        return VK_EXEC_SCRATCH_UNAVAILABLE;
    }
    if (!rc_admission_accounted(resource_core_budget_materialize(&plan.host, &wait->host_peak)))
        rt_fatal("vk: compute scratch receipt metadata was not charged");
    Chunk *borrowed = buffer_scratch_borrowed(&plan);
    if (borrowed) borrowed->used = plan.start + plan.demand.bytes;
    *receipt = plan;
    dispatch->scratch = receipt;
    if (vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed()) return VK_EXEC_SCRATCH_STOPPED;
    if (!dispatch_read_current(ex, dispatch)) return VK_EXEC_SCRATCH_INVALIDATED;

    VkDescriptorBufferInfo c0;
    uint8_t *bank = buffer_scratch_view(receipt, NVN_STAGE_CS, &c0);
    if (bank) {
        uint32_t groups[3] = {0};
        if (opcode == OP_DISPATCH) {
            const p_dispatch *command = dispatch->payload;
            groups[0] = (uint32_t)command->x;
            groups[1] = (uint32_t)command->y;
            groups[2] = (uint32_t)command->z;
        }
        const uint8_t *control = NULL, *code;
        uint32_t length;
        int nvn2 = find_stage(ex->dc ? ex->dc : dc, ex->prog, NVN_STAGE_CS, &control, &code, &length) && ctl_nvn2(control);
        receipt->indirect_offset = nvn2 ? 0 : 0x200;
        c0_capture_bytes(bank, ex, NVN_STAGE_CS, groups, 0, nvn2, control);
    }
    return VK_EXEC_SCRATCH_READY;
}

VkExecGraphicsResult vk_exec_dispatch_prepare_native_inputs(VkExec *ex, VkExecDispatch *dispatch,
    RcRegistryPosition attempted, VkExecGpaSampleScope **pending) {
    if (pending) *pending = NULL;
    if (vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed()) return VK_EXEC_GRAPHICS_STOPPED;
    if (!dispatch || !dispatch->selection || !dispatch->pipeline || !dispatch->info ||
        dispatch->info->bind_point != VK_PIPELINE_BIND_POINT_COMPUTE || !dispatch_read_current(ex, dispatch))
        return VK_EXEC_GRAPHICS_UNAVAILABLE;
    if (shader_skipped(dispatch->shader) || (dispatch->info->pool && !pool_on())) return VK_EXEC_GRAPHICS_READY;
    VkExecGraphicsResult result = dispatch_device_pointers_prepare(ex, dispatch);
    if (result == VK_EXEC_GRAPHICS_READY && dispatch->info->pool)
        result = vk_exec_pool_prepare_info(ex, vk_exec_pool_shader_kinds(dispatch->shader), &dispatch->pool_grant,
                                           1, 1, attempted, pending, NULL);
    if (result == VK_EXEC_GRAPHICS_READY)
        result = dispatch_read_current(ex, dispatch) ? dispatch_first_write_prepare(ex, &dispatch->selection->write_plan)
                                                    : VK_EXEC_GRAPHICS_UNAVAILABLE;
    if (result == VK_EXEC_GRAPHICS_READY && !dispatch_read_current(ex, dispatch)) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    return result;
}

void vk_exec_dispatch_validate(const VkExec *ex, VkExecDispatch *dispatch, uint32_t opcode, const void *payload) {
    if (!dispatch_inputs_match(ex, dispatch, opcode, payload) || !dispatch->selection || !dispatch->info ||
        !dispatch_device_pointers_current(dispatch->selection) || !rc_registry_position_valid(dispatch->read_position) || dispatch->read_position.scene != ex->fence ||
        dispatch->read_position.ordinal != (ex->resource_next + 1) * 2 ||
        (dispatch->info->pool && pool_on() && !shader_skipped(dispatch->shader) &&
         !vk_exec_pool_grant_current(ex, dispatch->pool_grant))) {
        vk_exec_dispatch_cancel(dispatch);
        rt_fatal("vk: ordered compute dispatch changed its selected inputs");
    }
    if (opcode == OP_DISPATCH_IND) {
        const p_dispatch_ind *d = payload;
        VkMemSpan actual = dispatch->indirect;
        int current = (dispatch->indirect_native || vk_mem_resolve(d->ind, sizeof(VkDispatchIndirectCommand), &actual)) &&
            vk_mem_span_capture_current(dispatch->indirect_hold, &actual);
        if (!current) {
            vk_exec_dispatch_cancel(dispatch);
            rt_fatal("vk: indirect dispatch arguments at %#llx changed after pipeline preparation",
                     (unsigned long long)d->ind);
        }
        if (!dispatch->indirect_native) {
            vk_completion_add_owned(ex->fence, graphics_argument_release, graphics_argument_cancel, dispatch->indirect_hold);
            dispatch->indirect_hold = NULL;
        }
    }
}

static int dispatch_indirect_span(const p_dispatch_ind *d, VkMemSpan *span, int prepare) {
    int backed = prepare ? vk_mem_lookup(d->ind, sizeof(VkDispatchIndirectCommand), span)
                         : vk_mem_resolve(d->ind, sizeof(VkDispatchIndirectCommand), span);
    if (backed && !(span->offset % 4)) return 1;
    warn_once(W_INDIRECT, "indirect dispatch arguments at %#llx are not backed or not aligned: skipped",
              (unsigned long long)d->ind);
    return 0;
}

VkExecDispatchResult vk_exec_dispatch_select(VkExec *ex, uint32_t opcode, const void *payload,
    const VkMemSpan *retry_span, VkMemSpanCapture *retry_capture, VkExecDispatch *dispatch) {
    *dispatch = (VkExecDispatch){0};
    if (vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed())
        return VK_EXEC_DISPATCH_STOPPED;
    if (opcode == OP_DISPATCH) {
        const p_dispatch *d = payload;
        if (d->x <= 0 || d->y <= 0 || d->z <= 0) return VK_EXEC_DISPATCH_NOOP;
    } else if (opcode != OP_DISPATCH_IND) rt_fatal("vk: invalid ordered dispatch opcode %u", opcode);
    if (!ex->prog) {
        warn_once(W_PROGRAM, "a dispatch without a bound program is skipped");
        return VK_EXEC_DISPATCH_NOOP;
    }
    // SMAA composition can fall through to the guest shader after checking replacement inputs.
    // Keep the complete compatibility path for that family and for the named tensor stand-in.
    if ((vk_aa_mode() != VK_AA_GAME && vk_aa_role(cs_guest_hash(ex->prog)) != VK_AA_ROLE_NONE) || !native_tensor(ex))
        return VK_EXEC_DISPATCH_COMPAT;

    if (!ex->dc) ex->dc = dc;
    const prog_t *program = ex->prog;
    uint64_t serial = program->serial;
    uint64_t registration = vk_texture_registration_publication();
    const GfxShader *shader = NULL;
    VkMemSpanCapture *hold = NULL;
    VkMemSpan span = {0};
    int native_argument = 0;
    if (opcode == OP_DISPATCH_IND) {
        const p_dispatch_ind *d = payload;
        uint64_t size = sizeof(VkDispatchIndirectCommand);
        if (retry_capture) {
            span = *retry_span;
            if (vk_mem_span_capture_current(retry_capture, &span))
                hold = vk_mem_span_capture_retain(retry_capture);
            native_argument = 1;
        } else {
            RcRegistryResult retained = vk_mem_span_native_input(d->ind, size, 0, &span, &hold);
            if (retained == RC_REGISTRY_OK) {
                native_argument = 1;
                if (span.offset % 4) {
                    vk_mem_span_capture_release(&hold);
                    warn_once(W_INDIRECT, "indirect dispatch arguments at %#llx are not aligned: skipped",
                              (unsigned long long)d->ind);
                    return VK_EXEC_DISPATCH_NOOP;
                }
            } else if (retained == RC_REGISTRY_UNSUPPORTED || !d->ind) {
                // Cold/due mirrors and other unsupported providers select compatibility before any native promise.
                if (!dispatch_indirect_span(d, &span, 1)) return VK_EXEC_DISPATCH_NOOP;
                hold = vk_mem_span_capture(d->ind, size, &span);
            }
        }
        if (!hold) {
            vk_exec_required_graphics_unavailable(ex, opcode, "indirect compute argument mapping could not be retained");
            return VK_EXEC_DISPATCH_STOPPED;
        }
    }
    VkExecDispatchImages *images = NULL;
    VkExecDispatchEffectResult effect = vk_exec_dispatch_effect_prepare(ex, opcode, payload, &shader, &images);
    if (vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed())
        effect = VK_EXEC_DISPATCH_EFFECT_STOPPED;
    if (effect != VK_EXEC_DISPATCH_EFFECT_READY) {
        vk_mem_span_capture_release(&hold);
        vk_exec_dispatch_effect_cancel(&images);
        if (effect == VK_EXEC_DISPATCH_EFFECT_STOPPED) return VK_EXEC_DISPATCH_STOPPED;
        if (effect == VK_EXEC_DISPATCH_EFFECT_COMPAT) return VK_EXEC_DISPATCH_COMPAT;
        rt_fatal("vk: invalid ordered compute effect preparation result");
    }
    if (!shader || !images) {
        vk_mem_span_capture_release(&hold);
        vk_exec_dispatch_effect_cancel(&images);
        rt_fatal("vk: ordered compute dispatch has incomplete selected inputs");
    }
    *dispatch = (VkExecDispatch){.shader = shader, .program = program, .program_serial = serial,
        .registration = registration, .opcode = opcode, .payload = payload, .selection = images,
        .indirect = span, .indirect_hold = hold, .indirect_native = native_argument,
        .read_position = vk_exec_resource_position()};
    if (!rc_registry_position_valid(dispatch->read_position) || !dispatch_read_current(ex, dispatch)) {
        vk_exec_dispatch_cancel(dispatch);
        return VK_EXEC_DISPATCH_COMPAT;
    }
    return VK_EXEC_DISPATCH_NATIVE;
}

static int dispatch_storage_standins(VkExec *ex, const VkPipeInfo *info, uint32_t opcode,
                                    uint64_t address, const VkMemSpan *indirect) {
    VkResult ready = vk_exec_draw_storage_standins_prepare(ex, info, 0);
    if (ready == VK_SUCCESS) return 1;
    if (ready == VK_NOT_READY) {
        VkMemSpanCapture *capture = indirect ? vk_mem_span_capture(address, sizeof(VkDispatchIndirectCommand), indirect) : NULL;
        if (!indirect || capture) ready = vk_exec_draw_storage_standins_prepare(ex, info, 1);
        if (ready == VK_SUCCESS && capture && !vk_mem_span_capture_current(capture, indirect))
            ready = VK_ERROR_INITIALIZATION_FAILED;
        vk_mem_span_capture_release(&capture);
        if (ready == VK_SUCCESS) return 1;
    }
    if (vk_sync_stopping() || vk_device_is_lost()) vk_exec_cancel_temporal_preparation();
    else vk_exec_required_graphics_unavailable(ex, opcode, "selected compute storage-image stand-ins or arguments unavailable");
    return 0;
}

static void op_dispatch(VkExec *ex, const p_dispatch *d) {
    if (d->x <= 0 || d->y <= 0 || d->z <= 0) return;
    if (!ex->prog) return warn_once(W_PROGRAM, "a dispatch without a bound program is skipped");
    if (prog_lead_on()) prog_lead(ex->prog, 2);
    int before_contact = ex->recorded;
    vk_contact_flush(ex);
    int contact_work = before_contact != ex->recorded;
    cb_res(ex);
    fixed_require();
    const VkExecDispatch *dispatch = dispatch_current;
    if (dispatch) {
        if (!dispatch_inputs_match(ex, dispatch, OP_DISPATCH, d))
            rt_fatal("vk: ordered compute dispatch changed its selected inputs");
        if (!dispatch->pipeline || !dispatch->info) rt_fatal("vk: ordered compute dispatch lacks a ready pipeline");
        dispatch_direct_emit(ex, d, dispatch->shader, dispatch->pipeline, dispatch->info, contact_work);
        return;
    }
    int retry = vk_exec_gpa_dispatch_retrying(ex);
    int aa_specialized = 0;
    if (!retry && aa_dispatch(ex, d->x, d->y, d->z, &aa_specialized)) return;   // vk_aa.c
    if (vk_texture_deferred()) return;
    // A tensor-core program runs the stand-in while NX2NAVI_NATIVE_TENSOR is off, so ask that before translating it.
    // Translating it anyway recorded four AI-upscaler compute shaders of 0.87-4.4M SPIR-V words that this game never
    // dispatches natively, and building them cost gigabytes of memory at boot (NX2NAVI_LIB_PREBUILD_BIG, bg_main).
    if (!native_tensor(ex)) { if (!retry) untranslated_dispatch_fallback(ex); return; }
    int present;
    const GfxShader *cs = RWT_CALL(RWT_STAGE_SHADER, shader_for(ex, NVN_STAGE_CS, &present, NULL, 0));   // synchronous: a skipped dispatch changes results
    if (vk_texture_deferred()) return;   // retry in order before diagnostics or the untranslated-program fallback
    if (!cs || !native_tensor(ex)) { if (!retry) untranslated_dispatch_fallback(ex); return; }
    const VkPipeInfo *info = NULL;
    VkPipeline p = RWT_CALL(RWT_STAGE_PIPELINE, vk_pipeline_compute(cs, &info));
    if (!p || !info) return warn_once(W_PIPELINE, "a compute pipeline could not be created: dispatches with it are skipped");
    if (dispatch_storage_standins(ex, info, OP_DISPATCH, 0, NULL))
        dispatch_direct_emit(ex, d, cs, p, info, contact_work || aa_specialized);
}

// DispatchComputeIndirect: vkCmdDispatchIndirect from the pool buffer. The shader reads the group counts from c0 0x200,
// so they are copied there on the GPU, into a c0 range no other dispatch uses, before the dispatch.
static void op_dispatch_ind(VkExec *ex, const p_dispatch_ind *d) {
    if (!ex->prog) return warn_once(W_PROGRAM, "a dispatch without a bound program is skipped");
    const VkExecDispatch *dispatch = dispatch_current;
    VkMemSpan ip;
    if (dispatch) {
        if (!dispatch_inputs_match(ex, dispatch, OP_DISPATCH_IND, d))
            rt_fatal("vk: ordered compute dispatch changed its selected inputs");
        if (!dispatch->pipeline || !dispatch->info || !dispatch->indirect.buffer)
            rt_fatal("vk: ordered compute indirect dispatch lacks a ready pipeline or argument span");
        ip = dispatch->indirect;
    } else if (!dispatch_indirect_span(d, &ip, 0)) return;
    cb_res(ex);
    fixed_require();
    if (dispatch) {
        dispatch_indirect_emit(ex, d, dispatch->shader, dispatch->pipeline, dispatch->info, ip, 0);
        return;
    }
    int retry = vk_exec_gpa_dispatch_retrying(ex);
    int aa_specialized = 0;
    if (!retry && aa_dispatch(ex, 0, 0, 0, &aa_specialized)) return;
    if (vk_texture_deferred()) return;
    if (!native_tensor(ex)) { if (!retry) untranslated_dispatch_fallback(ex); return; }   // as in op_dispatch: never translate it
    int present;
    const GfxShader *cs = RWT_CALL(RWT_STAGE_SHADER, shader_for(ex, NVN_STAGE_CS, &present, NULL, 0));
    if (vk_texture_deferred()) return;   // an incomplete selection is not an untranslated program
    if (!cs || !native_tensor(ex)) { if (!retry) untranslated_dispatch_fallback(ex); return; }
    const VkPipeInfo *info = NULL;
    VkPipeline p = RWT_CALL(RWT_STAGE_PIPELINE, vk_pipeline_compute(cs, &info));
    if (!p || !info) return warn_once(W_PIPELINE, "a compute pipeline could not be created: dispatches with it are skipped");
    if (dispatch_storage_standins(ex, info, OP_DISPATCH_IND, d->ind, &ip))
        dispatch_indirect_emit(ex, d, cs, p, info, ip, aa_specialized);
}

static uint64_t scratch_span_bytes(uint64_t bytes) {
    if (!bytes || bytes > SIZE_MAX - 255) return 0;
    return (bytes + 255) & ~255ull;
}

static CbRes *update_current(const VkExec *ex) {
    const DrawCtx *ctx = ex->dc;
    return ctx && ctx->res_fence == ex->fence ? ctx->res : NULL;
}

// spare_lock held. A receipt guarantees this placement remains owned, while a borrower guarantees
// no other scene overwrites its contents before completion.
static int update_credit_fit(const CbRes *r, uint64_t bytes, uint64_t *offset) {
    const VkDrawScratchCredit *receipt = r ? r->update_credit : NULL;
    if (!receipt || !receipt->ready || receipt->owner != r || !scratch_credit.chunk.alloc ||
        receipt->incarnation != scratch_credit.incarnation || bytes > receipt->bytes ||
        (scratch_credit.borrower && scratch_credit.borrower != r)) return 0;
    if (bytes > scratch_credit.chunk.size - scratch_credit.chunk.used) return 0;
    *offset = scratch_credit.chunk.used;
    return 1;
}

int vk_exec_draw_scratch_spare_ready(void *context) {
    const VkDrawScratchWaitContext *wait = context;
    if (!wait) return 0;
    uint64_t bytes = scratch_span_bytes(wait->bytes), offset;
    if (!bytes) return 0;
    plat_mutex_lock(&spare_lock);
    int ready = !scratch_stopped && ((bytes <= CHUNK_BYTES && nspare_chunk) ||
        (wait->ex && update_credit_fit(update_current(wait->ex), bytes, &offset)));
    plat_mutex_unlock(&spare_lock);
    return ready;
}

VkResult vk_exec_draw_update_credit_plan(uint64_t max_update_bytes, VkDrawScratchCredit **out,
                                         RcAdmissionVector *peak, int *drain_older) {
    *out = NULL;
    *peak = (RcAdmissionVector){{0}};
    *drain_older = 0;
    if (!max_update_bytes) return VK_SUCCESS;
    if (max_update_bytes > SIZE_MAX - 255) return VK_ERROR_OUT_OF_HOST_MEMORY;
    uint64_t bytes = (max_update_bytes + 255) & ~255ull;
    VkDrawScratchCredit *credit = calloc(1, sizeof *credit);
    if (!credit) return VK_ERROR_OUT_OF_HOST_MEMORY;

    plat_once(&scratch_reclaimer_once, scratch_register_reclaimer, NULL);
    plat_mutex_lock(&spare_lock);
    VkResult result = VK_SUCCESS;
    if (scratch_stopped) result = VK_ERROR_INITIALIZATION_FAILED;
    else if (scratch_credit.receipts) {
        if (bytes > scratch_credit.capacity) *drain_older = 1;
        if (*drain_older || !scratch_credit.chunk.alloc) result = VK_NOT_READY;
        else if (scratch_credit.receipts == UINT32_MAX) result = VK_ERROR_TOO_MANY_OBJECTS;
    } else if (scratch_credit_incarnation == UINT64_MAX) result = VK_ERROR_TOO_MANY_OBJECTS;
    else {
        scratch_credit.incarnation = ++scratch_credit_incarnation;
        scratch_credit.capacity = bytes;
        if (bytes <= CHUNK_BYTES && nspare_chunk) {
            scratch_credit.chunk = spare_chunk[--nspare_chunk];
            scratch_credit.chunk.used = 0;
            scratch_credit.capacity = scratch_credit.chunk.size;
        }
    }
    int native_ready = scratch_credit.chunk.alloc != NULL;
    if (result == VK_SUCCESS) {
        scratch_credit.receipts++;
        credit->incarnation = scratch_credit.incarnation;
        credit->bytes = bytes;
    }
    plat_mutex_unlock(&spare_lock);
    if (result != VK_SUCCESS) { free(credit); return result; }

    if (!native_ready) {
        VkBufferCreateInfo bi;
        VmaAllocationCreateInfo ai;
        scratch_chunk_specs(bytes, &bi, &ai);
        ai.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        RcVmaRequest request = {.producer = RC_BUDGET_BUFFER, .required = 1};
        result = resource_core_vma_buffer_peak(&request, &bi, &ai, &credit->placement, peak);
        if (result != VK_SUCCESS) { update_credit_drop(credit, NULL); return result; }
    }
    *out = credit;
    return VK_SUCCESS;
}

VkResult vk_exec_draw_update_credit_materialize(VkDrawScratchCredit *credit, RcBudgetTicket *joint) {
    if (!credit) return VK_SUCCESS;
    plat_mutex_lock(&spare_lock);
    int valid = !scratch_stopped && !credit->owner && scratch_credit.receipts &&
        credit->incarnation == scratch_credit.incarnation;
    int native_ready = valid && scratch_credit.chunk.alloc;
    if (native_ready) credit->ready = 1;
    plat_mutex_unlock(&spare_lock);
    if (!valid) return VK_ERROR_INITIALIZATION_FAILED;
    if (native_ready) return VK_SUCCESS;
    if (!joint || !joint->token.ledger) return VK_ERROR_INITIALIZATION_FAILED;

    VkBufferCreateInfo bi;
    VmaAllocationCreateInfo ai;
    scratch_chunk_specs(credit->bytes, &bi, &ai);
    VmaAllocator allocator = vk_ctx()->vma;
    RcVmaRequest request = {.producer = RC_BUDGET_BUFFER, .required = 1, .peak_ticket = joint};
    Chunk chunk = {.size = credit->bytes};
    VmaAllocationInfo info;
    VkResult result = resource_core_vma_create_buffer(&request, allocator, &bi, &credit->placement,
        &chunk.buf, &chunk.alloc, &info, NULL);
    if (result != VK_SUCCESS) return result;
    if (!info.pMappedData) {
        resource_core_vma_destroy_buffer(allocator, chunk.buf, chunk.alloc);
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    chunk.map = info.pMappedData;
    if (resource_core_vma_allocation_cost(chunk.alloc, &chunk.native_cost) != RC_ADMISSION_OK)
        rt_fatal("vk: protected inline update chunk lost its allocation owner");

    // Until the allocation is published, this constructor is the only receipt for the incarnation.
    plat_mutex_lock(&spare_lock);
    valid = !scratch_stopped && scratch_credit.receipts == 1 && !scratch_credit.chunk.alloc &&
        credit->incarnation == scratch_credit.incarnation;
    if (valid) {
        scratch_credit.chunk = chunk;
        credit->ready = 1;
    }
    plat_mutex_unlock(&spare_lock);
    if (!valid) {
        resource_core_vma_destroy_buffer(allocator, chunk.buf, chunk.alloc);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    resource_core_budget_progress();
    return VK_SUCCESS;
}

void vk_exec_draw_update_credit_cancel(VkDrawScratchCredit *credit) { update_credit_drop(credit, NULL); }

void vk_exec_draw_update_credit_adopt(VkExec *ex, VkDrawScratchCredit **credit) {
    VkDrawScratchCredit *receipt = *credit;
    if (!receipt) return;
    if (!ex->fence) rt_fatal("vk: inline update credit requires a recording scene");
    if (!ex->dc) ex->dc = dc;
    CbRes *r = cb_res(ex);
    plat_mutex_lock(&spare_lock);
    int valid = !scratch_stopped && !r->update_credit && !receipt->owner && receipt->ready &&
        scratch_credit.receipts && receipt->incarnation == scratch_credit.incarnation;
    if (valid) {
        receipt->owner = r;
        r->update_credit = receipt;
    }
    plat_mutex_unlock(&spare_lock);
    if (!valid) rt_fatal("vk: inline update credit cannot enter this recording");
    *credit = NULL;
}

static VkResult update_slab_create(uint64_t bytes, int allow_growth, UpdateSlab **out, RcVmaDependency *dependency) {
    UpdateSlab *slab = calloc(1, sizeof *slab);
    if (!slab) return VK_ERROR_OUT_OF_HOST_MEMORY;
    uint64_t size = bytes > CHUNK_BYTES ? bytes : CHUNK_BYTES;
    if (!scratch_take_spare(size, &slab->chunk)) {
        if (!allow_growth) { free(slab); return VK_NOT_READY; }
        VkBufferCreateInfo bi;
        VmaAllocationCreateInfo ai;
        scratch_chunk_specs(size, &bi, &ai);
        VmaAllocator allocator = vk_ctx()->vma;
        RcVmaRequest request = {.producer = RC_BUDGET_BUFFER, .required = 1, .dependency = dependency};
        VmaAllocationInfo info;
        VkResult result = resource_core_vma_create_buffer(&request, allocator, &bi, &ai,
            &slab->chunk.buf, &slab->chunk.alloc, &info, NULL);
        if (result != VK_SUCCESS) { free(slab); return result; }
        if (!info.pMappedData) {
            resource_core_vma_destroy_buffer(allocator, slab->chunk.buf, slab->chunk.alloc);
            free(slab);
            return VK_ERROR_MEMORY_MAP_FAILED;
        }
        slab->chunk.map = info.pMappedData;
        slab->chunk.size = size;
        if (resource_core_vma_allocation_cost(slab->chunk.alloc, &slab->chunk.native_cost) != RC_ADMISSION_OK)
            rt_fatal("vk: inline update slab lost its allocation owner");
        if (size > CHUNK_BYTES) {
            VmaAllocationInfo2 placement;
            vmaGetAllocationInfo2(allocator, slab->chunk.alloc, &placement);
            slab->memory_type = info.memoryType;
            slab->suballocated = !placement.dedicatedMemory;
        }
    }
    slab->chunk.used = 0;
    *out = slab;
    return VK_SUCCESS;
}

static int scratch_placement_fits(uint64_t bytes, const RcVmaDependency *dependency) {
    const VkCtx *c = vk_ctx();
    uint32_t type = dependency->memory_type;
    if (!c || type >= c->mem_props.memoryTypeCount || type >= VK_MAX_MEMORY_TYPES) return 0;
    const VkMemoryType *memory_type = &c->mem_props.memoryTypes[type];
    uint32_t heap = memory_type->heapIndex;
    if (heap >= c->mem_props.memoryHeapCount || heap >= VK_MAX_MEMORY_HEAPS) return 0;
    uint64_t size = bytes > CHUNK_BYTES ? bytes : CHUNK_BYTES;
    uint64_t physical = c->mem_props.memoryHeaps[heap].size;
    if (size > physical) return 0;

    // The VMA growth bound may include a larger block. Test the selected buffer's actual requirements.
    VkBufferCreateInfo bi;
    VmaAllocationCreateInfo ai;
    scratch_chunk_specs(size, &bi, &ai);
    if ((memory_type->propertyFlags & ai.requiredFlags) != ai.requiredFlags) return 0;
    VkDeviceBufferMemoryRequirements query = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_BUFFER_MEMORY_REQUIREMENTS, .pCreateInfo = &bi};
    VkMemoryRequirements2 requirements = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
    vkGetDeviceBufferMemoryRequirements(c->device, &query, &requirements);
    VkMemoryRequirements native = requirements.memoryRequirements;
    return native.size >= size && native.size <= physical && (native.memoryTypeBits & (1u << type));
}

static int scratch_oom_can_progress(VkExec *ex, uint64_t requested, uint64_t aligned,
                                    const RcVmaDependency *dependency) {
    if (!dependency->selected || dependency->owner_full || vk_device_is_lost()) return 0;
    VkDrawScratchWaitContext wait = {.ex = ex, .bytes = requested};
    if (!vk_exec_draw_scratch_spare_ready(&wait)) {
        RcBudgetReadiness now;
        resource_core_budget_readiness(1, &now);
        if (!vk_exec_draw_scratch_prefix_useful(ex, requested, dependency, &now) &&
            !vk_exec_draw_scratch_prior_useful(ex, requested, dependency, &now)) return 0;
    }
    return scratch_placement_fits(aligned, dependency);
}

void vk_exec_draw_update_drop(VkExecUpdateDestination *destination) {
    vk_mem_span_capture_release(&destination->hold);
    free(destination->writes);
    *destination = (VkExecUpdateDestination){0};
}

RcRegistryResult vk_exec_draw_update_select(const p_update_ub *update, VkExecUpdateDestination *destination) {
    if (!update->size || !update->dst) return RC_REGISTRY_OK;
    if (update->size > UINT64_MAX - update->dst) return RC_REGISTRY_INVALID;
    // UpdateUniformBuffer previously picked an already-installed mirror. Before scratch admission it can
    // commit to the same cold import for this scene without creating a mirror or changing the GPA table.
    RcRegistryResult result = vk_mem_span_prepare_native_input(update->dst, update->size, 0, VK_MEM_MIRROR_IMPORT,
                                                               &destination->span, &destination->hold);
    if (result == RC_REGISTRY_UNSUPPORTED) {
        VkMemSpan compatibility;
        destination->backed = vk_mem_lookup(update->dst, update->size, &compatibility);
        return RC_REGISTRY_OK;
    }
    if (result != RC_REGISTRY_OK) return result;
    destination->backed = 1;
    destination->count = vk_mem_span_input_intervals(destination->hold, update->dst, update->size,
                                                     &destination->writes);
    if (!destination->count) {
        vk_exec_draw_update_drop(destination);
        return RC_REGISTRY_CAPACITY;
    }
    return RC_REGISTRY_OK;
}

static VkResult scratch_grant_prepare(VkExec *ex, uint32_t opcode, const void *payload, uint64_t dst,
                                      uint64_t requested, VkExecUpdateDestination *destination,
                                      VkDrawScratchUpdate **grant, RcVmaDependency *dependency) {
    *grant = NULL;
    *dependency = (RcVmaDependency){0};
    if (!requested) return VK_SUCCESS;
    uint64_t bytes = scratch_span_bytes(requested);
    if (!bytes || requested > UINT64_MAX - dst || !ex->fence || ex->resource_next == UINT64_MAX)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!ex->dc) ex->dc = dc;
    CbRes *r = update_current(ex);
    if (r && r->update_pending.payload) rt_fatal("vk: ordered scratch already has an unpublished span");

    UpdateSlab *slab = NULL;
    uint64_t offset = 0;
    int fresh = 0, protected_span = 0;
    if (destination && destination->hold && !vk_mem_span_capture_current(destination->hold, &destination->span))
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!destination || destination->backed) {
        for (slab = r ? r->update_slabs : NULL; slab; slab = slab->next)
            if (bytes <= slab->chunk.size - slab->chunk.used) break;
        if (slab) offset = slab->chunk.used;
        else if (r && r->update_credit) {
            plat_mutex_lock(&spare_lock);
            protected_span = update_credit_fit(r, bytes, &offset);
            plat_mutex_unlock(&spare_lock);
        }
        if (!slab && !protected_span) {
            VkResult result = update_slab_create(bytes, 1, &slab, dependency);
            if ((result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY) &&
                scratch_oom_can_progress(ex, requested, bytes, dependency)) return VK_NOT_READY;
            if (result == VK_NOT_READY && opcode == OP_DRAW && dependency->selected &&
                !scratch_placement_fits(bytes, dependency)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
            if (result != VK_SUCCESS) return result;
            fresh = 1;
        }
    }
    // A hole owns no scratch. A backed update carries its selected incarnation through a refused
    // attempt and through actual output declaration. Guest command bytes remain in the recording.
    if (!r) r = cb_res(ex);
    r->update_pending = (VkDrawScratchUpdate){.owner = r, .payload = payload, .slab = slab, .opcode = opcode,
        .fence = ex->fence, .ordinal = ex->resource_next + 1, .dst = dst, .bytes = requested,
        .offset = offset, .aligned = bytes, .fresh = fresh, .protected_span = protected_span};
    if (destination) {
        r->update_pending.destination = *destination;
        *destination = (VkExecUpdateDestination){0};
    }
    *grant = &r->update_pending;
    return VK_SUCCESS;
}

VkResult vk_exec_draw_update_prepare(VkExec *ex, const p_update_ub *u, VkExecUpdateDestination *destination,
                                     VkDrawScratchUpdate **grant, RcVmaDependency *dependency) {
    return scratch_grant_prepare(ex, OP_UPDATE_UB, u, u->dst, u->size, destination, grant, dependency);
}

VkResult vk_exec_draw_index_prepare(VkExec *ex, const p_draw *d, VkDrawScratchUpdate **grant,
                                    RcVmaDependency *dependency) {
    return scratch_grant_prepare(ex, OP_DRAW, d, 0, nvn_generated_draw_index_bytes(d), NULL, grant, dependency);
}

static CbRes *update_grant_owner(VkExec *ex, VkDrawScratchUpdate *grant) {
    CbRes *r = update_current(ex);
    if (!r || grant != &r->update_pending || !grant->payload || grant->owner != r || grant->fence != ex->fence)
        rt_fatal("vk: ordered scratch grant has the wrong recording owner");
    return r;
}

void vk_exec_draw_update_cancel(VkExec *ex, VkDrawScratchUpdate *grant) {
    if (!grant) return;
    CbRes *r = update_grant_owner(ex, grant);
    if (grant->opcode != OP_UPDATE_UB) rt_fatal("vk: update cancellation cannot take a generated-index grant");
    update_cancel_pending(r);
}

void vk_exec_draw_index_finish(VkExec *ex, VkDrawScratchUpdate *grant) {
    if (!grant) return;
    CbRes *r = update_current(ex);
    if (!r || grant != &r->update_pending) rt_fatal("vk: generated-index grant has the wrong recording owner");
    if (!grant->payload) return; // Consumed by op_draw.
    update_grant_owner(ex, grant);
    if (grant->opcode != OP_DRAW) rt_fatal("vk: generated-index cancellation cannot take an update grant");
    update_cancel_pending(r);
}

static void update_publish(CbRes *r, UpdateSlab *slab) {
    plat_mutex_lock(&spare_lock);
    if (!r->update_slabs) {
        r->update_prev = update_tail;
        if (update_tail) update_tail->update_next = r;
        else update_head = r;
        update_tail = r;
    }
    slab->next = r->update_slabs;
    r->update_slabs = slab;
    plat_mutex_unlock(&spare_lock);
}

// Only direct reuse, destruction of a held native record, and release in a constrained domain or the
// selected default-pool placement can make this exact request ready. Estimates here never grant capacity.
static int scratch_slabs_useful(const UpdateSlab *slabs, uint64_t bytes, const RcVmaDependency *dependency,
                                const RcBudgetReadiness *now) {
    uint64_t size = bytes > CHUNK_BYTES ? bytes : CHUNK_BYTES;
    for (const UpdateSlab *slab = slabs; slab; slab = slab->next) {
        const Chunk *chunk = &slab->chunk;
        if (size == CHUNK_BYTES && chunk->size == CHUNK_BYTES) return 1;
        if (dependency->owner_full || !now->records_available) {
            // Oversized slabs were admitted directly and are destroyed instead of entering the spare pool.
            if (chunk->size > CHUNK_BYTES) return 1;
            continue;
        }
        if (dependency->can_reuse && slab->suballocated && slab->memory_type == dependency->memory_type &&
            chunk->size >= size && resource_core_budget_peak_ready(&dependency->reuse, now)) return 1;
        for (unsigned d = 0; d < RC_ADMISSION_MAX_DOMAINS; d++)
            if (chunk->native_cost.amount[d] && (now->usable_mask & (1u << d)) &&
                dependency->peak.amount[d] > now->available.amount[d]) return 1;
    }
    return 0;
}

int vk_exec_draw_scratch_prefix_useful(VkExec *ex, uint64_t requested, const RcVmaDependency *dependency,
                                       const RcBudgetReadiness *now) {
    uint64_t bytes = scratch_span_bytes(requested);
    const CbRes *owner = update_current(ex);
    if (!bytes || !dependency->selected || !owner || owner->update_pending.payload) return 0;
    plat_mutex_lock(&spare_lock);
    const VkDrawScratchCredit *credit = owner->update_credit;
    int own_credit = credit && credit->incarnation == scratch_credit.incarnation && bytes <= credit->bytes &&
        scratch_credit.borrower == owner && scratch_credit.chunk.used;
    int useful = own_credit || scratch_slabs_useful(owner->update_slabs, bytes, dependency, now);
    plat_mutex_unlock(&spare_lock);
    return useful;
}

uint64_t vk_exec_draw_scratch_prior_useful(VkExec *ex, uint64_t requested, const RcVmaDependency *dependency,
                                         const RcBudgetReadiness *now) {
    enum { PRIOR_OWNER_SCAN = 32 };
    uint64_t bytes = scratch_span_bytes(requested);
    if (!bytes || !dependency->selected || vk_device_is_lost()) return 0;
    uint64_t done = vk_sync_fence_done(), handed = vk_sync_handed_fence(), fence = 0;
    if (handed <= done) return 0;
    const CbRes *current = update_current(ex);
    plat_mutex_lock(&spare_lock);
    const VkDrawScratchCredit *credit = current ? current->update_credit : NULL;
    const CbRes *borrower = scratch_credit.borrower;
    if (credit && credit->incarnation == scratch_credit.incarnation && bytes <= credit->bytes && borrower &&
        scratch_credit.chunk.used && borrower->fence > done && borrower->fence <= handed && borrower->fence < ex->fence)
        fence = borrower->fence;
    unsigned checked = 0;
    for (const CbRes *owner = update_head; owner && checked < PRIOR_OWNER_SCAN; owner = owner->update_next, checked++) {
        if (owner->fence >= ex->fence || owner->fence > handed || (fence && owner->fence >= fence)) break;
        if (owner->fence > done && scratch_slabs_useful(owner->update_slabs, bytes, dependency, now)) {
            fence = owner->fence;
            break;
        }
    }
    plat_mutex_unlock(&spare_lock);
    return fence;
}

void vk_exec_draw_update_prefix_completed(VkExec *ex, uint64_t scene) {
    if (!scene || scene != ex->fence) rt_fatal("vk: ordered scratch prefix proof names the wrong scene");
    CbRes *r = update_current(ex);
    if (!r) return;
    if (r->update_pending.payload) rt_fatal("vk: ordered scratch prefix completed with an unpublished span");
    plat_mutex_lock(&spare_lock);
    int borrower_released = scratch_credit.borrower == r;
    if (borrower_released) {
        scratch_credit.borrower = NULL;
        scratch_credit.chunk.used = 0;
    }
    plat_mutex_unlock(&spare_lock);
    update_release(update_detach(r));
    if (borrower_released) resource_core_budget_progress();
}

static void update_begin(VkExec *ex) {
    upd_begin(ex);
    vk_exec_frame.ub_updates++;
    if (ex->in_pass) vk_exec_frame.ub_pass_breaks++;
    vk_exec_barrier(ex);   // earlier draws finished with the old contents
}

static void update_emit(VkExec *ex, const p_update_ub *u, VkMemSpan sp, VkExecUpdateDestination *destination,
                        VkBuffer buffer, VkDeviceSize offset) {
    if (destination->hold) {
        if (!UPD.watched)
            UPD.watched = rc_registry_produced_scene_begin(rc_registry_runtime(), ex->fence) == RC_REGISTRY_OK;
        int visible = vk_mem_span_input_cpu_visible(destination->hold);
        note_buffer_written(ex, u->dst, u->size, &sp, visible, destination->writes, destination->count);
        vk_exec_record_native_input_provider(ex, &destination->hold);
    } else {
        VK_MEM_PICK(sp);
        note_written(ex, u->dst, u->size, &sp);
    }
    VkBufferCopy cp = {offset, sp.offset, u->size};
    vkCmdCopyBuffer(ex->cb, buffer, sp.buffer, 1, &cp);
    commit_recorded_writes(ex);
    vk_mem_gpu_wrote(&sp, u->size);
    vk_usnap_drop(u->dst, u->size);
    ex->recorded++;
    vk_mem_count(sp.cls, VK_MUSE_GPU_WRITE, u->size);
    upd_note(ex, u, sp, destination);
}

static uint8_t *scratch_grant_take(CbRes *r, VkDrawScratchUpdate *grant, VkBuffer *buffer, VkDeviceSize *offset) {
    UpdateSlab *slab = grant->slab;
    *offset = grant->offset;
    Chunk credit_chunk;
    Chunk *chunk;
    if (grant->protected_span) {
        uint64_t fitted;
        plat_mutex_lock(&spare_lock);
        int valid = update_credit_fit(r, grant->aligned, &fitted) && fitted == *offset;
        if (valid) {
            scratch_credit.borrower = r;
            scratch_credit.chunk.used += grant->aligned;
            credit_chunk = scratch_credit.chunk;
        }
        plat_mutex_unlock(&spare_lock);
        if (!valid) rt_fatal("vk: protected ordered scratch span changed before recording");
        chunk = &credit_chunk;
    } else {
        if (!slab) rt_fatal("vk: ordered scratch grant has no native span");
        chunk = &slab->chunk;
        if (*offset > chunk->size || chunk->used != *offset || grant->aligned > chunk->size - *offset)
            rt_fatal("vk: ordered scratch span changed before recording");
        chunk->used += grant->aligned;
        if (grant->fresh) update_publish(r, slab);
    }
    *buffer = chunk->buf;
    uint8_t *map = chunk->map + *offset;
    r->update_pending = (VkDrawScratchUpdate){0};
    return map;
}

static uint32_t *draw_index_consume(VkExec *ex, const p_draw *d, uint64_t bytes, VkBuffer *buffer, VkDeviceSize *offset) {
    CbRes *r = update_current(ex);
    VkDrawScratchUpdate *grant = r ? &r->update_pending : NULL;
    update_grant_owner(ex, grant);
    if (grant->opcode != OP_DRAW || grant->payload != d || grant->bytes != bytes || grant->ordinal != ex->resource_op)
        rt_fatal("vk: generated-index grant names a different draw");
    return (uint32_t *)scratch_grant_take(r, grant, buffer, offset);
}

static void update_commit(VkExec *ex, const p_update_ub *u, VkDrawScratchUpdate *grant) {
    if (!u->size && !grant) return;
    CbRes *r = update_grant_owner(ex, grant);
    if (grant->opcode != OP_UPDATE_UB || grant->payload != u || grant->dst != u->dst ||
        grant->bytes != u->size || grant->ordinal != ex->resource_op)
        rt_fatal("vk: inline update grant names a different operation");
    VkExecUpdateDestination *selected = &grant->destination;
    VkMemSpan destination = selected->span;
    if (selected->hold) {
        int visible = vk_mem_span_input_cpu_visible(selected->hold);
        if (!grant->declared || !vk_mem_span_record_input(selected->hold, &destination) ||
            !resource_effects_buffer_prepare_intervals(selected->writes, selected->count, visible) ||
            !resource_effects_buffer_prepare(u->dst, u->size, visible)) {
            update_cancel_pending(r);
            vk_exec_required_graphics_unavailable(ex, OP_UPDATE_UB, "retained inline uniform destination changed");
            return;
        }
    } else if (!selected->backed || !vk_mem_resolve(u->dst, u->size, &destination)) {
        int newly_backed = !selected->backed && vk_mem_lookup(u->dst, u->size, &destination);
        update_cancel_pending(r);
        if (newly_backed)
            vk_exec_required_graphics_unavailable(ex, OP_UPDATE_UB, "unmapped inline uniform destination changed");
        else warn_once(W_UB, "UpdateUniformBuffer to %#llx is not backed: dropped", (unsigned long long)u->dst);
        return;
    }
    VkExecUpdateDestination ownership = *selected;
    VkBuffer buffer;
    VkDeviceSize offset;
    uint8_t *map = scratch_grant_take(r, grant, &buffer, &offset);
    update_begin(ex);
    memcpy(map, u->data, u->size);
    update_emit(ex, u, destination, &ownership, buffer, offset);
    vk_exec_draw_update_drop(&ownership);
}

static int replay_op_timing(void);
void vk_exec_draw_update_commit(VkExec *ex, const p_update_ub *u, VkDrawScratchUpdate *grant) {
    if (!ex->dc) ex->dc = dc;
    RESOURCE_IMAGE_SCOPE(image_writes, ex->fence);
    RWT_MAYBE_DRAW(work_draw_scope, 1, RWT_KIND_UPDATE);
    int batch = resource_prep_mode() ? rec_batch_begin(ex->cb) : 0;
    int timed = replay_op_timing();
    uint64_t t0 = timed ? plat_now_ns() : 0;
    update_commit(ex, u, grant);
    cancel_unrecorded_writes(ex);
    if (batch) rec_batch_end(batch);
    if (timed) perf_replay_op_at(PERF_RP_DRAW, OP_UPDATE_UB, plat_now_ns() - t0);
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
    case OP_UPDATE_UB: rt_fatal("vk: inline uniform update reached draw dispatch without an ordered grant");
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
        RESOURCE_IMAGE_SCOPE(image_writes, ex->fence); \
        WORK_HANDLER(drawing, opcode); \
        int batch = (drawing) && resource_prep_mode() ? rec_batch_begin(ex->cb) : 0; \
        int timed = replay_op_timing(); \
        uint64_t t0 = timed ? plat_now_ns() : 0; \
        body; \
        if (drawing) cancel_unrecorded_writes(ex); \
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
    RESOURCE_IMAGE_SCOPE(image_writes, ex->fence);
    static int on = -1;
    if (on < 0) on = cfg_bool("NX2NAVI_REPLAY_TIME");
    int drawing = op_is_draw(op);
    RWT_MAYBE_DRAW(work_draw_scope, drawing, work_kind(op));
    int batch = drawing && resource_prep_mode() ? rec_batch_begin(ex->cb) : 0;
    uint64_t t0 = on ? plat_now_ns() : 0;
    op_draw_impl(ex, op, payload);
    if (drawing) cancel_unrecorded_writes(ex);
    if (batch) rec_batch_end(batch);    // implementation early returns rejoin here; pure state ops have no scope
    if (on) perf_replay_op_at(drawing ? PERF_RP_DRAW : PERF_RP_BIND, op, plat_now_ns() - t0);
}

// NX2NAVI_TRACE=perf "mem: sizes" (perf.c): the image view cache (under the texture lock), the spare descriptor pools
// and transient chunks, and the continuations held for event order.
void vk_exec_sizes(PerfSizes *s) {
    vk_texture_lock();
    uint64_t views = view_of.n, imgs = views_by_image.n;
    vk_texture_unlock();
    plat_mutex_lock(&spare_lock);
    uint64_t sp = (uint64_t)nspare_pool, sc = (uint64_t)nspare_chunk;
    plat_mutex_unlock(&spare_lock);
    perf_size(s, "image views", views, 0, PERF_SIZE_NONE);
    perf_size(s, "images with views", imgs, 0, PERF_SIZE_NONE);
    perf_size(s, "spare descriptor pools", sp, SPARE_POOLS, PERF_SIZE_NONE);
    perf_size(s, "spare transient chunks", sc, SPARE_CHUNKS, sc * CHUNK_BYTES);
    perf_size(s, "held continuations", (uint64_t)vk_exec_held(), 36, PERF_SIZE_NONE);
    uint64_t contexts=1+__atomic_load_n(&prepared_context_count,__ATOMIC_RELAXED);
    perf_size(s,"effect dependency memos",__atomic_load_n(&effect_memo_live_slots,__ATOMIC_RELAXED),
        contexts*EFFECT_MEMO_SLOTS,__atomic_load_n(&effect_memo_live_bytes,__ATOMIC_RELAXED));
}

// ---- required graphics payload preparation

VkExecGraphicsScratch *vk_exec_draw_graphics_scratch_enter(VkExecGraphicsScratch *scratch) {
    VkExecGraphicsScratch *previous = graphics_payload_current;
    graphics_payload_current = scratch;
    return previous;
}

static void graphics_slab_adopt(CbRes *r, UpdateSlab *slab) {
    plat_mutex_lock(&spare_lock);
    if (!r->graphics_slabs) {
        r->graphics_prev = graphics_tail;
        if (graphics_tail) graphics_tail->graphics_next = r;
        else graphics_head = r;
        graphics_tail = r;
    }
    slab->next = r->graphics_slabs;
    r->graphics_slabs = slab;
    plat_mutex_unlock(&spare_lock);
}

static void graphics_payload_initialize(VkExec *ex, VkExecGraphicsScratch *plan, uint32_t base_instance) {
    if (!plan->demand.slots) return;
    UpdateSlab *slab = plan->slab;
    uint8_t *map = slab->chunk.map + plan->start;
    const uint32_t dim[3] = {0};
    for (unsigned st = 0; st < GRAPHICS_PAYLOAD_SUPPORT; st++)
        if (plan->demand.slots & (1u << st))
            vk_c0_fill(map + plan->demand.offsets[st], (int)st, ex->ssbo[st], ex->ubo[st], dim, base_instance);
}

static VkResult graphics_scratch_claim(VkExec *ex, VkExecGraphicsScratch initial, uint32_t base_instance,
                                      int allow_growth, VkExecGraphicsScratch **out,
                                      RcVmaDependency *dependency) {
    VkExecGraphicsScratch plan = initial;
    if (!ex->dc) ex->dc = dc;
    CbRes *r = update_current(ex);
    UpdateSlab *slab = r ? r->graphics_slabs : NULL;
    for (; slab; slab = slab->next)
        if (graphics_payload_fit(&plan.demand, &slab->chunk, &plan.start)) break;

    VkExecGraphicsScratch *grant = malloc(sizeof *grant);
    if (!grant) return VK_ERROR_OUT_OF_HOST_MEMORY;
    if (!slab) {
        VkResult result = update_slab_create(plan.demand.bytes, allow_growth, &slab, dependency);
        if (result == VK_NOT_READY && dependency->selected && !scratch_placement_fits(plan.demand.bytes, dependency))
            result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        if (result != VK_SUCCESS) { free(grant); return result; }
        plan.fresh = 1;
    }
    if (vk_device_is_lost() || vk_sync_stopping() || vk_exec_recording_failed()) {
        if (plan.fresh) update_release(slab);
        free(grant);
        return vk_device_is_lost() ? VK_ERROR_DEVICE_LOST : VK_ERROR_INITIALIZATION_FAILED;
    }

    if (!r) r = cb_res(ex);
    if (plan.fresh) graphics_slab_adopt(r, slab);
    plan.owner = r;
    plan.slab = slab;
    plan.prior_used = slab->chunk.used;
    slab->chunk.used = plan.start + plan.demand.bytes;
    graphics_payload_initialize(ex, &plan, base_instance);
    *grant = plan;
    *out = grant;
    return VK_SUCCESS;
}

static int graphics_payload_plan(VkExec *ex, const VkPipeState *state, const VkPipeInfo *info,
                                 uint32_t opcode, const void *payload, VkExecGraphicsScratch *out,
                                 uint32_t *base) {
    int mesh = opcode == OP_DRAW_MESH || opcode == OP_DRAW_MESH_IND;
    uint32_t base_instance = 0;
    switch (opcode) {
    case OP_DRAW: base_instance = (uint32_t)((const p_draw *)payload)->base_instance; break;
    case OP_DRAW_IDX: base_instance = (uint32_t)((const p_draw_idx *)payload)->base_instance; break;
    case OP_DRAW_IDX_IND: case OP_DRAW_MESH: case OP_DRAW_MESH_IND: break;
    default: return 0;
    }

    uint64_t ordinal = ex->resource_op ? ex->resource_op : ex->resource_next + 1;
    VkExecGraphicsScratch plan = {.info = info, .ordinal = ordinal, .opcode = opcode};
    if (!graphics_payload_demand(info, vk_ctx()->props.limits.minUniformBufferOffsetAlignment, c0_on(), &plan.demand))
        return 0;
    plan.shader[NVN_STAGE_VS] = state->vs;
    if (mesh) plan.shader[NVN_STAGE_MESH] = state->vs;
    plan.shader[NVN_STAGE_FS] = state->fs;
    if (mesh) plan.shader[NVN_STAGE_TASK] = state->ts;
    for (unsigned st = 0; st < GRAPHICS_PAYLOAD_SUPPORT; st++)
        if ((plan.demand.slots & (1u << st)) && !plan.shader[st]) return 0;

    if (opcode == OP_DRAW_IDX) {
        const p_draw_idx *draw = payload;
        if (draw->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE && draw->count > 0) {
            VkDeviceSize widened = (uint64_t)draw->count * sizeof(uint16_t), padded;
            if (!graphics_payload_align(widened, plan.demand.alignment, &padded) ||
                padded > UINT64_MAX - plan.demand.bytes) return 0;
            plan.widen_draw = draw;
            plan.widen_restart = state->prim_restart != 0;
            plan.widen_offset = plan.demand.bytes;
            plan.widen_bytes = widened;
            plan.demand.bytes += padded;
        }
    }
    *out = plan;
    *base = base_instance;
    return 1;
}

static void graphics_widen_bytes(uint16_t *out, const uint8_t *source, uint64_t count, int restart) {
    for (uint64_t i = 0; i < count; ++i)
        out[i] = restart && source[i] == UINT8_MAX ? UINT16_MAX : source[i];
}

static VkExecHostInputResult graphics_widen_capture(VkExecGraphicsScratch *grant, const VkMemSpan *span,
                                                   const VkMemSpanCapture *hold) {
    uint64_t address = grant->widen_draw->ibuf, count = (uint64_t)grant->widen_draw->count;
    if (!span || span->alloc || !hold || !address || count > UINT64_MAX - address)
        return VK_EXEC_HOST_INPUT_UNSUPPORTED;
    RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read) || read.scene != grant->owner->fence || read.ordinal != grant->ordinal * 2)
        return VK_EXEC_HOST_INPUT_STALE;

    uint16_t *out = (uint16_t *)(grant->slab->chunk.map + grant->start + grant->widen_offset);
    VkDescriptorBufferInfo descriptor;
    VkUsnapLease lease;
    const uint8_t *snapshot = vk_usnap_map();
    if (snapshot && vk_usnap_find_lease_at(address, count, 1, read, &descriptor, &lease)) {
        if (!vk_mem_span_capture_current(hold, span)) return VK_EXEC_HOST_INPUT_STALE;
        graphics_widen_bytes(out, snapshot + descriptor.offset, count, grant->widen_restart);
        if (!vk_usnap_lease_valid_at(&lease, read) || !vk_mem_span_capture_current(hold, span))
            return VK_EXEC_HOST_INPUT_STALE;
    } else {
        // The common input borrow checks mapping and earlier GPU authority. Freeze also checks uninstrumented CPU stores.
        const uint64_t region_size = UINT64_C(1) << 21;
        const uint64_t first = address & ~(region_size - 1);
        const uint64_t last = (address + count - 1) & ~(region_size - 1);
        int frozen = 1;
        for (uint64_t region = first; frozen; region += region_size) {
            frozen = mem_freeze(region);
            if (region == last) break;
        }
        uint64_t protection = frozen ? mem_protection_serial() : 0;
        int stable = frozen && protection != 0;
        for (uint64_t region = first; stable; region += region_size) {
            stable = mem_frozen_stable(region);
            if (region == last) break;
        }

        VkExecHostInputRead source = {0};
        VkExecHostInputResult result = vk_exec_host_input_begin(hold, span, address, count, read, &source);
        if (result != VK_EXEC_HOST_INPUT_READY) return result;
        if (!source.bytes) rt_fatal("vk: ready byte index input has no retained bytes");
        if (!stable || !mem_protection_range_unchanged(address, count, protection)) {
            vk_exec_host_input_cancel(&source);
            return frozen && protection ? VK_EXEC_HOST_INPUT_STALE : VK_EXEC_HOST_INPUT_UNSUPPORTED;
        }
        graphics_widen_bytes(out, source.bytes, count, grant->widen_restart);
        result = vk_exec_host_input_finish(&source);
        if (result == VK_EXEC_HOST_INPUT_UNSUPPORTED) return VK_EXEC_HOST_INPUT_STALE;
        if (result != VK_EXEC_HOST_INPUT_READY) return result;
        if (!mem_protection_range_unchanged(address, count, protection)) return VK_EXEC_HOST_INPUT_STALE;
    }
    vk_mem_count(span->cls, VK_MUSE_CPU_READ, count);
    return VK_EXEC_HOST_INPUT_READY;
}

static VkResult graphics_scratch_prepare_indexed(VkExec *ex, const VkPipeState *state, const VkPipeInfo *info,
                                                uint32_t opcode, const void *payload, const VkMemSpan *span,
                                                const VkMemSpanCapture *hold, int allow_growth, int legacy,
                                                VkExecGraphicsScratch **out, uint64_t *demand_bytes,
                                                RcVmaDependency *dependency, VkExecHostInputResult *source) {
    *source = VK_EXEC_HOST_INPUT_READY;
    *out = NULL;
    *demand_bytes = 0;
    *dependency = (RcVmaDependency){0};
    if (vk_device_is_lost()) return VK_ERROR_DEVICE_LOST;
    if (vk_sync_stopping() || vk_exec_recording_failed() || !state || !payload || !ex->fence ||
        ex->resource_next >= (UINT64_MAX - 1) / 2) return VK_ERROR_INITIALIZATION_FAILED;

    VkExecGraphicsScratch plan;
    uint32_t base_instance;
    if (!graphics_payload_plan(ex, state, info, opcode, payload, &plan, &base_instance))
        return VK_ERROR_INITIALIZATION_FAILED;
    if (legacy && plan.widen_draw) {
        plan.demand.bytes = plan.widen_offset;
        plan.widen_draw = NULL;
        plan.widen_bytes = 0;
    }
    *demand_bytes = plan.demand.bytes;
    if (!plan.demand.bytes) return VK_SUCCESS;
    VkResult result = graphics_scratch_claim(ex, plan, base_instance, allow_growth, out, dependency);
    if (result != VK_SUCCESS || !plan.widen_bytes) return result;
    *source = graphics_widen_capture(*out, span, hold);
    if (*source == VK_EXEC_HOST_INPUT_READY) return VK_SUCCESS;
    vk_exec_draw_graphics_scratch_finish(out);
    if (*source != VK_EXEC_HOST_INPUT_STOPPED && *source != VK_EXEC_HOST_INPUT_UNSUPPORTED)
        rt_log("vk: byte index input preparation refused (%d) at %llu/%llu",
               *source, (unsigned long long)ex->fence, (unsigned long long)vk_exec_resource_position().ordinal);
    if (*source == VK_EXEC_HOST_INPUT_CAPACITY) return VK_ERROR_TOO_MANY_OBJECTS;
    if (*source == VK_EXEC_HOST_INPUT_UNSUPPORTED) return VK_ERROR_FEATURE_NOT_PRESENT;
    return VK_ERROR_INITIALIZATION_FAILED;
}

VkResult vk_exec_draw_graphics_scratch_prepare(VkExec *ex, const VkPipeState *state, const VkPipeInfo *info,
                                                uint32_t opcode, const void *payload, int allow_growth,
                                                VkExecGraphicsScratch **out, uint64_t *demand_bytes,
                                                RcVmaDependency *dependency) {
    VkExecHostInputResult source;
    return graphics_scratch_prepare_indexed(ex, state, info, opcode, payload, NULL, NULL, allow_growth, 1,
                                            out, demand_bytes, dependency, &source);
}

static int mfb_payload_phase(VkExec *ex, const MfbPhaseUse *phase, int stage, uint32_t opcode,
                             VkExecGraphicsScratch *span) {
    if (!phase->shader) return 1;
    VkExecGraphicsScratch plan = {.info = phase->info, .ordinal = ex->resource_op,
                                  .opcode = opcode, .stage_override = stage};
    if (!graphics_payload_demand_at(phase->info, vk_ctx()->props.limits.minUniformBufferOffsetAlignment,
                                    c0_on(), stage, &plan.demand))
        return 0;
    plan.shader[stage] = phase->shader;
    *span = plan;
    return 1;
}

static void mfb_materialize_span(VkExec *ex, VkExecGraphicsScratch *owner, VkExecGraphicsScratch *span, VkDeviceSize offset) {
    span->owner = owner->owner;
    span->slab = owner->slab;
    span->start = owner->start + offset;
    span->cohort = owner;
    graphics_payload_initialize(ex, span, 0);
}

static VkExecGraphicsResult mfb_claim_payload(VkExec *ex, MfbDraw *mfb, VkExecGraphicsScratch root) {
    VkDrawScratchWaitContext wait = {.ex = ex, .bytes = root.demand.bytes};
    uint64_t observed_prior = 0;
    int tried_spare = 0;
    for (;;) {
        RcVmaDependency dependency = {0};
        VkResult result = graphics_scratch_claim(ex, root, 0, 1, &mfb->scratch_owner, &dependency);
        if (result == VK_ERROR_DEVICE_LOST) vk_device_lost_check(result, "preparing transformed mesh binding scratch");
        if (mfb_transform_stopped() || vk_exec_recording_failed()) return VK_EXEC_GRAPHICS_STOPPED;
        if (result == VK_SUCCESS) return VK_EXEC_GRAPHICS_READY;
        if (result != VK_NOT_READY || !dependency.selected) return VK_EXEC_GRAPHICS_UNAVAILABLE;
        RcBudgetReadiness now;
        resource_core_budget_readiness(1, &now);
        uint64_t older = vk_exec_draw_graphics_scratch_prior_useful(ex, wait.bytes, &dependency, &now);
        VkSyncProgressResult progress;
        if (older > observed_prior && older < ex->fence) {
            observed_prior = older;
            progress = older <= vk_sync_fence_done() ? VK_SYNC_PROGRESS_COMPLETE : vk_sync_progress_wait_prior(older);
        } else {
            int (*spare_ready)(void *) = tried_spare ? NULL : vk_exec_draw_graphics_scratch_spare_ready;
            progress = vk_sync_progress_wait_capacity(&dependency, spare_ready, &wait);
            if (progress == VK_SYNC_PROGRESS_COMPLETE && spare_ready && spare_ready(&wait)) tried_spare = 1;
        }
        if (progress == VK_SYNC_PROGRESS_STOPPED || progress == VK_SYNC_PROGRESS_STOPPED_AFTER_CUT)
            return VK_EXEC_GRAPHICS_STOPPED;
        if (progress != VK_SYNC_PROGRESS_COMPLETE) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    }
}

static VkExecGraphicsResult mfb_scratch_cohort_ready(VkExec *ex, VkExecGraphicsDraw *draw) {
    enum { TASK_PAYLOAD, MESH_PAYLOAD, FINAL_PAYLOAD };
    MfbDraw *mfb = draw->fallback;
    if (mfb->scratch_prepared) return VK_EXEC_GRAPHICS_READY;
    memset(mfb->spans, 0, sizeof mfb->spans);
    VkExecGraphicsScratch *task = &mfb->spans[TASK_PAYLOAD], *mesh = &mfb->spans[MESH_PAYLOAD];
    VkExecGraphicsScratch *final = &mfb->spans[FINAL_PAYLOAD];
    if (!mfb_payload_phase(ex, &mfb->task, NVN_STAGE_TASK, draw->opcode, task) ||
        !mfb_payload_phase(ex, &mfb->mesh, NVN_STAGE_MESH, draw->opcode, mesh))
        return VK_EXEC_GRAPHICS_UNAVAILABLE;
    if (!mfb->final_mode && !mfb->final_disabled) {
        uint32_t base_instance;
        if (!graphics_payload_plan(ex, &draw->state, draw->use.info, draw->opcode, draw->payload, final, &base_instance))
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
    }

    VkDeviceSize alignment = vk_ctx()->props.limits.minUniformBufferOffsetAlignment;
    if (!alignment || (alignment & (alignment - 1))) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    if (alignment < 256) alignment = 256;
    VkExecGraphicsScratch root = {.demand.alignment = alignment, .ordinal = ex->resource_op, .opcode = draw->opcode};
    VkDeviceSize offsets[3];
    for (unsigned i = 0; i < 3; ++i) {
        const VkDeviceSize bytes = mfb->spans[i].demand.bytes;
        if (bytes && (mfb->spans[i].demand.alignment != alignment || bytes > UINT64_MAX - root.demand.bytes))
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        offsets[i] = root.demand.bytes;
        root.demand.bytes += bytes;
    }
    if (root.demand.bytes && mfb->final_mode) {
        // The final pipeline consists of the generated VS and the chosen FS. Each stage can expose one C0
        // and the layout can expose one shared support block. No late shape can grow those fixed ABI spans.
        VkDeviceSize c0, support;
        if (!graphics_payload_align(VK_C0_BYTES, alignment, &c0) ||
            !graphics_payload_align(SUPPORT_BYTES, alignment, &support) || c0 > (UINT64_MAX - support) / 2)
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        mfb->late_offset = root.demand.bytes;
        mfb->late_capacity = c0 * 2 + support;
        if (mfb->late_capacity > UINT64_MAX - root.demand.bytes) return VK_EXEC_GRAPHICS_UNAVAILABLE;
        root.demand.bytes += mfb->late_capacity;
    }
    if (root.demand.bytes) {
        VkExecGraphicsResult result = mfb_claim_payload(ex, mfb, root);
        if (result != VK_EXEC_GRAPHICS_READY) return result;
        for (unsigned i = 0; i < 3; ++i)
            if (mfb->spans[i].demand.bytes) mfb_materialize_span(ex, mfb->scratch_owner, &mfb->spans[i], offsets[i]);
        mfb->task.scratch = task->demand.bytes ? task : NULL;
        mfb->mesh.scratch = mesh->demand.bytes ? mesh : NULL;
        draw->scratch = final->demand.bytes ? final : NULL;
    }
    mfb->scratch_prepared = 1;
    return VK_EXEC_GRAPHICS_READY;
}

static VkExecGraphicsResult mfb_late_scratch_ready(VkExec *ex, VkExecGraphicsDraw *draw) {
    MfbDraw *mfb = draw->fallback;
    if (!mfb->scratch_owner) return graphics_scratch_ready(ex, draw, 1);
    VkExecGraphicsScratch *span = &mfb->spans[2];
    uint32_t base_instance;
    const uint32_t allowed = (1u << NVN_STAGE_VS) | (1u << NVN_STAGE_FS) | (1u << GRAPHICS_PAYLOAD_SUPPORT);
    if (!graphics_payload_plan(ex, &draw->state, draw->use.info, draw->opcode, draw->payload, span, &base_instance) ||
        (span->demand.slots & ~allowed) || span->demand.bytes > mfb->late_capacity)
        return VK_EXEC_GRAPHICS_UNAVAILABLE;
    if (span->demand.bytes) {
        mfb_materialize_span(ex, mfb->scratch_owner, span, mfb->late_offset);
        draw->scratch = span;
    }
    return VK_EXEC_GRAPHICS_READY;
}

void vk_exec_draw_graphics_scratch_finish(VkExecGraphicsScratch **scratch) {
    VkExecGraphicsScratch *grant = *scratch;
    if (!grant) return;
    if (grant == graphics_payload_current || grant == graphics_payload_bound)
        rt_fatal("vk: finishing active graphics scratch");
    if (grant->cohort) {
        grant->cohort->exposed |= grant->exposed;
        *scratch = NULL;
        return;
    }
    if (!grant->exposed && grant->slab->chunk.used == grant->start + grant->demand.bytes) {
        UpdateSlab *slab = grant->slab;
        slab->chunk.used = grant->prior_used;
        if (grant->fresh) {
            CbRes *r = grant->owner;
            plat_mutex_lock(&spare_lock);
            UpdateSlab **at = &r->graphics_slabs;
            while (*at && *at != slab) at = &(*at)->next;
            if (!*at) rt_fatal("vk: unpublished graphics scratch lost its owning slab");
            *at = slab->next;
            if (!r->graphics_slabs) graphics_unlink_owner(r);
            plat_mutex_unlock(&spare_lock);
            slab->next = NULL;
            update_release(slab);
        }
    }
    free(grant);
    *scratch = NULL;
}

int vk_exec_draw_graphics_scratch_spare_ready(void *context) {
    const VkDrawScratchWaitContext *wait = context;
    if (!wait || !wait->bytes || wait->bytes > CHUNK_BYTES || vk_sync_stopping() || vk_device_is_lost()) return 0;
    plat_mutex_lock(&spare_lock);
    int ready = !scratch_stopped && nspare_chunk;
    plat_mutex_unlock(&spare_lock);
    return ready;
}

uint64_t vk_exec_draw_graphics_scratch_prior_useful(VkExec *ex, uint64_t bytes, const RcVmaDependency *dependency,
                                                    const RcBudgetReadiness *now) {
    if (!bytes || !dependency->selected || vk_sync_stopping() || vk_device_is_lost()) return 0;
    uint64_t done = vk_sync_fence_done(), handed = vk_sync_handed_fence(), fence = 0;
    if (handed <= done) return 0;
    unsigned checked = 0;
    plat_mutex_lock(&spare_lock);
    for (const CbRes *r = graphics_head; r && checked < 32; r = r->graphics_next, checked++) {
        if (r->fence >= ex->fence || r->fence > handed) break;
        if (r->fence > done && scratch_slabs_useful(r->graphics_slabs, bytes, dependency, now)) {
            fence = r->fence;
            break;
        }
    }
    plat_mutex_unlock(&spare_lock);
    return fence;
}

// ---- complete ordered output declarations and immutable shader inputs

static void effect_declare_host(EffectDeclaration *d, const VkMemSpan *native, uint64_t address, uint64_t size,
                                uint64_t written, uint64_t written_size, RcRegistryWriterKind kind) {
    if (!size) return;
    VkMemSpan device;
    if (!native && nvn_gpu_only(address) && vk_mem_lookup(address, size, &device)) native = &device;
    RcInterval *descriptor = NULL, *effect = NULL;
    uint32_t descriptors = native ? vk_mem_writer_intervals(native, address, size, &descriptor) :
        resource_host_current_intervals(address, size, &descriptor);
    uint32_t effects = written_size ? resource_host_interval_slice(descriptor, descriptors, written, written_size, &effect) : 0;
    if ((!descriptors || (written_size && !effects) ||
         resource_effects_add_intervals(d->commands, effect, effects, descriptor, descriptors, kind) != RC_REGISTRY_OK) &&
        resource_effects_opaque_intervals(d->commands, NULL) != RC_REGISTRY_OK)
        rc_registry_fail_closed(rc_registry_runtime());
    free(effect);
    free(descriptor);
}

static void effect_declare_storage_host(EffectDeclaration *declaration, const EffectStorageCapture *storage,
                                        uint64_t address, uint64_t size) {
    if (!storage->mapped_count) {
        effect_declare_host(declaration, &storage->span, storage->addr, storage->authority_size,
                            address, size, RC_REGISTRY_BUFFER);
        return;
    }
    RcInterval *written = NULL;
    uint32_t count = size ? resource_host_interval_slice(storage->mapped, storage->mapped_count,
                                                         address, size, &written) : 0;
    if (((size && !count) || resource_effects_add_intervals(declaration->commands, written, count,
                                                            storage->mapped, storage->mapped_count,
                                                            RC_REGISTRY_BUFFER) != RC_REGISTRY_OK) &&
        resource_effects_opaque_intervals(declaration->commands, NULL) != RC_REGISTRY_OK)
        rc_registry_fail_closed(rc_registry_runtime());
    free(written);
}

static void effect_declare_storage_output(EffectDeclaration *declaration, const EffectStorageCapture *storage,
                                          uint64_t address, uint64_t size) {
    RcSourceRange whole = {1, storage->addr, storage->authority_size};
    if (size) resource_effects_add(declaration->commands, (RcSourceRange){1, address, size}, whole, RC_REGISTRY_BUFFER);
    else resource_effects_empty(declaration->commands, whole);
    effect_declare_storage_host(declaration, storage, address, size);
}

static void effect_emit(void *context,uint64_t addr,uint64_t size,RcRegistryWriterKind kind) {
    EffectDeclaration *d=context;
    if(!size) return;
    if(size>UINT64_MAX-addr) addr=0,size=UINT64_MAX;
    if (!nvn_gpu_only(addr)) {
        RcSourceRange range = {1, addr, size};
        resource_effects_add(d->commands, range, range, kind);
    }
    effect_declare_host(d, NULL, addr, size, addr, size, kind);
}
static void effect_texture(EffectDeclaration *d,const tex_t *t) {
    if(t && !vk_texture_declare_pin_write(t,d->commands))
        effect_emit(d,(uint64_t)(uintptr_t)t->mem,t->L.size,RC_REGISTRY_IMAGE);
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
            &candidate.output,&view,&has_view,&candidate.size,NULL)>0;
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
// Effect evaluation needs stable CPU bytes, a stronger requirement than binding this GPU input.
static int effect_index_protected(const VkExecGraphicsDraw *graphics, uint64_t address, uint64_t size,
                                  RcRegistryPosition position, uint8_t *destination) {
    uint64_t first = address & ~((1ull << 21) - 1), end = address + size;
    for (uint64_t page = first; page < end; page += 1ull << 21)
        if (!mem_freeze(page)) return 0;
    uint64_t protection = mem_protection_serial();
    if (!protection) return 0;
    for (uint64_t page = first; page < end; page += 1ull << 21)
        if (!mem_frozen_stable(page)) return 0;
    VkExecHostInputRead input = {0};
    if (vk_exec_host_input_begin(graphics->index_hold, &graphics->index, address, size, position, &input) !=
        VK_EXEC_HOST_INPUT_READY) return 0;
    memcpy(destination, input.bytes, (size_t)size);
    return vk_exec_host_input_finish(&input) == VK_EXEC_HOST_INPUT_READY &&
        mem_protection_range_unchanged(address, size, protection);
}

static int effect_index_compatibility(VkExec *ex, uint64_t addr, uint64_t bytes, RcRegistryPosition read,
                                      VkDescriptorBufferInfo *descriptor, const uint8_t **captured) {
    RcSourceRange range={1,addr,bytes};
    uint64_t authority=rc_registry_authority_epoch(rc_registry_runtime());
    if(!authority || !addr || bytes>UINT64_MAX-addr || rc_registry_read_range_at(rc_registry_runtime(),range,read)!=RC_REGISTRY_OK)return 0;
    VkDescriptorBufferInfo snap;VkUsnapLease lease;const uint8_t *src=NULL;
    int snapped=vk_usnap_find_lease_at(addr,bytes,1,read,&snap,&lease),held=0;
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
    int valid=snapped?vk_usnap_lease_valid_at(&lease,read):mem_mapping_range_unchanged(addr,bytes,mapping) && mem_protection_range_unchanged(addr,bytes,protection);
    if(held)mem_read_release();
    if(!valid || authority!=rc_registry_authority_epoch(rc_registry_runtime()) ||
       rc_registry_read_range_at(rc_registry_runtime(),range,read)!=RC_REGISTRY_OK)return 0;
    *descriptor = (VkDescriptorBufferInfo){buffer, offset, bytes};
    *captured = copy;
    return 1;
}

static int effect_capture_indices(EffectDeclaration *d,VkExec *ex,const p_draw_idx *draw) {
    if(d->index_captured)return 1;
    if(draw->itype!=NVN_INDEX_TYPE_UNSIGNED_SHORT && draw->itype!=NVN_INDEX_TYPE_UNSIGNED_INT)return 0;
    uint32_t width=1u<<draw->itype;
    if(draw->count<=0 || (uint64_t)draw->count>CHUNK_BYTES/width)return 0;
    uint64_t bytes=(uint64_t)draw->count*width,addr=draw->ibuf;
    RcRegistryPosition read={d->position.scene,d->position.ordinal-1};
    if (!addr || bytes > UINT64_MAX - addr) return 0;
    const VkExecGraphicsDraw *graphics = graphics_current;
    int exact = graphics && !graphics->compatibility && graphics->exact_index;
    RcInterval *intervals = NULL;
    uint32_t count = 0;
    uint8_t *owned = NULL;
    const uint8_t *copy;
    VkDescriptorBufferInfo descriptor;
    if (exact) {
        if (!graphics->index_hold || !vk_mem_span_input_cpu_visible(graphics->index_hold) ||
            rc_registry_position_compare(graphics->read_position, read)) return 0;
        count = vk_mem_span_input_intervals(graphics->index_hold, addr, bytes, &intervals);
        owned = count ? malloc((size_t)bytes) : NULL;
        if (!owned || !effect_index_protected(graphics, addr, bytes, read, owned)) {
            free(intervals);
            free(owned);
            return 0;
        }
        copy = owned;
    } else if (!effect_index_compatibility(ex, addr, bytes, read, &descriptor, &copy)) {
        return 0;
    }
    uint32_t lo=UINT32_MAX,hi=0;int found=0;
    uint32_t restart=width==2?UINT16_MAX:UINT32_MAX;
    int restart_enabled=restart_for(ex,draw->prim,draw->itype);
    for(int i=0;i<draw->count;i++) {
        uint32_t v=0;memcpy(&v,copy+(size_t)i*width,width);
        if(restart_enabled && v==restart)continue;
        int64_t vertex=(int64_t)v+draw->base_vertex;
        if (vertex < 0 || vertex > UINT32_MAX) {
            found = 0;
            break;
        }
        if((uint32_t)vertex<lo)lo=(uint32_t)vertex;if((uint32_t)vertex>hi)hi=(uint32_t)vertex;found=1;
    }
    if (!found) {
        free(intervals);
        free(owned);
        return 0;
    }
    if (exact) {
        VkBuffer buffer;
        VkDeviceSize offset;
        memcpy(scratch(ex, bytes, &buffer, &offset), copy, (size_t)bytes);
        free(owned);
        descriptor = (VkDescriptorBufferInfo){buffer, offset, bytes};
    }
    d->indices = descriptor;
    d->index_mapping = intervals;
    d->index_extents = count;
    d->vertex_lo = lo;
    d->vertex_hi = hi;
    d->index_captured = 1;
    d->index_addr = addr;
    return 1;
}
// Capture only direct image dependencies of specialization, plus the stage's writable images. The selected image
// and registration view survive slot replacement; no Vulkan view is selected until final shader reflection agrees.
static void effect_images_truncate(EffectDeclaration *d,uint32_t first) {
    while (d->image_count > first) {
        EffectImageCapture *image = &d->images[--d->image_count];
        if (image->pinned.pin) vk_texture_pinned_write_release(&image->pinned);
        vk_texture_present_release(image->read_hold);
        if (image->owns_write && d->write_plan.count) {
            VkTextureWriteTarget *target = d->write_plan.targets[--d->write_plan.count];
            if (target != image->write_target) rt_fatal("vk: storage preparation owner order changed");
            vk_texture_write_target_cancel(target);
        }
    }
}

static void effect_write_plan_add(VkTextureWritePlan *plan, VkTextureWriteTarget *target) {
    void *targets = realloc(plan->targets, (size_t)(plan->count + 1) * sizeof *plan->targets);
    if (!targets) rt_fatal("vk: storage image owner allocation failed");
    plan->targets = targets;
    plan->targets[plan->count++] = target;
}

static int effect_stage_image_inputs(EffectDeclaration *d,VkExec *ex,int st,const GfxShader *shader,
                                     uint32_t queried,GfxShaderAnswers *answers,int ordered) {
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
    if(!ordered && queried && !find_stage(ex->dc,ex->prog,st,&ctl,&code,&length))return -2;
    ResourceImageScope preparation __attribute__((cleanup(resource_image_scope_end)))={0};
    if(!ordered)resource_image_scope_begin(&preparation,ex->fence);
    vk_texture_lock();
    if(!ordered && queried && !answers_for(ex,st,ctl,queried,answers)){vk_texture_unlock();return -1;}
    // Writable peers establish their final backing before readonly views of the same image are captured.
    for(int pass=0;pass<2;pass++)for(int i=0;i<ni;i++) {
        const GfxShaderRes *r=&images[i];int written=!!(r->flags&4);
        if(written!=(pass==0))continue;
        uint32_t count=r->count?r->count:1;
        for(uint32_t k=0;k<count;k++) {
            int slot=r->slot+(int)k;
            int dependency=slot>=0 && slot<32 && (queried&(1u<<slot));
            if(!written && !dependency && !d->write_plan.count)continue;
            if((r->type&0xff)==2){vk_texture_unlock();return -2;}
            uint64_t handle=slot>=0 && slot<32?ex->img[st][slot]:0;
            void *memory=realloc(d->images,(size_t)(d->image_count+1)*sizeof *d->images);
            if(!memory)rt_fatal("resource effects: image capture allocation failed");
            d->images=memory;EffectImageCapture *c=&d->images[d->image_count++];
            *c=(EffectImageCapture){.resource=r,.handle=handle,.stage=st,.slot=slot,.written=written};
            int result=0;
            if(ordered) {
                if (r->pool || !handle) { vk_texture_unlock(); return -2; }
                int logical = NVN_HANDLE_TEX(handle);
                VkTextureStorageResult projection = vk_texture_effect_ordered_image(logical, written, &d->write_plan,
                    &c->image, &c->view, &c->has_view, &c->size, &c->pinned, &c->write_target);
                if (projection == VK_TEXTURE_STORAGE_GONE) { vk_texture_unlock(); return -2; }
                if (projection == VK_TEXTURE_STORAGE_NEW_TARGET) {
                    c->owns_write = 1;
                    effect_write_plan_add(&d->write_plan, c->write_target);
                }
                result=1;
            } else if(handle) {
                result=written?vk_texture_effect_image(NVN_HANDLE_TEX(handle),r->exact,&c->image,&c->view,
                                                       &c->has_view,&c->size,&c->pinned)
                              :vk_texture_effect_sample(NVN_HANDLE_TEX(handle),r->exact,&c->image,&c->view,
                                                        &c->has_view,&c->size);
            }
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
static int effect_stage_image_match(EffectDeclaration *d,int st,const GfxShader *shader,uint32_t first,uint32_t queried) {
    const GfxShaderRes *images;int ni=gfx_shader_resources(shader,GFX_RES_IMG,&images);
    for(uint32_t i=first;i<d->image_count;i++)d->images[i].resource=NULL;
    for(int i=0;i<ni;i++) {
        const GfxShaderRes *r=&images[i];uint32_t n=r->count?r->count:1;
        for(uint32_t k=0;k<n;k++) {
            int slot=r->slot+(int)k,written=!!(r->flags&4);
            if(!written && !d->write_plan.count && !(slot>=0 && slot<32 && (queried&(1u<<slot))))continue;
            EffectImageCapture *found=NULL;
            for(uint32_t j=first;j<d->image_count;j++)if(!d->images[j].resource && d->images[j].stage==st &&
                d->images[j].slot==slot && d->images[j].written==written){found=&d->images[j];break;}
            if(!found || (r->type&0xff)==2 || (r->exact && found->image.skip))return 0;
            found->resource=r;
        }
    }
    // A changed output set is never accepted using a subset of the initial reflection.
    for(uint32_t i=first;i<d->image_count;i++)if(!d->images[i].resource)return 0;
    return 1;
}

static int effect_stage_image_views(EffectDeclaration *d,VkExec *ex,uint32_t first,int ordered) {
    if(first==d->image_count)return 1;
    vk_texture_lock();
    for(uint32_t i=first;i<d->image_count;i++) {
        EffectImageCapture *c=&d->images[i];const GfxShaderRes *r=c->resource;
        VkTexImage image=c->image;
        if (c->write_target) {
            image.image = vk_texture_write_target_prepared_image(c->write_target);
            c->image = image;
        } else if(c->pinned.pin) {
            if(!vk_texture_pinned_write_matches_locked(&c->pinned,image.image))
                rt_fatal("vk: captured storage image lost its native owner");
        } else if(image.image && !vk_texture_image_live_locked(&image))image.gone=1;
        VkImageView view = image.image ? get_view(ex, &image, &c->view, c->has_view, r->type, !c->sampled)
                                        : VK_NULL_HANDLE;
        if(!view) {
            if(ordered)rt_fatal("vk: could not create view for prepared storage image");
            if(c->pinned.pin)vk_texture_pinned_write_release(&c->pinned);
            c->image.image = VK_NULL_HANDLE;
            fixed_require();
            view = storage_dummy(dummy_index(res_view_type(r->type), (r->type & 0x200) != 0), r->format);
            if (!view) {
                // Compatibility still has to select its actual pipeline and prepare its descriptor fallback.
                vk_texture_unlock();
                return 0;
            }
        }
        if (c->write_target) vk_texture_write_target_viewed(c->write_target);
        VkSampler sampler = VK_NULL_HANDLE;
        if (c->sampled && !r->separate) {
            sampler = vk_sampler_by_id_locked((int)(c->handle >> 20 & 0xfff));
            if (!sampler) sampler = Z.samp;
        }
        c->descriptor=(VkDescriptorImageInfo){.sampler=sampler,.imageView=view,.imageLayout=VK_IMAGE_LAYOUT_GENERAL};
    }
    vk_texture_unlock();
    return 1;
}
static void effect_stage_publish(EffectDeclaration *,VkExec *,int,uint32_t,const void *,const GfxShader *,uint32_t);

static int effect_storage_phase_owns_stage(const EffectDeclaration *d, int stage) {
    if (!d->storage_phase) return 0;
    const VkExecDispatchImages *bindings = &d->storage_phase->bindings;
    for (uint32_t i = 0; i < bindings->count; ++i)
        if (bindings->images[i].stage == stage) return 1;
    return 0;
}

static void effect_stage(EffectDeclaration *d,VkExec *ex,int st,uint32_t op,const void *payload) {
    uint32_t first_image=d->image_count;int attempt=0,present,pending;
    const VkExecGraphicsDraw *selected = graphics_current && !graphics_current->compatibility ? graphics_current : NULL;
    const GfxShader *shader;
retry:
    present=pending=0;
    if (selected) {
        shader = st == NVN_STAGE_FS ? selected->state.fs : st == NVN_STAGE_TASK ? selected->state.ts : selected->state.vs;
        present = shader != NULL;
    } else shader=shader_for(ex,st,&present,&pending,0);
    if(!present) return;
    if(!shader || pending) {
        if(pending)effect_stats.shader_pending++;
        else if(vk_texture_deferred())effect_stats.shader_answers_deferred++;
        else effect_stats.shader_failed++;
        effect_stats.shader_unknown++;d->gpa_unknown=1;
        effect_emit(d,0,UINT64_MAX,RC_REGISTRY_BUFFER);effect_emit(d,0,UINT64_MAX,RC_REGISTRY_IMAGE);return;
    }
    uint32_t queried_tex,queried_img;
    gfx_shader_slot_dependencies(shader,&queried_tex,&queried_img);
    // Dynamic sampled-type, bindless and transformed clone paths retain ordinary replay until their exact
    // substitution identities participate. The installed corpus's dependencies are direct storage-image formats.
    if(queried_tex || (vk_ctx()->mesh_fallback && (st==NVN_STAGE_TASK || st==NVN_STAGE_MESH)))goto compatibility;
    uint32_t write_class=gfx_shader_guest_writes(shader);
    if((write_class&RC_EFFECT_WRITES_UNKNOWN) || !gfx_shader_write_inventory_complete(shader))goto compatibility;
    if ((write_class || queried_img) && !effect_storage_phase_owns_stage(d, st)) {
        GfxShaderAnswers actual_answers={0};
        int prepared=effect_stage_image_inputs(d,ex,st,shader,queried_img,&actual_answers,0);
        if(prepared!=1) {
            if(prepared==-1 && attempt++==0){effect_images_truncate(d,first_image);vk_texture_deferred_take();vk_exec_turn();goto retry;}
            goto compatibility;
        }
        if(queried_img && !selected) {
            // Never compile under the texture lock. These answers belong to the captured images/views, not to a
            // mutable registration which the recording worker could see later.
            shader=shader_for_resolve_answers(ex,st,&present,&pending,0,&actual_answers);
            if(!shader || pending)goto compatibility;
            uint32_t next_tex,next_img;gfx_shader_slot_dependencies(shader,&next_tex,&next_img);
            if(next_tex || next_img!=queried_img) {
                if(attempt++==0){effect_images_truncate(d,first_image);vk_texture_deferred_take();vk_exec_turn();goto retry;}
                goto compatibility;
            }
            const GfxShaderRes *textures;int nt=gfx_shader_resources(shader,GFX_RES_TEX,&textures);
            for(int i=0;i<nt;i++)if(textures[i].pool)goto compatibility;
        }
        // Exact graphics reflection is already selected. An incompatible image capture can keep conservative
        // authority here, but it cannot substitute a new shader variant after the pipeline is Ready.
        if(!effect_stage_image_match(d,st,shader,first_image,queried_img))goto compatibility;
        if (!effect_stage_image_views(d,ex,first_image,0)) goto compatibility;
    }
    write_class=gfx_shader_guest_writes(shader);
    if((write_class&RC_EFFECT_WRITES_UNKNOWN) || !gfx_shader_write_inventory_complete(shader))goto compatibility;
    effect_stage_publish(d,ex,st,op,payload,shader,first_image);
    return;
compatibility:
    effect_images_truncate(d,first_image);d->shader[st]=NULL;
    resource_effects_opaque(d->commands);d->gpa_unknown=1;effect_stats.opaque_stages++;
}

static void effect_stage_publish(EffectDeclaration *d,VkExec *ex,int st,uint32_t op,const void *payload,
                                 const GfxShader *shader,uint32_t first_image) {
    uint32_t write_class=gfx_shader_guest_writes(shader);
    effect_stats.shader_known++;d->shader[st]=shader;
    for(uint32_t i=first_image;i<d->image_count;i++) {
        EffectImageCapture *c=&d->images[i];
        if(!c->written || !c->image.image)continue;
        if (c->write_target) {
            if (c->owns_write) vk_texture_write_target_declare(c->write_target, d->commands);
        } else if(c->pinned.pin) {
            if(!vk_texture_declare_pin_write(c->pinned.pin,d->commands))
                rt_fatal("resource effects: captured storage writer lost its pin");
        } else effect_emit(d,c->image.addr,c->size,RC_REGISTRY_IMAGE);
    }
    if (!write_class) effect_stats.readonly_stages++;
    const GfxShaderRes *rs;
    int nr = gfx_shader_resources(shader, GFX_RES_SSBO, &rs);
    int writes = 0, gpa = 0, fixed_reads = 0;
    for (int i = 0; i < nr; i++) {
        if ((rs[i].flags & 1) && write_class) {
            writes++;
            gpa |= rs[i].cbuf_slot == VK_GPA_CB_SLOT;
        } else if (!(rs[i].flags & 1) && d->native_bindings && effect_storage_fixed(ex, st, &rs[i])) {
            fixed_reads++;
        }
    }
    uint32_t pointer_targets = 0;
    for (uint32_t i = 0; i < d->pointer_count; i++)
        pointer_targets += d->pointer_sources[i].stage == st && d->pointer_sources[i].output.native != NULL;
    if (!writes && !fixed_reads && !pointer_targets) return;
    EffectInputCapture *c=calloc(1,sizeof *c);
    if(!c) rt_fatal("resource effects: input capture allocation failed");
    *c=(EffectInputCapture){.ex=ex,.shader=shader,.stage=st,.native_bindings=d->native_bindings,
        .buffer_scratch=d->buffer_scratch,
        .pointer_sources=d->pointer_sources,.pointer_count=d->pointer_count,
        .read_position={d->position.scene,d->position.ordinal-1}};
    d->capture[st]=c;
    for (uint32_t i = 0; i < d->pointer_count; i++) {
        DeviceStoragePointer *pointer = &d->pointer_sources[i];
        if (pointer->stage != st || !pointer->output.native) continue;
        if (!d->pointer_sources_borrowed) {
            if (!effect_storage_move(c, &pointer->output))
                rt_fatal("resource effects: cannot adopt the selected pointer-table output");
        } else {
            EffectStorageCapture output = pointer->output;
            output.mapped = malloc((size_t)output.mapped_count * sizeof *output.mapped);
            if (!output.mapped) rt_fatal("resource effects: cannot retain selected graphics pointer coverage");
            memcpy(output.mapped, pointer->output.mapped, (size_t)output.mapped_count * sizeof *output.mapped);
            output.native = vk_mem_span_capture_retain(output.native);
            if (!effect_storage_move(c, &output))
                rt_fatal("resource effects: cannot retain the selected graphics pointer output");
        }
    }
    if (fixed_reads) {
        for (int i = 0; i < nr; i++)
            if (!(rs[i].flags & 1) && !effect_storage_find(c, rs[i].set, rs[i].binding))
                effect_storage_native(c, &rs[i]);
    }
    if (!writes) return;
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
    int unknown_envelope = 0;
    for (size_t i = 0; i < n; i++) {
        if (ranges[i].kind != RC_EFFECT_SSBO_WHOLE) continue;
        const EffectStorageCapture *storage = effect_storage_find(c, ranges[i].set, ranges[i].binding);
        unknown_envelope |= !storage || !storage->mapped_count;
    }
    int complete=bindings_known && result==RC_EFFECT_COMPLETE && effect_output_ranges_valid(c,ranges,n);
    if(complete) {
        effect_stats.effect_complete++;c->narrowed=1;
        if(c->c0_ready) {
            if (!c->uniform[0].buffer) {
                VkBuffer buffer;VkDeviceSize offset;
                memcpy(scratch(ex,VK_C0_BYTES,&buffer,&offset),c->c0,VK_C0_BYTES);
                c->uniform[0]=(VkDescriptorBufferInfo){buffer,offset,VK_C0_BYTES};
            } else if (!c->buffer_scratch) {
                graphics_payload_current->exposed = 1;
            }
        }
        for(uint32_t i=0;i<c->storage_count;i++) if(c->storage[i].written) {
            EffectStorageCapture *v = &c->storage[i];
            effect_declare_storage_output(d, v, 0, 0);
        }
        for(size_t i=0;i<n;i++) {
            RcEffectRange *r=&ranges[i];
            if(r->kind==RC_EFFECT_GPA)effect_gpa_append(d,r->begin,r->size);
            else {
                EffectStorageCapture *v=effect_storage_find(c,r->set,r->binding);
                effect_declare_storage_output(d, v, v->addr + r->begin, r->size);
            }
        }
        if(gpa)d->gpa_declared=1,effect_stats.gpa_known++;
    } else {
        // Unknown descriptor offsets without a proven robustness envelope cannot be discharged by the normal
        // descriptor-sized completion range. Keep the existing emitted-command opaque obligation instead.
        if (unknown_envelope) { resource_effects_opaque(d->commands); effect_stats.opaque_stages++; }
        effect_stats.effect_unknown++;if(!bindings_known)effect_stats.input_refused++;
        if(gpa)d->gpa_unknown=1,effect_stats.gpa_unknown++;
        for(int i=0;i<nr;i++) if((rs[i].flags&1) && rs[i].cbuf_slot!=VK_GPA_CB_SLOT &&
            !(rs[i].cbuf_slot>=MESHFB_CB_TASK && rs[i].cbuf_slot<=MESHFB_CB_LIST)) {
            EffectStorageCapture *v=effect_storage_find(c,rs[i].set,rs[i].binding);
            if (v && v->mapped_count) {
                // Robust storage bounds were captured with this exact descriptor. Enumerate that envelope
                // even when shader evaluation couldn't distinguish a smaller output footprint.
                effect_declare_storage_output(d, v, v->addr, v->authority_size);
            } else if(v && !rs[i].ptr && !ubo_ptr_res(&rs[i]))effect_emit(d,v->addr,v->size,RC_REGISTRY_BUFFER);
            else effect_emit(d,0,UINT64_MAX,RC_REGISTRY_BUFFER);
        }
    }
}
static int effect_command_input_clear(EffectDeclaration *d,uint64_t addr,uint64_t size) {
    if(!resource_effects_read_allowed(d->commands,addr,size) || d->gpa_unknown)return 0;
    for(uint32_t i=0;i<d->gpa_count;i++)
        if(addr<d->gpa_effects[i].addr+d->gpa_effects[i].size && d->gpa_effects[i].addr<addr+size)return 0;
    return 1;
}
static int effect_command_images_compatible(const EffectDeclaration *d) {
    for(uint32_t i=0;i<d->image_count;i++) {
        const EffectImageCapture *read=&d->images[i];
        if(read->written || !read->image.image || !read->size)continue;
        for(uint32_t j=0;j<d->image_count;j++) {
            const EffectImageCapture *write=&d->images[j];
            if(!write->written || !write->image.image || !write->size || read->image.image==write->image.image)continue;
            if(read->size<=UINT64_MAX-read->image.addr && write->size<=UINT64_MAX-write->image.addr &&
               (read->image.addr>=write->image.addr+write->size || write->image.addr>=read->image.addr+read->size))continue;
            return 0;
        }
    }
    return 1;
}

static void effect_validate_command_images(EffectDeclaration *d) {
    if(effect_command_images_compatible(d))return;
    // A later stage detached a writable alias after an earlier stage captured its readonly peer. Replay's
    // whole-pipeline writable-first preparation must select these together.
    for (int st = 0; st < 8; st++) {
        d->shader[st] = NULL;
        if (d->capture[st]) d->capture[st]->narrowed = d->capture[st]->native_bindings = 0;
    }
    effect_images_truncate(d,0);d->gpa_unknown=1;resource_effects_opaque(d->commands);effect_stats.revoked_inputs++;
}
static int effect_captured_mapping_clear(const EffectDeclaration *declaration, const RcInterval *mapped,
                                         uint32_t count, uint64_t size) {
    for (uint32_t i = 0; i < count && size; i++) {
        RcSourceRange range = mapped[i].range;
        if (range.size > size) range.size = size;
        if (!resource_effects_read_allowed_range(declaration->commands, range)) return 0;
        size -= range.size;
    }
    return !count || !size;
}

static void effect_validate_command_inputs(EffectDeclaration *d) {
    int compatible=1;
    for(int st=0;st<8;st++) {
        EffectInputCapture *c=d->capture[st];if(!c || !c->narrowed)continue;
        for(uint32_t i=0;i<c->storage_count;i++) {
            EffectStorageCapture *v=&c->storage[i];
            if (!v->immutable) continue;
            if (!effect_command_input_clear(d,v->addr,v->descriptor.range)) compatible = 0;
            if (!effect_captured_mapping_clear(d, v->mapped, v->mapped_count, v->descriptor.range)) compatible = 0;
        }
    }
    if (d->index_captured && (!effect_command_input_clear(d, d->index_addr, d->indices.range) ||
        !effect_captured_mapping_clear(d, d->index_mapping, d->index_extents, d->indices.range))) compatible = 0;
    if(compatible)return;
    effect_stats.revoked_inputs++;
    // Every stage shares one command memory model. A later-declared stage can alias another stage's captured input;
    // revoke all substitutions together and restore conservative output authority before sealing this command.
    for(int st=0;st<8;st++)if(d->capture[st])d->capture[st]->narrowed=0;
    effect_emit(d,0,UINT64_MAX,RC_REGISTRY_BUFFER);
    if(d->gpa_declared || d->gpa_count)d->gpa_unknown=1;
}

static int effect_ordered_image_supported(const EffectImageCapture *capture) {
    const VkTexImage *image=&capture->image;
    const view_t *view=&capture->view;
    VkImageViewType type=res_view_type(capture->resource->type);
    if((!capture->pinned.pin && !capture->write_target) || image->type!=VK_IMAGE_TYPE_2D || image->samples!=1 || image->skip || image->block_views ||
       !(image->usage&VK_IMAGE_USAGE_STORAGE_BIT) || (capture->resource->type&0x200) ||
       (type!=VK_IMAGE_VIEW_TYPE_2D && type!=VK_IMAGE_VIEW_TYPE_2D_ARRAY) || !image->levels || !image->layers)
        return 0;
    if(!capture->has_view)return 1;
    if((view->set_levels && view->base_level>=image->levels) || (view->set_layers && view->min_layer>=image->layers))
        return 0;
    VkFormat format;
    return !view->set_format || !int_view_format(view->format,&format) || format==image->format;
}

// Direct storage views of one registration share their first-write target. Distinct native owners must
// be independent in guest and mapped space.
static int effect_first_write_compatible(const EffectDeclaration *selection, const GfxShader *shader) {
    const VkTextureWritePlan *plan = &selection->write_plan;
    if (!plan->count) return 1;
    if (shader_skipped(shader) || !vk_texture_write_plan_independent(plan)) return 0;
    for (uint32_t i = 0; i < selection->image_count; i++) {
        const EffectImageCapture *image = &selection->images[i];
        if (!image->write_target && !vk_texture_write_plan_disjoint_pin(plan, &image->pinned)) return 0;
    }
    return 1;
}

static int effect_first_write_samples(EffectDeclaration *d, VkExec *ex, const GfxShader *shader) {
    if (!d->write_plan.count) return 1;
    const GfxShaderRes *resources;
    int count = gfx_shader_resources(shader, GFX_RES_TEX, &resources);
    if (!count) return 1;
    if (ex->tonemap_extent.width || vk_dlaa_swap_img) return 0;
    const int stage = NVN_STAGE_CS;
    for (int i = 0; i < count; i++) {
        const GfxShaderRes *r = &resources[i];
        VkImageViewType type = res_view_type(r->type);
        if (r->pool || (r->type & 0x600) || (type != VK_IMAGE_VIEW_TYPE_2D && type != VK_IMAGE_VIEW_TYPE_2D_ARRAY))
            return 0;
        uint32_t n = r->count ? r->count : 1;
        for (uint32_t j = 0; j < n; j++) {
            int64_t slot = (int64_t)r->slot + j;
            if (slot < 0 || slot >= 128) return 0;
            uint64_t handle = ex->tex[stage][slot];
            if (!handle) continue;
            void *memory = realloc(d->images, (size_t)(d->image_count + 1) * sizeof *d->images);
            if (!memory) rt_fatal("vk: sampled peer capture allocation failed");
            d->images = memory;
            EffectImageCapture *image = &d->images[d->image_count++];
            *image = (EffectImageCapture){.resource=r,.handle=handle,.stage=stage,.slot=(int)slot,.sampled=1};
            if (!vk_texture_effect_ordered_sample(NVN_HANDLE_TEX(handle), &d->write_plan, &image->image, &image->view,
                    &image->has_view, &image->write_target, &image->read_hold) ||
                image->image.type != VK_IMAGE_TYPE_2D || image->image.samples != 1 || image->image.skip ||
                image->image.aspect != VK_IMAGE_ASPECT_COLOR_BIT || image->image.block_views ||
                !(image->image.usage & VK_IMAGE_USAGE_SAMPLED_BIT)) return 0;
        }
    }
    return 1;
}

VkExecDispatchEffectResult vk_exec_dispatch_effect_prepare(VkExec *ex,uint32_t opcode,const void *payload,
                                                          const GfxShader **selected,VkExecDispatchImages **out) {
    (void)opcode;(void)payload;
    *out=NULL;*selected=NULL;
    if(vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed())return VK_EXEC_DISPATCH_EFFECT_STOPPED;
    const int stage=NVN_STAGE_CS;
    const uint8_t *ctl,*code;
    uint32_t length;
    if(!find_stage(ex->dc,ex->prog,stage,&ctl,&code,&length))return VK_EXEC_DISPATCH_EFFECT_COMPAT;
    GfxShaderAnswers answers={0};
    shader_answer_local(ctl,&answers);
    uint32_t mask=slot_mask_of(ex->dc,ex->prog->serial,stage);
    int resolved=1;
    if(mask)vk_texture_lock();
    for(uint32_t m=mask;m && resolved;m&=m-1) {
        int slot=__builtin_ctz(m);
        uint8_t format;
        resolved=answer_of_handle(ex->tex[stage][slot],0,&answers.tex_type[slot],&format,1) &&
                 answer_of_handle(ex->img[stage][slot],1,&answers.img_type[slot],&answers.img_format[slot],1);
    }
    if(mask)vk_texture_unlock();
    if(!resolved)return VK_EXEC_DISPATCH_EFFECT_COMPAT;

    EffectDeclaration selection={0};
    int present;
    const GfxShader *shader=shader_for_resolve_answers(ex,stage,&present,NULL,0,&answers);
    uint32_t queried_tex,queried_img;
    if(!shader || (gfx_shader_guest_writes(shader)&RC_EFFECT_WRITES_UNKNOWN) || !gfx_shader_write_inventory_complete(shader))
        goto compatibility;
    gfx_shader_slot_dependencies(shader,&queried_tex,&queried_img);
    if(queried_tex)goto compatibility;
    if((queried_img || gfx_shader_guest_writes(shader)) &&
       effect_stage_image_inputs(&selection,ex,stage,shader,queried_img,&answers,1)!=1)goto compatibility;
    if(queried_img) {
        // Only the retained image and view answer each queried storage slot for the final shader variant.
        shader=shader_for_resolve_answers(ex,stage,&present,NULL,0,&answers);
        if(!shader || (gfx_shader_guest_writes(shader)&RC_EFFECT_WRITES_UNKNOWN) || !gfx_shader_write_inventory_complete(shader))
            goto compatibility;
        uint32_t next_tex,next_img;
        gfx_shader_slot_dependencies(shader,&next_tex,&next_img);
        if(next_tex || next_img!=queried_img)goto compatibility;
        const GfxShaderRes *textures;
        int count=gfx_shader_resources(shader,GFX_RES_TEX,&textures);
        for(int i=0;i<count;i++)if(textures[i].pool)goto compatibility;
    }
    if(!effect_stage_image_match(&selection,stage,shader,0,queried_img) || !effect_command_images_compatible(&selection) ||
       !effect_first_write_compatible(&selection,shader))
        goto compatibility;
    for(uint32_t i=0;i<selection.image_count;i++)
        if(!effect_ordered_image_supported(&selection.images[i]))goto compatibility;
    if (!effect_first_write_samples(&selection,ex,shader)) goto compatibility;
    if(vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed())goto compatibility;
    VkExecDispatchImages *receipt=malloc(sizeof *receipt);
    if(!receipt)rt_fatal("resource effects: dispatch image receipt allocation failed");
    *receipt=(VkExecDispatchImages){selection.images,selection.image_count,selection.write_plan};
    *out=receipt;*selected=shader;
    return VK_EXEC_DISPATCH_EFFECT_READY;

compatibility:
    effect_images_truncate(&selection,0);
    free(selection.write_plan.targets);
    free(selection.images);
    return vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed() ?
        VK_EXEC_DISPATCH_EFFECT_STOPPED : VK_EXEC_DISPATCH_EFFECT_COMPAT;
}

void vk_exec_dispatch_effect_cancel(VkExecDispatchImages **out) {
    VkExecDispatchImages *receipt=*out;
    if(!receipt)return;
    *out=NULL;
    for (uint32_t i = 0; i < receipt->write_plan.count; i++) vk_texture_write_target_cancel(receipt->write_plan.targets[i]);
    free(receipt->write_plan.targets);
    for (uint32_t i = 0; i < receipt->count; i++) {
        vk_texture_pinned_write_release(&receipt->images[i].pinned);
        vk_texture_present_release(receipt->images[i].read_hold);
    }
    free(receipt->images);
    device_storage_pointers_free(receipt->pointer_sources, receipt->pointer_count);
    free(receipt);
}

static int storage_phase_position_current(const VkExec *ex, const VkExecStoragePhase *owner) {
    return ex->prog == owner->program && ex->prog && ex->prog->serial == owner->program_serial &&
        ex->tex_pool == owner->texture_pool && ex->tex_serial == owner->tex_serial &&
        owner->registration == vk_texture_registration_publication() &&
        !rc_registry_position_compare(vk_exec_resource_position(), owner->read);
}

static int storage_phase_writes(const VkPipeInfo *info) {
    for (uint32_t i = 0; info && i < info->n_bindings; ++i) {
        const VkPipeBinding *binding = &info->bindings[i];
        if (binding->kind == GFX_RES_IMG && binding->res->flags & 4) return 1;
    }
    return 0;
}

static int storage_phase_binding(EffectDeclaration *selection, VkExec *ex, const VkPipeBinding *binding,
                                 int override, int writes, uint32_t phase_first) {
    const int sampled = binding->kind == GFX_RES_TEX;
    const GfxShaderRes *r = binding->res;
    if (!sampled && binding->kind != GFX_RES_IMG) return 1;
    const int written = !sampled && !!(r->flags & 4);
    if (writes != written) return 1;
    if (r->pool || (sampled && (r->type & 0x600)) ||
        (sampled && binding->type != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE &&
                    binding->type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) ||
        (!sampled && binding->type != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)) return 0;
    const int stage = override ? override : nvn_stage_of(binding->stage);
    const uint32_t count = binding->count ? binding->count : 1;
    for (uint32_t i = 0; i < count; ++i) {
        const int64_t slot = (int64_t)r->slot + i;
        if (slot < 0 || slot >= (sampled ? 128 : 32)) return 0;
        const uint64_t handle = sampled ? ex->tex[stage][slot] : ex->img[stage][slot];
        if (!handle) continue;
        uint32_t first = phase_first;
        while (first < selection->image_count &&
               (selection->images[first].resource != r || selection->images[first].handle != handle)) ++first;
        if (first < selection->image_count) continue;
        if (selection->image_count - phase_first == MAX_DESC) return 0;
        void *memory = realloc(selection->images, (size_t)(selection->image_count + 1) * sizeof *selection->images);
        if (!memory) rt_fatal("vk: storage phase binding allocation failed");
        selection->images = memory;
        EffectImageCapture *capture = &selection->images[selection->image_count++];
        *capture = (EffectImageCapture){.resource = r, .stage = stage, .slot = (int)slot, .handle = handle,
                                       .sampled = sampled, .written = written};
        int logical = NVN_HANDLE_TEX(handle);
        if (sampled) {
            if (!vk_texture_effect_ordered_sample(logical, &selection->write_plan, &capture->image, &capture->view,
                    &capture->has_view, &capture->write_target, &capture->read_hold) ||
                capture->image.type != VK_IMAGE_TYPE_2D || capture->image.samples != 1 || capture->image.skip ||
                capture->image.aspect != VK_IMAGE_ASPECT_COLOR_BIT || capture->image.block_views ||
                !(capture->image.usage & VK_IMAGE_USAGE_SAMPLED_BIT)) return 0;
        } else {
            VkTextureStorageResult result = vk_texture_effect_ordered_image(logical, written, &selection->write_plan,
                &capture->image, &capture->view, &capture->has_view, &capture->size, &capture->pinned,
                &capture->write_target);
            if (result == VK_TEXTURE_STORAGE_NEW_TARGET) {
                capture->owns_write = 1;
                effect_write_plan_add(&selection->write_plan, capture->write_target);
            }
            if (result == VK_TEXTURE_STORAGE_GONE || !effect_ordered_image_supported(capture)) return 0;
        }
    }
    return 1;
}

static int storage_phase_views(EffectDeclaration *selection, VkExec *ex) {
    for (uint32_t i = 0; i < selection->image_count; ++i) {
        EffectImageCapture *capture = &selection->images[i];
        if (capture->write_target)
            capture->image.image = vk_texture_write_target_prepared_image(capture->write_target);
        ViewKey key;
        if (!capture->image.image || !texture_view_key(&capture->image, &capture->view, capture->has_view,
                capture->resource->type, !capture->sampled, &key)) return 0;
    }
    return effect_stage_image_views(selection, ex, 0, 1);
}


static int storage_phase_attachment_conflicts(VkExec *ex, const EffectDeclaration *selection) {
    const tex_t *targets[] = {ex->rt.depth, ex->rt.color[0], ex->rt.color[1], ex->rt.color[2], ex->rt.color[3],
        ex->rt.color[4], ex->rt.color[5], ex->rt.color[6], ex->rt.color[7]};
    for (unsigned t = 0; t < sizeof targets / sizeof *targets; ++t) {
        const tex_t *target = targets[t];
        if (!target || (t && t > (unsigned)ex->rt.n) || !target->mem) continue;
        const RcSourceRange render = {RC_GUEST_COMPATIBILITY_BACKING, (uint64_t)(uintptr_t)target->mem, target->L.size};
        for (uint32_t i = 0; i < selection->image_count; ++i) {
            const EffectImageCapture *capture = &selection->images[i];
            if (!capture->written) continue;
            const RcSourceRange storage = {RC_GUEST_COMPATIBILITY_BACKING, capture->image.addr, capture->size};
            if (!rc_range_valid(render) || !rc_range_valid(storage) || rc_range_overlap(render, storage)) return 1;
            if (nvn_gpu_only(render.offset)) continue;
            MemBackingCapture *render_backing = NULL, *storage_backing = NULL;
            mem_backing_capture(render.offset, render.size, &render_backing);
            mem_backing_capture(storage.offset, storage.size, &storage_backing);
            uint32_t rn = 0, sn = 0;
            const RcInterval *r = mem_backing_intervals(render_backing, &rn);
            const RcInterval *s = mem_backing_intervals(storage_backing, &sn);
            int conflict = !rn || !sn;
            for (uint32_t a = 0; !conflict && a < rn; ++a)
                for (uint32_t b = 0; b < sn; ++b) if (rc_range_overlap(r[a].range, s[b].range)) {
                    conflict = 1;
                    break;
                }
            mem_backing_release(&storage_backing);
            mem_backing_release(&render_backing);
            if (conflict) return 1;
        }
    }
    return 0;
}

VkExecGraphicsResult vk_exec_storage_phase_prepare(VkExec *ex, uint32_t opcode, const VkExecStoragePhaseInput *inputs,
    uint32_t phases, int ordered, VkExecStoragePhase **out) {
    if (!phases || phases > 3) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    if (*out) return storage_phase_position_current(ex, *out) ? VK_EXEC_GRAPHICS_READY : VK_EXEC_GRAPHICS_INVALIDATED;
    int writes = 0;
    for (uint32_t i = 0; i < phases; ++i) writes |= storage_phase_writes(inputs[i].info);
    if (!writes) return VK_EXEC_GRAPHICS_READY;
    if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    if (ex->tonemap_extent.width || vk_dlaa_swap_img) return VK_EXEC_GRAPHICS_COMPAT;
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!ex->prog || !rc_registry_position_valid(read)) return VK_EXEC_GRAPHICS_INVALIDATED;
    VkExecStoragePhase *owner = calloc(1, sizeof *owner);
    if (!owner) rt_fatal("vk: storage phase owner allocation failed");
    *owner = (VkExecStoragePhase){.program = ex->prog, .program_serial = ex->prog->serial, .read = read,
        .registration = vk_texture_registration_publication(), .texture_pool = ex->tex_pool, .tex_serial = ex->tex_serial,
        .opcode = opcode, .count = phases};
    EffectDeclaration selection = {0};
    VkExecGraphicsResult result = VK_EXEC_GRAPHICS_COMPAT;
    vk_texture_lock();
    for (uint32_t i = 0; i < phases; ++i) {
        StoragePhaseUse *phase = &owner->phases[i];
        phase->input = inputs[i];
        phase->first = phase->end = selection.image_count;
        const VkPipeInfo *info = phase->input.info;
        if (!info) continue;
        if (info->pool) goto compatibility_locked;
        // Writable views establish the backing of every binding within this phase. Earlier reads retain the
        // native image that existed before this phase's first write.
        for (int pass = 1; pass >= 0; --pass)
            for (uint32_t j = 0; j < info->n_bindings; ++j)
                if (!storage_phase_binding(&selection, ex, &info->bindings[j], phase->input.stage_override,
                                           pass, phase->first)) goto compatibility_locked;
        phase->end = selection.image_count;
    }
    vk_texture_unlock();

    if (!effect_command_images_compatible(&selection) || !vk_texture_write_plan_independent(&selection.write_plan) ||
        storage_phase_attachment_conflicts(ex, &selection)) goto cancel;
    for (uint32_t i = 0; i < selection.image_count; ++i) {
        const EffectImageCapture *image = &selection.images[i];
        if (image->pinned.pin && !vk_texture_write_plan_disjoint_pin(&selection.write_plan, &image->pinned))
            goto cancel;
    }
    result = dispatch_first_write_prepare(ex, &selection.write_plan);
    if (result != VK_EXEC_GRAPHICS_READY) goto cancel;
    if (!storage_phase_position_current(ex, owner)) {
        result = VK_EXEC_GRAPHICS_INVALIDATED;
        goto cancel;
    }
    if (!storage_phase_views(&selection, ex)) {
        result = VK_EXEC_GRAPHICS_COMPAT;
        goto cancel;
    }
    owner->bindings = (VkExecDispatchImages){.images = selection.images, .count = selection.image_count, .write_plan = selection.write_plan};
    *out = owner;
    return VK_EXEC_GRAPHICS_READY;

compatibility_locked:
    vk_texture_unlock();
cancel:
    effect_images_truncate(&selection, 0);
    free(selection.images);
    free(selection.write_plan.targets);
    free(owner);
    return result;
}

void vk_exec_storage_phase_declare(const VkExecStoragePhase *owner, ResourceCommandEffects *effects) {
    if (!owner) return;
    const VkExecDispatchImages *bindings = &owner->bindings;
    for (uint32_t i = 0; i < bindings->write_plan.count; ++i)
        vk_texture_write_target_declare(bindings->write_plan.targets[i], effects);
    for (uint32_t i = 0; i < bindings->count; ++i) {
        const EffectImageCapture *image = &bindings->images[i];
        if (!image->written || !image->pinned.pin) continue;
        uint32_t j = 0;
        while (j < i && (!bindings->images[j].written || bindings->images[j].pinned.pin != image->pinned.pin)) ++j;
        if (j == i && !vk_texture_declare_pin_write(image->pinned.pin, effects))
            rt_fatal("vk: prepared storage phase lost its declared native write");
    }
}


int vk_exec_storage_phase_enter(VkExec *ex, VkExecStoragePhase *owner, uint32_t index, const VkPipeInfo *info,
                                 VkExecStorageScope *previous) {
    *previous = (VkExecStorageScope){storage_phase_current, storage_phase_index};
    if (!owner) return 1;
    if (index >= owner->count || owner->phases[index].input.info != info ||
        owner->phases[index].input.stage_override != ex->dc->mfb_stage || !storage_phase_position_current(ex, owner)) {
        vk_exec_required_graphics_unavailable(ex, owner->opcode, "prepared storage input phase changed");
        return 0;
    }
    StoragePhaseUse *phase = &owner->phases[index];
    if (phase->begun || phase->recorded) {
        vk_exec_required_graphics_unavailable(ex, owner->opcode, "prepared storage input already entered native effects");
        return 0;
    }
    for (uint32_t i = 0; i < index; ++i) if (owner->phases[i].input.info && !owner->phases[i].recorded) {
        vk_exec_required_graphics_unavailable(ex, owner->opcode, "prepared storage predecessor did not record");
        return 0;
    }
    phase->entered = 1;
    storage_phase_current = owner;
    storage_phase_index = index;
    return 1;
}

void vk_exec_storage_phase_leave(VkExecStorageScope *scope) {
    storage_phase_current = scope->previous;
    storage_phase_index = scope->previous_phase;
}

static int storage_phase_first_writer(const VkExecStoragePhase *owner, const StoragePhaseUse *phase, uint32_t index) {
    const EffectImageCapture *images = owner->bindings.images;
    const EffectImageCapture *writer = &images[index];
    if (!writer->written || (!writer->write_target && !writer->pinned.pin)) return 0;
    for (uint32_t i = phase->first; i < index; ++i) if (images[i].written) {
        if (writer->write_target && images[i].write_target == writer->write_target) return 0;
        if (writer->pinned.pin && images[i].pinned.pin == writer->pinned.pin) return 0;
    }
    return 1;
}

int vk_exec_storage_phase_begin(VkExec *ex, VkExecStoragePhase *owner, uint32_t index) {
    if (!owner) return 1;
    StoragePhaseUse *phase = index < owner->count ? &owner->phases[index] : NULL;
    if (!phase || !phase->entered || phase->begun || !storage_phase_position_current(ex, owner) ||
        vk_texture_deferred() || vk_exec_recording_failed()) return 0;
    const EffectDeclaration prepared = {.images = owner->bindings.images, .image_count = owner->bindings.count};
    if (storage_phase_attachment_conflicts(ex, &prepared)) {
        vk_exec_required_graphics_unavailable(ex, owner->opcode, "prepared storage writer now aliases an attachment");
        return 0;
    }
    vk_texture_lock();
    for (uint32_t i = phase->first; i < phase->end; ++i) {
        const EffectImageCapture *image = &owner->bindings.images[i];
        if (!image->phase_seen ||
            (image->write_target && !vk_texture_write_target_current(image->write_target)) ||
            (image->pinned.pin && !vk_texture_pinned_write_matches_locked(&image->pinned, image->image.image)))
            goto invalidated;
    }
    for (uint32_t i = phase->first; i < phase->end; ++i) {
        const EffectImageCapture *image = &owner->bindings.images[i];
        if (image->read_hold && !vk_texture_transfer_read_use(image->read_hold, image->image.image))
            goto invalidated;
        if (image->pinned.pin && !image->written) vk_texture_pinned_write_use(&image->pinned);
    }
    for (uint32_t i = phase->first; i < phase->end; ++i) {
        if (!storage_phase_first_writer(owner, phase, i)) continue;
        const EffectImageCapture *writer = &owner->bindings.images[i];
        VkTextureWriteTarget *target = writer->write_target;
        if (target) {
            // Only immutable staged source bytes can seed a first allocation. A live prior GPU writer has a
            // retained writable pin instead. Rendering may not contain a transfer or its image barriers.
            const int upload = ex->in_pass && vk_texture_write_target_needs_allocation(target);
            const VkCommandBuffer cb = upload ? vk_upload_begin() : ex->cb;
            const VkTexImage *image = vk_texture_write_target_begin(target, cb);
            if (upload) vk_upload_end();
            vk_dlaa_hud_write(image->image);
        } else {
            vk_texture_pinned_write_prepare(&writer->pinned);
            vk_dlaa_hud_write(writer->image.image);
        }
    }
    for (uint32_t i = phase->first; i < phase->end; ++i) {
        const EffectImageCapture *image = &owner->bindings.images[i];
        if (!image->written && image->write_target &&
            !vk_texture_write_target_use(image->write_target, image->image.image))
            rt_fatal("vk: prepared storage phase read target lost its earlier initialized attachment");
    }
    phase->begun = 1;
    vk_texture_unlock();
    return 1;

invalidated:
    vk_texture_unlock();
    vk_exec_required_graphics_unavailable(ex, owner->opcode, "prepared storage phase view changed before emission");
    return 0;
}

void vk_exec_storage_phase_recorded(VkExec *ex, VkExecStoragePhase *owner, uint32_t index) {
    if (!owner) return;
    if (index >= owner->count || !owner->phases[index].begun || owner->phases[index].recorded ||
        !storage_phase_position_current(ex, owner))
        rt_fatal("vk: recorded storage phase has no entered native owner");
    StoragePhaseUse *phase = &owner->phases[index];
    for (uint32_t i = phase->first; i < phase->end; ++i) if (storage_phase_first_writer(owner, phase, i)) {
        const EffectImageCapture *writer = &owner->bindings.images[i];
        if (writer->write_target) vk_texture_write_target_recorded(writer->write_target);
        else vk_texture_pinned_write_recorded(&writer->pinned);
    }
    phase->recorded = 1;
}

void vk_exec_storage_phase_cancel(VkExecStoragePhase **out) {
    VkExecStoragePhase *owner = *out;
    if (!owner) return;
    if (storage_phase_current == owner) rt_fatal("vk: canceling an entered storage binder");
    *out = NULL;
    const VkExecDispatchImages *bindings = &owner->bindings;
    for (uint32_t i = 0; i < bindings->count; ++i) {
        vk_texture_pinned_write_release(&bindings->images[i].pinned);
        vk_texture_present_release(bindings->images[i].read_hold);
    }
    for (uint32_t i = 0; i < bindings->write_plan.count; ++i)
        vk_texture_write_target_cancel(bindings->write_plan.targets[i]);
    free(bindings->images);
    free(bindings->write_plan.targets);
    free(owner);
}

static EffectDeclaration *effect_declaration_new(VkExec *ex, RcRegistryPosition position) {
    EffectDeclaration *d = calloc(1, sizeof *d);
    if (!d) rt_fatal("resource effects: declaration allocation failed");
    d->position = position;
    d->commands = resource_effects_create(position);
    d->program = ex->prog;
    d->program_serial = ex->prog ? ex->prog->serial : 0;
    effect_stats.commands++;
    return d;
}

static void effect_declaration_finish(EffectDeclaration *d) {
    effect_validate_command_inputs(d);
    if(d->gpa_unknown)effect_stats.unknown_gpa_commands++;
    if(d->gpa_unknown || d->gpa_count || d->gpa_declared)
        d->gpa=vk_gpa_write_begin_at(d->gpa_effects,d->gpa_count,!d->gpa_unknown,d->position);
}

void *vk_exec_effects_declare_dispatch(VkExec *ex,uint32_t opcode,const void *payload,const GfxShader *selected,
                                       VkExecDispatchImages **inputs,RcRegistryPosition position,
                                       VkExecBufferScratchReceipt **scratch_receipt) {
    VkExecDispatchImages *receipt=*inputs;
    if(!receipt || !selected)rt_fatal("resource effects: dispatch committed without its prepared inputs");
    *inputs=NULL;
    EffectDeclaration *d=effect_declaration_new(ex,position);
    d->opcode=opcode;
    d->native_bindings=1;
    d->buffer_scratch=buffer_scratch_adopt(scratch_receipt, ex, opcode, payload, selected, position);
    d->images=receipt->images;d->image_count=receipt->count;d->write_plan=receipt->write_plan;
    d->pointer_sources = receipt->pointer_sources;
    d->pointer_count = receipt->pointer_count;
    free(receipt);
    EffectDeclaration *old=effect_current;effect_current=NULL;
    ResourceCommandEffects *previous=resource_effects_enter(NULL);
    if (!effect_stage_image_views(d,ex,0,1)) rt_fatal("vk: prepared dispatch storage image missing its view");
    effect_stage_publish(d,ex,NVN_STAGE_CS,opcode,payload,selected,0);
    effect_declaration_finish(d);
    resource_effects_leave(previous);effect_current=old;
    return d;
}

void *vk_exec_effects_declare_texture_write(VkExec *ex, uint32_t opcode, const VkTextureWriteTarget *target,
                                          RcRegistryPosition position) {
    if (!target) return NULL;
    EffectDeclaration *d = effect_declaration_new(ex, position);
    d->opcode = opcode;
    vk_texture_write_target_declare(target,d->commands);
    return d;
}

static RcRegistryResult update_declare(VkExec *ex, const p_update_ub *update, ResourceCommandEffects *effects) {
    if (!update->size) return RC_REGISTRY_OK;
    CbRes *r = update_current(ex);
    VkDrawScratchUpdate *grant = r ? &r->update_pending : NULL;
    if (!grant || grant->opcode != OP_UPDATE_UB || grant->payload != update || grant->ordinal != ex->resource_op)
        return RC_REGISTRY_INVALID;
    VkExecUpdateDestination *destination = &grant->destination;
    if (!destination->backed) return RC_REGISTRY_OK;
    if (!destination->hold) return RC_REGISTRY_UNSUPPORTED;
    if (!vk_mem_span_capture_current(destination->hold, &destination->span)) return RC_REGISTRY_STALE;
    RcRegistryResult result = resource_effects_add_intervals(effects, destination->writes, destination->count,
                                                             destination->writes, destination->count, RC_REGISTRY_BUFFER);
    if (result == RC_REGISTRY_OK) {
        RcSourceRange range = {RC_GUEST_COMPATIBILITY_BACKING, update->dst, update->size};
        resource_effects_add(effects, range, range, RC_REGISTRY_BUFFER);
        grant->declared = 1;
    }
    return result;
}

// The transform's generated task/mesh storage bindings are private scratch. Use the original guest
// inventory and verify every real guest image writer is present in the selected phase's typed bindings.
static int mfb_phase_guest_writes_known(const GfxShader *shader, const VkPipeInfo *info,
                                       const VkExecStoragePhase *storage, uint32_t phase) {
    if (!shader) return 1;
    if (!info || !gfx_shader_write_inventory_complete(shader)) return 0;
    const uint32_t writes = gfx_shader_guest_writes(shader);
    if (writes & ~RC_EFFECT_WRITES_IMAGE) return 0;
    if (!writes) return 1;
    if (!storage || phase >= storage->count || storage->phases[phase].input.info != info) return 0;
    const GfxShaderRes *resources;
    const int count = gfx_shader_resources(shader, GFX_RES_IMG, &resources);
    unsigned image_writers = 0;
    for (int i = 0; i < count; i++) {
        const GfxShaderRes *original = &resources[i];
        if (!(original->flags & 4)) continue;
        uint32_t j = 0;
        for (; j < info->n_bindings; j++) {
            const VkPipeBinding *binding = &info->bindings[j];
            const GfxShaderRes *selected = binding->res;
            if (binding->kind == GFX_RES_IMG && binding->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE &&
                (selected->flags & 4) && selected->binding == original->binding && selected->type == original->type &&
                selected->format == original->format && selected->slot == original->slot &&
                selected->count == original->count) break;
        }
        if (j == info->n_bindings) return 0;
        image_writers++;
    }
    return image_writers != 0;
}


static int mfb_selected_compute_writes_known(const MfbPhaseUse *phase) {
    if (!phase->shader) return phase->info == NULL;
    if (!phase->info || !gfx_shader_write_inventory_complete(phase->shader) ||
        (gfx_shader_guest_writes(phase->shader) & (RC_EFFECT_WRITES_GPA | RC_EFFECT_WRITES_UNKNOWN))) return 0;
    for (uint32_t i = 0; i < phase->info->n_bindings; i++) {
        const VkPipeBinding *binding = &phase->info->bindings[i];
        const GfxShaderRes *r = binding->res;
        if (binding->kind != GFX_RES_SSBO) continue;
        int private = r->cbuf_slot >= MESHFB_CB_TASK && r->cbuf_slot <= MESHFB_CB_LIST;
        if (!private) {
            if (r->flags & 1) return 0;
            continue;
        }
        if (r->ptr || r->slot != -1 || r->handle || binding->type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
            return 0;
        VkDescriptorBufferInfo native = vk_meshfb_buffer(r->cbuf_slot);
        if (!native.buffer || !native.range) return 0;
    }
    return 1;
}

static int mfb_guest_writes_known(const VkExecGraphicsDraw *draw) {
    const MfbDraw *mfb = draw->fallback;
    if (mfb->final_mode != MFB_FINAL_EXACT && !mfb->final_disabled) return 0;
    return mfb_selected_compute_writes_known(&mfb->task) && mfb_selected_compute_writes_known(&mfb->mesh) &&
        mfb_phase_guest_writes_known(mfb->ts, mfb->task.info, draw->storage, 0) &&
        mfb_phase_guest_writes_known(mfb->ms, mfb->mesh.info, draw->storage, 1) &&
        (mfb->final_disabled || mfb_phase_guest_writes_known(draw->state.fs, draw->use.info, draw->storage, 2));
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
    EffectDeclaration *d = effect_declaration_new(ex, position);
    d->opcode=opcode;
    d->native_bindings=graphics && graphics_current && !graphics_current->compatibility && !graphics_current->fallback;
    if (graphics && graphics_current && !graphics_current->compatibility && graphics_current->pointer_count) {
        if (graphics_device_inputs_pending(graphics_current))
            rt_fatal("vk: graphics device pointer was declared before its input preparation");
        d->pointer_sources = graphics_current->pointer_sources;
        d->pointer_count = graphics_current->pointer_count;
        d->pointer_sources_borrowed = 1;
    }
    // Front preparation can be nested while a serial command helps older workers. Never consume the caller's pins.
    EffectDeclaration *old=effect_current;effect_current=NULL;
    ResourceCommandEffects *previous=resource_effects_enter(NULL);
    VkExecGraphicsScratch *saved_scratch = graphics && graphics_current && !graphics_current->compatibility ?
        vk_exec_draw_graphics_scratch_enter(graphics_current->scratch) : NULL;
    if (graphics && graphics_current && graphics_current->storage) {
        d->storage_phase = graphics_current->storage;
        vk_exec_storage_phase_declare(d->storage_phase, d->commands);
    }
    if(xfer) {
        RcRegistryResult transfer = RC_REGISTRY_UNSUPPORTED;
        if (opcode == OP_COPY_B2B || opcode == OP_CLEAR_BUF)
            transfer = vk_exec_buffer_transfer_prepare(opcode, payload, &d->buffer_transfer);
        else if (opcode == OP_UPDATE_UB) transfer = update_declare(ex, payload, d->commands);
        if (transfer == RC_REGISTRY_OK && d->buffer_transfer) {
            transfer = vk_exec_buffer_transfer_declare(d->buffer_transfer, d->commands);
            if (transfer == RC_REGISTRY_OK) d->buffer_payload = payload;
            else vk_exec_required_graphics_unavailable(ex, opcode, "buffer transfer output declaration unavailable");
        } else if (transfer != RC_REGISTRY_OK && transfer != RC_REGISTRY_UNSUPPORTED) {
            vk_exec_required_graphics_unavailable(ex, opcode, "buffer output backing capture unavailable");
        }
        const tex_t *destination = opcode == OP_COPY_B2T ? ((const p_copy_b2t *)payload)->tex :
                                   opcode == OP_COPY_T2T ? ((const p_copy_t2t *)payload)->dst : NULL;
        if (transfer == RC_REGISTRY_UNSUPPORTED &&
            !(destination && vk_texture_declare_pin_write(destination, d->commands)) &&
            !vk_exec_xfer_effects(ex,opcode,payload,effect_emit,d)) {
            effect_emit(d,0,UINT64_MAX,RC_REGISTRY_BUFFER);effect_emit(d,0,UINT64_MAX,RC_REGISTRY_IMAGE);
        }
    } else if(graphics || opcode==OP_CLEAR_COLOR || opcode==OP_CLEAR_DS) {
        if(opcode==OP_CLEAR_COLOR) {
            int i=((const p_clear_color *)payload)->index;
            if(i>=0 && i<ex->rt.n && i<8)effect_texture(d,ex->rt.color[i]);
        } else if(opcode==OP_CLEAR_DS)effect_texture(d,ex->rt.depth);
        else {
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
                    effect_emit(d,0,UINT64_MAX,RC_REGISTRY_IMAGE);effect_emit(d,0,UINT64_MAX,RC_REGISTRY_BUFFER);
                }
            }
        } else {
            const MfbDraw *mfb = graphics_current ? graphics_current->fallback : NULL;
            if (mfb) {
                int known = mfb_guest_writes_known(graphics_current);
                if (!known) {
                    resource_effects_opaque(d->commands);
                    d->gpa_unknown = 1;
                    effect_stats.opaque_stages += 1 + !!mfb->ts + (mfb->final_mode != MFB_FINAL_EXACT);
                }
                if (!mfb->final_mode && !mfb->final_disabled && (known || !mfb->uncertain_phase_writes))
                    effect_stage(d,ex,NVN_STAGE_FS,opcode,payload);
            } else {
                if(opcode==OP_DRAW_MESH || opcode==OP_DRAW_MESH_IND) {
                    effect_stage(d,ex,NVN_STAGE_TASK,opcode,payload);effect_stage(d,ex,NVN_STAGE_MESH,opcode,payload);
                } else effect_stage(d,ex,NVN_STAGE_VS,opcode,payload);
                effect_stage(d,ex,NVN_STAGE_FS,opcode,payload);
            }
        }
    }
    effect_validate_command_images(d);
    effect_declaration_finish(d);
    if (graphics && graphics_current && !graphics_current->compatibility)
        vk_exec_draw_graphics_scratch_enter(saved_scratch);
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
void vk_exec_effects_leave(void *previous) {
    effect_current=previous;resource_effects_leave(effect_current?effect_current->commands:NULL);
}
VkExecBufferTransfer *vk_exec_effects_buffer_transfer(const VkExec *ex, uint32_t opcode, const void *payload) {
    EffectDeclaration *d = effect_current;
    if (!d || !d->buffer_transfer || !d->buffer_payload) return NULL;
    if (d->opcode != opcode || d->buffer_payload != payload || d->position.scene != ex->fence ||
        !ex->resource_op || d->position.ordinal != ex->resource_op * 2 + 1)
        rt_fatal("vk: selected buffer transfer changed operation");
    return d->buffer_transfer;
}
static int storage_phase_output_entered(const VkExecStoragePhase *storage, VkImage image) {
    for (uint32_t i = 0; i < storage->count; ++i) {
        const StoragePhaseUse *phase = &storage->phases[i];
        if (!phase->begun) continue;
        for (uint32_t j = phase->first; j < phase->end; ++j) {
            const EffectImageCapture *capture = &storage->bindings.images[j];
            if (capture->written && capture->image.image == image) return 1;
        }
    }
    return 0;
}

static void storage_phase_cancel_unissued_effects(const VkExecStoragePhase *storage, ResourceCommandEffects *effects) {
    if (!storage) return;
    for (uint32_t i = 0; i < storage->count; i++) {
        const StoragePhaseUse *phase = &storage->phases[i];
        if (phase->begun) continue;
        for (uint32_t j = phase->first; j < phase->end; j++) {
            const EffectImageCapture *capture = &storage->bindings.images[j];
            if (capture->written && (capture->write_target || capture->pinned.pin) &&
                !storage_phase_output_entered(storage, capture->image.image))
                resource_effects_cancel_unissued_image(effects, (uint64_t)(uintptr_t)capture->image.image);
        }
    }
}

void vk_exec_effects_recorded(void *declaration, int emitted) {
    EffectDeclaration *d=declaration;
    if(d) {
        RWT_CHAIN(work_effect,RWT_REGION_EFFECT_RECORDED);
        storage_phase_cancel_unissued_effects(d->storage_phase, d->commands);
        resource_effects_recorded(d->commands,emitted);
    }
}
int vk_exec_effects_read_allowed(uint64_t addr,uint64_t size) {
    EffectDeclaration *d=effect_current;
    if(!d)return 1;
    if(!resource_effects_read_allowed(d->commands,addr,size) || d->gpa_unknown) return 0;
    for(uint32_t i=0;i<d->gpa_count;i++)
        if(addr<d->gpa_effects[i].addr+d->gpa_effects[i].size && d->gpa_effects[i].addr<addr+size)return 0;
    return 1;
}
int vk_exec_effects_read_allowed_range(RcSourceRange range, int private_sample) {
    EffectDeclaration *declaration = effect_current;
    if (!declaration) return rc_range_valid(range);
    if (declaration->gpa_unknown || declaration->gpa_count) {
        // A private sampled image can capture CPU bytes at this operation's sealed input position, before the
        // shader uses the GPA table. The registry still excludes earlier writers and retains this later guard.
        RcRegistryPosition read = vk_exec_resource_position(), write = declaration->position;
        RcRegistry *registry = rc_registry_runtime();
        if (!private_sample || declaration->gpa_recorded || !resource_effects_before_emission(declaration->commands) ||
            !rc_registry_position_valid(read) || !rc_registry_position_valid(write) || (read.ordinal & 1) ||
            read.scene != write.scene || write.ordinal - 1 != read.ordinal ||
            !rc_registry_position_open(registry, write) || !rc_registry_position_open(registry, read)) return 0;
    }
    return resource_effects_read_allowed_range(declaration->commands, range);
}

int vk_exec_effects_unrecorded(const void *effect) {
    const EffectDeclaration *d = effect;
    return d && !d->gpa_recorded && resource_effects_unrecorded(d->commands);
}

static void effect_gpa_completed(void *arg) {
    EffectDeclaration *d=arg;vk_gpa_write_complete(d->gpa,d->position.scene);free(d);
}
static void effect_gpa_canceled(void *arg,int may_have_executed) {
    EffectDeclaration *d=arg;vk_gpa_write_abandon(d->gpa,may_have_executed);free(d);
}
void vk_exec_effects_release(void *declaration) {
    EffectDeclaration *d=declaration;if(!d)return;
    RWT_CHAIN(work_release,RWT_REGION_EFFECT_RELEASE);
    resource_effects_release(d->commands);
    vk_exec_buffer_transfer_release(d->buffer_transfer);
    buffer_scratch_cancel(&d->buffer_scratch);
    if (!d->pointer_sources_borrowed) device_storage_pointers_free(d->pointer_sources, d->pointer_count);
    for (int st = 0; st < 8; st++) {
        EffectInputCapture *capture = d->capture[st];
        if (!capture) continue;
        for (uint32_t i = 0; i < capture->storage_count; i++) {
            EffectStorageCapture *storage = &capture->storage[i];
            vk_mem_span_capture_release(&storage->native);
            free(storage->mapped);
        }
        free(capture->storage);
        free(capture);
    }
    effect_images_truncate(d,0);
    free(d->write_plan.targets);
    free(d->index_mapping);
    free(d->gpa_effects);free(d->images);free(d->fallback);
    if(d->gpa && d->gpa_recorded)vk_completion_add_owned(d->position.scene,effect_gpa_completed,effect_gpa_canceled,d);
    else {if(d->gpa)vk_gpa_write_cancel(d->gpa);free(d);}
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
