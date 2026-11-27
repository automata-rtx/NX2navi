// Vulkan textures of the graphics layer: a VkImage cache keyed by storage
// GPU address plus descriptor, uploads through staging buffers with block-linear deswizzle and ASTC decode (vk_astc.c),
// re-uploads when page write generations (vk_memory.c) show the storage written, ReadTexels / WriteTexels, the texture
// and sampler descriptor slots, and VkSamplers.
//
// A texture that mirrors its pool memory (tex_mirrored) stops re-uploading once the GPU rendered into it (the
// "GPU-owned" rule); a finalized slot follows live GPU content or samples its own image as kept, but never revives
// freed CPU-backed storage.
// Contains code Copyright (c) 2026 jhaizhou, Copyright (c) 2026 Peiikai (MIT; see THIRD_PARTY_NOTICES.md).
//
// Every image lives in VK_IMAGE_LAYOUT_GENERAL. Uploads are recorded into the upload batch of vk_memory.c; the replay
// submits it (vk_upload_flush) before a submission that samples the textures.
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "flight.h"
#include "fresh_deps.h"
#include "resource_budget.h"
#include "texture_resource.h"
#include "third_party/blake3/blake3.h"
#include "gfx.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_hmap.h"
#include "nvn_tex.h"
#include "tex.h"
#include "vk_texture_alias_bytes.h"
#include "vk.h"
#include "vk_dlaa.h"
#include "vk_exec.h"
#include "vk_gpa.h"
#include "prof.h"
#include "replay_work_trace.h"
#include "platform/platform.h"
#include "resource_core_registry.h"
#include "resource_texture_source.h"
#include "resource_image_write.h"
#include "resource_command_effects.h"
#include "resource_host_write.h"
#include "resource_core_vma.h"

typedef struct {
    uint64_t addr;
    nvn_texdesc d;
    uint8_t has_layout, layout[8], pad[7];
} TexKey;

// What makes two images interchangeable: the parameters create_tex makes them with (img_key_of). Image reuse and the
// memory requirement cache match on it.
typedef struct { uint32_t flags, type, format, w, h, d, levels, layers, samples, usage; } ImgKey;
#include "vk_texture_material.h"
static TextureMaterialLedger material_ledger;

typedef struct TextureFlat3D {
    VkTexImage image;
    VmaAllocation allocation;
    TextureMaterial *material;
    uint64_t source_instance;
    VkImage source;
    uint64_t revision;
    uint32_t upload, layer;
    uint8_t ordered;
    RcRegistryPosition position;
    struct TextureFlat3D *next;
} TextureFlat3D;
static void flat3d_retire(TextureFlat3D *copy);

// One successful validation shared by the aliases/kinds of this Tex in the same recording operation. Pool
// members retain their own cross-operation interval; this value never extends a read boundary or certifies bytes.
typedef struct {
    RcRegistryHandle handle;
    RcSourceRange range;
    RcRegistryPosition position, origin, edge, sealed_through, next_producer;
    RcRegistryImageBinding representation;
    uint64_t revision, content_revision, topology_revision, guard, scope, authority, mapping, protection;
    TextureSourceStamp stamp;
    VkImage image;
    uint32_t wgen, writes, provenance, writer_kinds;
    uint8_t kind;
} TextureBindingProof;

typedef struct {
    MemBackingCapture *lease;
    const RcInterval *intervals;
    RcInterval *sample_intervals;
    TextureSourceSpan *sample_spans;
    RcRegistrySourceAccess *access;
    TextureSourceAuthority *observed, *next, *copied;
    uint64_t native_generation;
    uint32_t count, sample_count;
} TextureSourceMapping;

enum {
    SOURCE_REFUSAL_NONE, SOURCE_REFUSAL_ACQUIRE, SOURCE_REFUSAL_EFFECTS, SOURCE_REFUSAL_AUTHORITY,
    SOURCE_REFUSAL_WATCH, SOURCE_REFUSAL_RACE, SOURCE_REFUSAL_SNAPSHOT_CAPACITY, SOURCE_REFUSAL_SNAPSHOT_MAPPING,
    SOURCE_REFUSAL_SNAPSHOT_CHANGED, SOURCE_REFUSAL_SNAPSHOT_COMMIT, SOURCE_REFUSAL_SNAPSHOT_MISSING,
    SOURCE_REFUSAL_RESTORE, SOURCE_REFUSAL_PERMISSION, SOURCE_REFUSAL_UPLOAD
};

typedef struct TextureRegistration TextureRegistration;
typedef struct NativeTextureOutput NativeTextureOutput;

typedef struct Tex {
    VkTexImage pub;               // first: vk_texture_get hands out &pub
    TexKey key;
    tex_t t;                      // the newest texture object seen with this key
    TexVkFormat f;
    VmaAllocation alloc;          // own memory; NULL when bound into pool memory
    TextureMaterial *material;    // physical owner; alloc/bytes are zero while attached
    struct Tex *material_prev, *material_next;
    ImgKey material_intent;       // representation requested before content-dependent opacity selection
    TextureSourceStamp source_stamp;
    RcRegistrySourceAccess source_access;
    TextureSourceMapping *source_mapping;
    TextureRegistration *source_registrations;
    RcRegistryReadObservation source_vector_read;
    uint8_t source_canonical, source_mapping_pins;
    uint64_t source_compatibility_generation;
    uint64_t source_dirty_visit; // deduplicates one bounded source-notification drain across aliases
    uint64_t schedule_dirty_visit;
    uint64_t source_registration_visit, schedule_registration_visit;
    TextureBindingProof binding_proof;
    TextureBindingProof pool_binding_proof;
    RcRegistryPosition pool_schedule_edge;
    RcRegistryWrite image_authority;
    RcRegistryWrite *image_mapped_holds;
    uint32_t image_mapped_hold_count;
    MemBackingCapture *image_host_backing;
    uint64_t image_host_cutoff;
    RcInterval *image_device_intervals;
    uint32_t image_device_count;
    uint64_t image_device_size;
    RcInterval *image_private_mapping;
    uint32_t image_private_mapping_count;
    RcInterval *alias_full_demand;
    uint32_t alias_full_count;
    RcInterval *alias_plane_demand;
    VkImageSubresourceRange alias_plane_range;
    uint32_t alias_plane_count;
    uint8_t alias_fragment_owner, bound_alias_whole;
    NativeTextureOutput *native_output;
    TextureSourceAuthority source_authority;
    TextureSourceStamp source_authority_stamp;
    uint8_t source_blocked;       // Mixed/unknown GPU authority uses the compatibility renderer, never a CPU proof.
    uint8_t source_refusal, source_refusal_result, source_snapshot_mismatch, source_tracking_failure;
    RcRegistryPosition source_refusal_position;
    TextureSourceSpan *source_spans;
    uint32_t source_count;
    uint8_t *source_copy;         // Owned capture, or a borrowed material provider during residency reconstruction.
    const tex_t *source_recipe;
    uint8_t source_borrowed, material_restoring;
    TextureSourceStamp source_copy_stamp;
    TextureSourceAuthority source_copy_authority;
    RcRegistryReadVersion material_version; // logical source association to its immutable prepared provider
    RcRegistryReadVersion source_copy_version; // committed immutable input, not a promise that guest bytes remain current
    RcRegistryPosition compatibility_position; // Successful compatibility preparation, never advanced by a cache query.
    RcRegistryBindingReceipt compatibility_receipt; // Prepared compatibility image, not an immutable CPU-content proof.
    VkImage compatibility_image;
    uint64_t compatibility_mapping, compatibility_protection;
    uint32_t compatibility_wgen, compatibility_writes;
    RcBudgetTicket source_budget;
    RcBudgetAvailability source_retry;
    RcAdmissionVector source_retry_peak;
    uint32_t source_retry_domains, source_retry_submit;
    uint8_t source_retry_source;
    uint64_t source_retry_handle, source_retry_revision, source_retry_guard;
    TextureSourceStamp source_retry_stamp;
    uint64_t source_copy_size;
    uint8_t source_digest[32];
    uint8_t source_digest_valid;
    uint8_t material_prepared;
    uint8_t material_writable;    // explicit writable use keeps this logical association private
    uint8_t pin_owned, pin_detached; // exact recorded object, with or without a live address projection
    VkTextureWriteTarget *pending_write; // first COW owns the tentative attachment until recording or cancellation
    uint64_t bytes;               // the size of alloc (0 without own memory), for the released entries' total
    VmaAllocation bound_to;       // the pool memory it is bound into
    uint32_t wgen;                // page generation of the last upload check
    uint64_t upload_mapping, upload_protection; // guest mapping and tracking state when resident mip contents were copied
    uint32_t checked;             // submit_epoch of the last check from a draw binding
    uint64_t checked_authority;
    uint32_t use_round;           // look_round when a lookup last reached it (touch)
    uint64_t use_frame;           // gfx_counters.frames then
    uint64_t samp_frame;          // gfx_counters.frames when it was made, a marked shader last sampled it, or a lookup
                                  // other than the texture pool refresh reached it ("disuse")
    uint8_t retiring;             // evicted by disuse, in retiring[], not destroyed yet: the pool refresh leaves it out
    uint64_t retire_takes;        // vk_pool_takes when it was retired
    uint64_t retire_frame;        // gfx_counters.frames when it was retired
    uint64_t retire_due;          // vk_sync_issued once every pool set was taken since (0: not yet); destroyed after it
    RcRegistryPosition sample_general_inline;
    uint64_t sample_general_upload, sample_general_revision;
    uint8_t host_storage_init;
    void *host_storage_init_part;
    int uploaded, released;
    uint64_t up_retry;            // gfx_counters.frames from which an upload that had no memory is tried again (upload)
    uint64_t uid;                 // names the entry in its bucket's released set (tex_gen_flip); 0 until its first release
    uint64_t rel_frame;           // gfx_counters.frames when it was released (reclaim_released)
    uint32_t back_gap;            // most presents between a release and its taking back so far (stale_after)
    uint32_t n_up;                // uploads of this entry (vk_texture_debug)
    int last_ch;                  // last vk_mem_changed result of make_fresh: 1 written, 0 clean, -1 not tracked
    struct Tex *next_at;          // other entries at the same storage address
    uint8_t gpu_dirty;            // mirrored, and the GPU wrote the image after the last write-back to the storage
    uint32_t gpu_gen;             // page generation when the GPU write that set gpu_dirty was recorded
    uint64_t gpu_seq;             // order of that GPU write among all of them (gpu_writes)
    uint64_t gpu_fence;           // fence of the submission that made that write (0: not recorded in one)
    uint64_t run_frame;           // mirrored: the frame of the newest GPU write
    uint8_t run;                  // frames in a row up to run_frame with a GPU write, counted up to WB_RUN
    RcRegistryPosition native_write;
    uint64_t wr_fence;            // any entry: newest submission recorded to write its image (render, copy, clear,
                                  // storage binding); ReadTexels waits for it instead of draining the replay queue
    uint64_t content_revision;    // every recorded image write, including multiple writes in one scene
    uint8_t listed;               // in owned[]
    uint8_t *snap;                // a texture that fills no page: its storage bytes when the GPU write was recorded
    uint32_t wt_n;                // WriteTexels into the storage since the last upload
    uint64_t chash;               // content_hash of the storage at its last upload (small textures, CHASH_MAX)
    uint8_t chash_ok;             // chash holds it
    struct Tex *rel_prev, *rel_next;   // while released: the list of released entries, oldest first
    ImgKey ik;                    // the image's creation parameters
    uint8_t reusable;             // its image may go to a new texture once it is released (own memory, GPU-only content)
    uint8_t reused;               // its image may still be in use from before (a released entry's, or its own restarted by
                                  // start_at): the first barrier waits for all earlier work
    uint8_t ru_on;                // in the reuse list of ik
    uint8_t superseded;           // released, and another descriptor's entry was made at its address since (start_at)
    uint32_t rel_epoch;           // submit_epoch when it was released
    struct Tex *ru_prev, *ru_next;   // the reuse list of ik, newest release first
    uint64_t gw_frame;            // gfx_counters.frames at its creation or newest GPU write (overwrite_others)
    uint64_t scan_frame;          // one more than the frame vk_texture_gpu_written last looked for overwritten entries
    uint64_t ow_frame;            // gfx_counters.frames when overwritten was set
    uint8_t overwritten;          // released, and a texture at another address was drawn over its storage (overwrite_others)
    uint8_t reclaim;              // pressure/cap destruction: allocation stays pending until the allocator releases it
    uint8_t in_gwin;              // in gwin[]
    int pidx;                     // 1 + its index in pent[] (vk_texture_pool_note_locked); 0: not listed
    int ph;                       // 1 + its index in pref[] (pool_ref); 0: none
    // Where the entry and its content came from ("origins", below drop_note), for the lines of NX2NAVI_TRACE=perf
    uint8_t had;                  // HAD_*: what put content into the image of an entry the CPU does not write
    uint8_t og_start;             // START_*: how its content started (start_at)
    uint8_t og_drop;              // DROP_*: the drop of this descriptor's last entry, when the ring still knew it
    uint8_t og_reimg;             // made with the image of a released entry (create_tex, reuse)
    uint8_t bc1_try;              // ASTC as BC3 that its first upload makes BC1 when every block is opaque (upload)
    uint8_t said;                 // marks_check wrote its line for this entry
    uint8_t sfill;                // split fill: the CPU does not write it, and its image is the storage's bytes: 1 as a
                                  // CPU-written one's until the GPU writes it, 2 once (from_storage)
    uint32_t og_backs;            // times it was taken back after a release (entry_of)
    uint64_t og_frame;            // gfx_counters.frames when it was made
    uint64_t og_drop_frame;       // gfx_counters.frames of the drop og_drop names
    uint64_t og_back_frame;       // gfx_counters.frames when it was last taken back
    TextureFlat3D *flat3d;        // at most one current immutable derived instance per requested source layer
} Tex;

// A slot keeps what vk_texture_by_id resolved for it, so a draw binding skips the key lookup and the address chain: the
// entry (ce), valid while the generation of its address (agen) is still cgen, the view and has_view handed out with it,
// and the submit_epoch of the last freshness check through the slot (cepoch). Hot fields first: a lookup that hits
// touches one or two cache lines.
typedef struct {
    struct Tex *ce;               // NULL: nothing cached (registered since, or never resolved)
    uint32_t cgen;                // agen of the slot's address when ce was resolved
    uint32_t cepoch;
    view_t cview;
    uint8_t chas_view, used, has_view, finalized;   // finalized survives eviction of the released Tex entry
    uint8_t sample_owned;         // ce was published by explicit sampled preparation under cgen
    uint8_t cheld;                // ce is NULL as the texture was evicted by disuse, valid while cgen is (held_out)
    uint8_t cwant;                // a shader sampled its stand-in (vk_pool_marks_read): slot_resolve makes it at once
    uint64_t khash;               // hash of the descriptor key and view, 0 for CPU-written textures (vk_texture_slot_khash_locked)
    uint64_t absent_mapping, absent_protection; // pool-only absence, bounded by registration/address identity and backing events
    TextureRegistration *registration;
    uint64_t pool_owner;
    int logical_id, free_slot;
    view_t v;
    tex_t t;
} TexSlot;
typedef struct { samp_par p; VkSampler s, sp, sc, so, sd[2]; uint8_t used; } SampSlot;   // s: vk_sampler_for(&p) once looked up; sp:
                                                                               // its point-sampled form (vk_sampler_point_by_id_locked),
                                                                               // sc its comparing form (vk_sampler_compare_by_id_locked),
                                                                               // sd[n - 1] its form for a texture made without n
                                                                               // levels (vk_sampler_detail_by_id_locked)

static PlatRMutex tex_lock;
static PlatOnce tex_once = PLAT_ONCE_INIT;
static nvn_hmap by_key = {.klen = sizeof(TexKey)};
static nvn_hmap by_addr = {.klen = 8};
static TexSlot *tslots;
static int ntslots;
static SampSlot *sslots;
static int nsslots, sampler_comparison_slots;
static nvn_hmap samplers = {.klen = sizeof(samp_par)};
static int nreleased;
static Tex *rel_head, *rel_tail;   // released entries in release order (sweep_released drops from the head)
static uint64_t n_uploads, n_reuploads;
// Re-uploads since the last perf line (tex_lock): all, and those of textures a WriteTexels wrote since their last upload.
static uint64_t ru_n, ru_bytes, ru_ns, ru_wt_n, ru_wt_bytes, ru_wt_ns;
static uint64_t ru_partial, ru_regions_saved, ru_staging_saved;
static uint64_t ru_same_n, ru_same_bytes;   // re-uploads skipped: the pages were written, the texture's bytes were not
// NX2NAVI_TEX_ALIAS (default on; =0: a new image over live storage starts empty): a new descriptor over the storage of a
// live image that the GPU wrote gets that image's content (alias_copy). Counts since the last log line.
static int tex_alias = -1;
static uint64_t n_alias_copied, n_alias_upload, n_alias_uninit, n_alias_kept, n_alias_released;
// New depth and stencil images (not reused) init_new started at the replay's position, those of them for which an open
// pass was ended, and those that went in the upload batch (no replay recording), since the last perf line.
static uint64_t n_dinit_inline, n_dinit_inpass, n_dinit_upload;
static uint32_t submit_epoch = 1;   // bumped per queue submit: draw bindings check a texture's storage once per submit
// The thresholds further down that count presents (STALE_FRAMES, GPU_STALE_FRAMES, OVERWRITTEN_KEEP, DISUSE_FRAMES)
// were set at 60 presents a second. Without a limit the game presents 85 to 240 a second (a menu), and "120 presents"
// was then half a second and "30 s without a sample" 7 to 20 s: under memory pressure textures went three times as
// readily as meant, and the ones still on screen showed their dark stand-ins until they were made again.
// tex_rate is the presents per second as a multiple of 60 in 1/256 (256 at 60 or fewer), the highest of the last RATE_N
// seconds so that one slow second does not shorten the thresholds; PRESENTS(n) is n presents at 60 in today's presents.
#define RATE_N 8
static uint32_t tex_rate = 256;
#define PRESENTS(n) ((uint64_t)(n) * tex_rate >> 8)

static void rate_tick(void) {   // each submission, tex_lock held
    static uint64_t t0, f0;
    static uint32_t ring[RATE_N], at;
    uint64_t t = kern_now_ns(), f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (!t0) t0 = t, f0 = f;
    if (t - t0 < 1000000000ull) return;
    uint64_t r = (f - f0) * 256ull * 1000000000ull / ((t - t0) * 60);
    ring[at++ % RATE_N] = r < 256 ? 256 : r > 2048 ? 2048 : (uint32_t)r;
    t0 = t, f0 = f;
    uint32_t m = 256;
    for (int i = 0; i < RATE_N; i++)
        if (ring[i] > m) m = ring[i];
    tex_rate = m;
}
// Mirrored textures the GPU wrote into, sorted by address (vk_texture_cpu_stale, vk_texture_write_back). Changed under
// tex_lock and owned_lock; read under either.
static PlatMutex owned_lock = PLAT_MUTEX_INIT;
static Tex **owned;
static int nowned, cowned;
static uint64_t max_owned;   // largest storage size in owned[]
static uint64_t gpu_writes;  // GPU writes into mirrored textures so far: Tex.gpu_seq
// Bumped whenever the entry a slot resolves to can change: an entry created or destroyed, released or taken back into
// use, or a registered slot finalized (the follow reads by_key, by_addr and the entry and slot lifetime flags).
static uint32_t tex_gen = 1;
// Bumped with tex_gen and whenever a slot is registered: what vk_texture_by_id returns for any slot may have changed.
static uint32_t slots_gen = 1;
static uint32_t samp_gen = 1;   // bumped whenever a sampler slot is registered: vk_sampler_by_id may answer otherwise
static struct {
    uint64_t queries, ready, prepared, deferred, unavailable, fallback, used;
    uint64_t dependency_detach, live_visits, avoided_visits;
    uint64_t material_used, versioned_used;
} resource_path;
static struct {
    uint64_t calls, absent, direct_gpu, finalized, ordinary, compatibility, same_operation;
    uint64_t invalid_slot, stale_slot, image_mismatch, not_ready, ordinary_refused, compatibility_refused;
} binding_path;
static struct {
    uint64_t unordered, position, unchecked, stamp, feedback, material, mapping, protection;
    uint64_t registry, backwards, scope, race;
} ordinary_path;
// One first outcome per preparation/revalidation stage. These expose missing compatibility coverage without
// another range walk; a ready registry begin alone says nothing about committing or later consuming its receipt.
static struct {
    uint64_t begins, begin_position, begin_alias_pool, begin_no_source, begin_registration, begin_feedback, begin_serial, begin_registry, begin_ready;
    uint64_t image_begins, image_ready, image_commit_changed;
    uint64_t acquired;
    uint64_t commits, commit_unready, commit_unbracketed, commit_mapping, commit_protection, commit_registry, commit_ready;
    uint64_t uses, use_empty, use_position, use_epoch, use_identity, use_feedback, use_mapping, use_protection;
    uint64_t use_scope, use_backwards, use_edge, use_registry, use_ready;
    uint64_t source_handled, source_unordered;
} compatibility_path;
static uint64_t n_checks;    // draw-binding storage checks (make_fresh_snap) since the last perf line
// tex_gen per storage address (hashed): a slot resolves through the entries at its own address only (slot_resolve), so
// a slot's resolution stays valid while its address's generation does. NX2navi finalizes and initializes transient
// textures every frame: about 90 tex_gen and 160 slots_gen bumps per frame in the monsters fight, one every 16 draws,
// which emptied every cache keyed on the global generations. 65536 buckets, the most the 16-bit index of sinfo,
// slot_bucket and the dirty ring's bucket entries holds: with 4096, about 8 slots shared each bucket, and every
// transient texture made or released at one address made the texture pool refresh (vk_exec_draw.c pool_sync_entries)
// refill its neighbours too, most of its 3-3.7 ms per frame in Kokiri Forest.
#define AGEN_N 65536
static uint32_t agen[AGEN_N];
// Per slot id, for vk_texture_slot_token without the lock: the registration serial (bits 16-47; 0: never registered)
// and the address generation index (bits 0-15), one word so a reader gets a consistent pair. Fixed-size (slot ids are
// 20 bits), unlike tslots, which moves when it grows.
static uint64_t *sinfo;
static uint32_t reg_serial;
static uint64_t n_same_regs;   // vk_texture_register calls that changed nothing (vk_texture_same_regs)

static uint32_t agen_idx(uint64_t addr) { return (uint32_t)(addr * 0x9E3779B97F4A7C15ull >> 48); }

// Slots that may resolve differently since a position, for the texture pool descriptors (vk_exec_draw.c
// pool_sync_entries), which otherwise looked at every registered slot after each change: Ocarina registers slots all
// through a submission, and the refresh walked the whole table about twenty times per submission (3.5 ms). A ring of
// changes, each a slot id (registered) or an address bucket (an entry at that agen index changed: every slot registered
// over it, kept in per-bucket lists). Lock held for all of it.
#define DIRTY_N (1u << 16)
#define DIRTY_BUCKET 0x80000000u
static uint32_t dirty[DIRTY_N];
static uint64_t ndirty;
static int32_t bucket_head[AGEN_N];
static int32_t *slot_next, *slot_prev;   // per slot id: its bucket list links (slot_prev -2: in no list)
static uint16_t *slot_bucket;

static void dirty_push(uint32_t x) { dirty[ndirty++ % DIRTY_N] = x; }

// tex_gen_bump calls, by site: destroy, create, take-back, release; and the releases and take-backs that went back to a
// generation their bucket's state had before (tex_gen_flip), for vk_texture_bucket_stats
static uint64_t n_bumps, n_site[4], n_undone;
static uint32_t bump_count[AGEN_N];
// The highest generation each bucket ever had. A new state takes the next one after it, not the one after the current
// value, so a value a bucket went back from (tex_gen_flip) is never given to another state.
static uint32_t agen_top[AGEN_N];
// What a slot at an address resolves to depends on the entries there and on which of them are released
// (slot_resolve). Per bucket: epoch counts every change other than a release or a take-back (an entry made, destroyed,
// retired, held or taken back with more than its flag changing), sig is the released entries' uids XORed, which a
// release and a take-back each flip. (bucket, epoch, sig) names the state; gs remembers the generation each state
// got, so a bucket that comes back to a state gets that state's generation back.
static uint32_t bepoch[AGEN_N];
static uint64_t bsig[AGEN_N];
#define GS_N 8192
static struct { uint64_t sig; uint32_t b, epoch, gen, valid; } gs[GS_N];
// A slot lookup is resolving (vk_texture_by_id_locked around slot_resolve). The lookup's callers stamp what they keep
// with the generation they read before it: the slot's own cache, the pool's tokens, the descriptor, type and feedback
// memos (vk_exec_draw.c). A lookup that itself changes the state (it takes a released entry back for a slot registered
// since the release) leaves such a stamp naming the state it left, with a result that state would not give: the next
// release of that entry is later than the slot's registration, the slot is stale then (slot_resolve), and the kept
// result would hand out the released entry, whose storage the game may be unmapping. So the state such a lookup
// leaves loses its remembered generation (tex_gen_flip): it gets a new one when the bucket is next in it, and the
// stamp never matches again.
static int in_lookup;

static uint32_t gs_at(uint32_t b) {
    return (uint32_t)(((bsig[b] ^ ((uint64_t)b << 32 | bepoch[b])) * 0x9E3779B97F4A7C15ull) >> 51);
}

static void tex_gen_bump(uint64_t addr) {
    n_bumps++;
    bump_count[agen_idx(addr)]++;
    if (!++tex_gen) tex_gen = 1;
    slots_gen++;
    uint32_t b = agen_idx(addr);
    bepoch[b]++;
    __atomic_store_n(&agen[b], ++agen_top[b], __ATOMIC_RELEASE);
    gs[gs_at(b)] = (typeof(gs[0])){bsig[b], b, bepoch[b], agen[b], 1};
    dirty_push(DIRTY_BUCKET | b);
}

// NX2NAVI_TEX_GEN_UNDO (default 1; 0: every release and take-back is a new generation). Ocarina finalizes and
// initializes transient textures all through a frame: in a large town about 40,000 releases and as many take-backs
// per 3,600 submissions, each a bump of its address bucket, and the buckets with the most slots (1,300 registered over
// one address) were the ones bumped most. The texture pool refresh refilled about 6,000 slots per submission for it.
// A release or a take-back changes one entry's released flag and nothing else, so it moves the bucket between states
// it has usually been in before: the textures the game keeps released and takes back for a moment, and those it
// releases and takes straight back. The bucket then gets the generation that state had, and whatever was resolved in
// that state counts as current again: the pool's tokens, the descriptor memo and the slots' own cached entries. A
// state seen for the first time gets a new generation (agen_top), and any other change starts a new epoch, so a
// generation never stands for two states. The global generations still move, so their readers look, and find the
// tokens equal. plain: the take-back of an entry that was superseded or overwritten while released changes more than
// the flag, and is a change like any other.
// One input of slot_resolve is not in the state: the stale rule reads the slot's finalized flag, which a release sets
// on the slots registered with its descriptor and a registration clears. A slot is stale at every later release once
// it is at one, so what it resolves to in a released state stays right; the one that is not stale takes the entry
// back, which is the lookup-made change in_lookup deals with.
static void tex_gen_flip(Tex *e, int plain) {
    static int on = -1;
    static uint64_t uids;
    if (on < 0) on = rt_knob("TEX_GEN_UNDO", "1") == 1;
    if (!e->uid) {
        uint64_t z = ++uids * 0x9E3779B97F4A7C15ull;
        z = (z ^ z >> 30) * 0xBF58476D1CE4E5B9ull, z = (z ^ z >> 27) * 0x94D049BB133111EBull;
        e->uid = (z ^ z >> 31) | 1;
    }
    uint32_t b = agen_idx(e->key.addr);
    if (in_lookup) {   // see in_lookup: the state this lookup leaves is not to get its generation again
        typeof(gs[0]) *m0 = &gs[gs_at(b)];
        if (m0->valid && m0->b == b && m0->epoch == bepoch[b] && m0->sig == bsig[b]) m0->valid = 0;
    }
    bsig[b] ^= e->uid;
    if (!on || plain) {
        tex_gen_bump(e->key.addr);
        return;
    }
    if (!++tex_gen) tex_gen = 1;
    slots_gen++;
    typeof(gs[0]) *m = &gs[gs_at(b)];
    if (m->valid && m->b == b && m->epoch == bepoch[b] && m->sig == bsig[b]) {
        n_undone++;
        __atomic_store_n(&agen[b], m->gen, __ATOMIC_RELEASE);
    } else {
        n_bumps++;
        bump_count[b]++;
        __atomic_store_n(&agen[b], ++agen_top[b], __ATOMIC_RELEASE);
        *m = (typeof(*m)){bsig[b], b, bepoch[b], agen[b], 1};
    }
    dirty_push(DIRTY_BUCKET | b);
}

// Slot groups: the GPU-written slots of one address bucket that share a descriptor hash (TexSlot.khash) resolve alike
// under the same address and entry generations, as the texture pool's memo has it (vk_exec_draw.c pool_fill). Ocarina
// keeps up to ~400 descriptors of each transient render target registered over its storage, and the fullest bucket,
// 1,281 slots, moves 8 times a submission in Kokiri Forest: 12,800 of the 17,600 slots a submission's dirty walks
// refilled held their views already. The dirty walk can hand each group to the pool whole (vk_texture_dirty_slots_locked's
// gfn), which leaves its members alone when their resolution did not change (NX2NAVI_POOL_GROUP). A slot is in its
// bucket's own list (khash 0: a CPU-written texture) or in its group's member list, through the same links. A slot that
// joins a group goes to its tail and leaves the group's stamp as it was: its registration put it on the dirty ring, so
// the walk that follows refills it on its own, and the head, whose state the pool tests, is a member from before. (The
// game's 118 registrations a submission cleared the stamps of the groups they joined, and the walk at a submission's
// start went member by member as before: 11,300 of 11,550 slots.)
typedef struct {
    TexKey texture;
    view_t view;
    uint64_t size, layer_size;
    uint64_t pool_owner;
    uint32_t align, layers, bpb, tile_h, tile_d, pool_flags;
    uint8_t has_view, finalized, pad[6];
} GrpKey;
typedef struct { VkSlotGroup pub; GrpKey key; int32_t gnext, gprev, tail; uint32_t bucket; } SlotGroup;
static SlotGroup *grp;
static int ngrp, cgrp, grp_free = -1, ngrp_live;
static uint64_t n_grouped;               // slots in groups
static int32_t bucket_ghead[AGEN_N];     // per bucket: its first group (-1: none; set with the lists)
static int32_t *slot_grp;                // per slot id: its group, -1 none
static nvn_hmap grp_by = {.klen = sizeof(GrpKey)};   // -> group + 1
static uint64_t group_incarnation;
static void make_key(const tex_t *t, TexKey *k);
static GrpKey group_key(const TexSlot *s) {
    GrpKey key={0};
    make_key(&s->t,&key.texture);
    if(s->has_view){key.view=s->v;memset(key.view.pad1,0,sizeof key.view.pad1);}
    key.size=s->t.L.size;key.layer_size=s->t.L.layer_size;
    key.pool_owner=s->pool_owner;
    key.align=s->t.L.align;key.layers=s->t.L.layers;key.bpb=s->t.L.bpb;
    key.tile_h=s->t.L.tileH;key.tile_d=s->t.L.tileD;key.pool_flags=s->t.pool_flags;
    key.has_view=s->has_view;key.finalized=s->finalized;
    return key;
}

static int grp_get(uint64_t kh, uint32_t b, const TexSlot *slot) {
    GrpKey k = group_key(slot);
    void *v = nvn_hm_get(&grp_by, &k);
    if (v) return (int)((intptr_t)v - 1);
    int g;
    if (grp_free >= 0) {
        g = grp_free, grp_free = grp[g].gnext;
    } else {
        if (ngrp == cgrp) {
            int n = cgrp ? cgrp * 2 : 1024;
            SlotGroup *p = realloc(grp, sizeof *p * (size_t)n);
            if (!p) rt_fatal("vk: out of memory for texture slot groups");
            grp = p, cgrp = n;
        }
        g = ngrp++;
    }
    SlotGroup *G = &grp[g];
    memset(G, 0, sizeof *G);
    if(group_incarnation==UINT64_MAX)rt_fatal("vk: texture group identity exhausted");
    G->pub.incarnation=++group_incarnation;G->key=k;
    G->pub.kh = kh, G->pub.head = G->tail = -1, G->bucket = b;
    G->gprev = -1, G->gnext = bucket_ghead[b];
    if (G->gnext >= 0) grp[G->gnext].gprev = g;
    bucket_ghead[b] = g;
    nvn_hm_put(&grp_by, &k, (void *)(intptr_t)(g + 1));
    ngrp_live++;
    return g;
}

static void grp_drop(int g) {
    SlotGroup *G = &grp[g];
    nvn_hm_del(&grp_by, &G->key);
    if (G->gprev >= 0) grp[G->gprev].gnext = G->gnext;
    else bucket_ghead[G->bucket] = G->gnext;
    if (G->gnext >= 0) grp[G->gnext].gprev = G->gprev;
    G->pub.kh = 0, G->pub.head = G->tail = -1, G->pub.n = 0, G->pub.stamp = 0;
    G->pub.incarnation=0;G->pub.association=0;
    G->gnext = grp_free, grp_free = g;
    ngrp_live--;
}

// Places slot id in bucket b: at the tail of its group when it has a descriptor hash, else at the head of the bucket's
// own list (the lists exist once a slot was registered: vk_texture_register).
static void slot_unplace(int id) {
    if (slot_prev[id] != -2) {   // out of its old list
        int32_t g = slot_grp[id];
        int32_t *head = g >= 0 ? &grp[g].pub.head : &bucket_head[slot_bucket[id]];
        if (slot_prev[id] >= 0) slot_next[slot_prev[id]] = slot_next[id];
        else *head = slot_next[id];
        if (slot_next[id] >= 0) slot_prev[slot_next[id]] = slot_prev[id];
        else if (g >= 0) grp[g].tail = slot_prev[id];
        slot_grp[id] = -1;
        if (g >= 0) {
            n_grouped--;
            if (!--grp[g].pub.n) grp_drop(g);
        }
    }
    slot_prev[id] = -2;
    slot_next[id] = -1;
}

static void slot_place(int id, uint32_t b, uint64_t kh) {
    slot_unplace(id);
    slot_bucket[id] = (uint16_t)b;
    if (kh) {
        int g = grp_get(kh, b, &tslots[id]);   // may move grp
        SlotGroup *G = &grp[g];
        slot_grp[id] = g;
        G->pub.n++, n_grouped++;
        slot_next[id] = -1;
        slot_prev[id] = G->tail;
        if (G->tail >= 0) slot_next[G->tail] = id;
        else G->pub.head = id;
        G->tail = id;
        return;
    }
    slot_prev[id] = -1;
    slot_next[id] = bucket_head[b];
    if (bucket_head[b] >= 0) slot_prev[bucket_head[b]] = id;
    bucket_head[b] = id;
}

// Finalization changes selector behavior even when descriptor bytes match. Rekey those registrations together;
// only a subsequently resolved live DIRECT selection can acquire a group association. Existing native descriptor
// publications keep their independent image lifetime while the old association is invalidated by the address token.
static void group_finalize_slot(int id) {
    if (slot_grp && slot_grp[id] >= 0) {
        slot_place(id, agen_idx((uintptr_t)tslots[id].t.mem), tslots[id].khash);
    }
}
VkSlotGroup *vk_texture_group_locked(int g) { return &grp[g].pub; }
int vk_texture_group_member_locked(int g, uint64_t incarnation, int id) {
    if(g<0 || g>=ngrp || !incarnation || grp[g].pub.incarnation!=incarnation ||
       id<0 || id>=ntslots || !tslots[id].used || slot_grp[id]!=g)return 0;
    GrpKey key=group_key(&tslots[id]);
    return !memcmp(&key,&grp[g].key,sizeof key);
}
int vk_texture_group_next_locked(int id) { return slot_next[id]; }
void vk_texture_groups_unstamp_locked(void) {
    for (int g = 0; g < ngrp; g++) grp[g].pub.stamp = 0;
}

uint64_t vk_texture_dirty_pos_locked(void) { return ndirty; }

// A bucket listed several times since *pos is walked once a round: the walk reads its slots' tokens after every change
// listed before the round began (the lock is held). Changes the walk itself makes (an entry a lookup created) are the
// next round's. A bucket's slot groups go to gfn when given, else their members to fn.
int vk_texture_dirty_slots_locked(uint64_t *pos, void (*fn)(int id, void *arg), void (*gfn)(int g, void *arg), void *arg) {
    if (!slot_next || ndirty - *pos > DIRTY_N) {
        *pos = ndirty;
        return 0;
    }
    static uint32_t seen[AGEN_N], round;
    for (uint64_t q = *pos; q < ndirty;) {
        uint64_t end = ndirty;
        if (!++round) memset(seen, 0, sizeof seen), round = 1;
        for (; q < end; q++) {
            uint32_t x = dirty[q % DIRTY_N];
            if (x & DIRTY_BUCKET) {
                uint32_t b = x & ~DIRTY_BUCKET;
                if (seen[b] == round) continue;
                seen[b] = round;
                for (int32_t id = bucket_head[b]; id >= 0; id = slot_next[id]) fn(id, arg);
                for (int32_t g = bucket_ghead[b]; g >= 0; g = grp[g].gnext) {   // the walk registers nothing
                    if (gfn) gfn(g, arg);
                    else for (int32_t id = grp[g].pub.head; id >= 0; id = slot_next[id]) fn(id, arg);
                }
            } else {
                fn((int)x, arg);
            }
        }
    }
    *pos = ndirty;
    return 1;
}

static volatile int32_t tex_ready;
static void tex_init(void *p) {
    (void)p;
    __atomic_store_n(&tex_ready, 1, __ATOMIC_RELEASE);
    return;
}
// NX2NAVI_LOCK_TIME: the outermost hold of the lock is timed from here, and one over 1 ms is reported with the code
// that took it (perf_lock_hold); lock is not inlined so that its return address names that code.
static uint64_t hold_t0;
static void *hold_site;
__attribute__((noinline)) static void lock(void) {
    if (!__atomic_load_n(&tex_ready, __ATOMIC_ACQUIRE)) plat_once(&tex_once, tex_init, NULL);
    plat_rmutex_lock_at(&tex_lock, __builtin_return_address(0));
    if (tex_lock.depth == 1 && perf_lock_holds_on()) hold_t0 = plat_now_ns(), hold_site = __builtin_return_address(0);
}
static void unlock(void) {
    if (tex_lock.depth == 1 && hold_t0) {
        uint64_t d = plat_now_ns() - hold_t0;
        hold_t0 = 0;
        if (d > 1000000) perf_lock_hold(hold_site, d);
    }
    plat_rmutex_unlock(&tex_lock);
}

static uint32_t umax(uint32_t a, uint32_t b) { return a > b ? a : b; }
static uint32_t umin(uint32_t a, uint32_t b) { return a < b ? a : b; }
static uint32_t mip(uint32_t v, unsigned lv) { return umax(v >> lv, 1); }

static void make_key(const tex_t *t, TexKey *k) {
    memset(k, 0, sizeof *k);
    k->addr = (uintptr_t)t->mem;
    k->d = t->d;
    k->has_layout = t->has_layout;
    memcpy(k->layout, t->layout, 8);
}

// Keys equal apart from the descriptor's swizzle selectors: the same storage, format and geometry.
static int same_but_swizzle(const TexKey *a, const TexKey *b) {
    TexKey x = *a, y = *b;
    x.d.swizzle_r = x.d.swizzle_g = x.d.swizzle_b = x.d.swizzle_a = 0;
    y.d.swizzle_r = y.d.swizzle_g = y.d.swizzle_b = y.d.swizzle_a = 0;
    return !memcmp(&x, &y, sizeof x);
}

// Whether a slot (key k) may follow entry p, another descriptor at the same storage, when the slot's own entry is
// released (slot_resolve). Ocarina's per-frame render targets share storage, so the live entry at an address is often
// a target of another size that the frame laid out there: an effect's 1130x86 strip over the 480x270 half-size
// lighting term at a 1280x720 scene. Followed, the compute pass that writes the term and the full-screen pass that
// reads it both got the strip's image, the term read back as zero over most of the screen and a jump attack's hit
// effect drew the right 44% of the scene black. A slot follows only an entry of its own size; block-compressed
// formats are left out of the test, as a GPU encoder renders their blocks through a smaller uncompressed view of the
// same storage. Counted in n_follow_refused.
static uint64_t n_follow_refused;
static int follow_size_matches(const Tex *p, const TexKey *k) {
    int bw1 = 1, bh1 = 1, bw2 = 1, bh2 = 1;
    nvn_fmt_bpb(p->key.d.format, &bw1, &bh1);
    nvn_fmt_bpb(k->d.format, &bw2, &bh2);
    if (bw1 > 1 || bh1 > 1 || bw2 > 1 || bh2 > 1) return 1;
    return p->key.d.width == k->d.width && p->key.d.height == k->d.height && p->key.d.depth == k->d.depth;
}
static int follow_size_ok(const Tex *p, const TexKey *k) {
    if (follow_size_matches(p, k)) return 1;
    if (n_follow_refused++ < 8)
        rt_log("vk: a texture slot at %#llx (%ux%u format %#x) did not follow a %ux%u texture at the same storage: "
               "its own image instead", (unsigned long long)k->addr, k->d.width, k->d.height, k->d.format,
               p->key.d.width, p->key.d.height);
    return 0;
}

// Textures whose content the CPU provides in pool memory. Display, compressible, zcull,
// depth, multisample and GPU-only storage stays GPU-owned.
// mirror_refused: NULL for such a texture, else the rule that leaves it out, in words for a log line.
static const char *mirror_refused(const tex_t *t) {
    if (!t->mem) return "no storage";
    if (nvn_gpu_only((uintptr_t)t->mem)) return "storage in the GPU-only address window";
    if (t->has_layout) return NULL;
    if (!(t->pool_flags & (NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_CPU_CACHED)))
        return "a pool the CPU has no access to";
    if (t->d.flags & (NVN_TEXTURE_FLAGS_DISPLAY | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_ADAPTIVE_ZCULL |
                      NVN_TEXTURE_FLAGS_DEPTH16_PREFER_FAST_CLEAR | NVN_TEXTURE_FLAGS_ZCULL_SUPPORT_STENCIL))
        return "texture flags (one of 0x1, 0x8, 0x80, 0x100, 0x400)";
    if (t->d.samples > 1) return "multisample";
    if (t->d.target == NVN_TEXTURE_TARGET_BUFFER) return "a buffer texture";
    if (t->d.format >= 0x31 && t->d.format <= 0x36) return "a depth or stencil format";
    return NULL;
}

static int tex_mirrored(const tex_t *t) { return !mirror_refused(t); }

static void log_limited(volatile int32_t *n, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void log_limited(volatile int32_t *n, const char *fmt, ...) {
    if (plat_inc32(n) > 16) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    rt_log("vk: %s", buf);
}

static void barrier(VkCommandBuffer cb, VkPipelineStageFlags2 src, VkAccessFlags2 sa, VkPipelineStageFlags2 dst,
                    VkAccessFlags2 da) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = src, .srcAccessMask = sa,
                           .dstStageMask = dst, .dstAccessMask = da};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}
#define ALL_RW VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT

// ---------------------------------------------------------------- images
static VkFormatFeatureFlags features_of(VkFormat f) {
    VkFormatProperties p;
    vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, f, &p);
    return p.optimalTilingFeatures;
}

// This proof belongs to the exact native image create recipe. These paths have no format list.
static int rgba8_linear_view_supported(const VkImageCreateInfo *image) {
    if (image->format != VK_FORMAT_R8G8B8A8_SRGB || image->imageType != VK_IMAGE_TYPE_2D ||
        image->tiling != VK_IMAGE_TILING_OPTIMAL || image->pNext ||
        !(image->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) || !(image->usage & VK_IMAGE_USAGE_SAMPLED_BIT) ||
        image->samples != VK_SAMPLE_COUNT_1_BIT ||
        !(features_of(image->format) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ||
        !(features_of(VK_FORMAT_R8G8B8A8_UNORM) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return 0;
    VkImageFormatProperties limits;
    return vkGetPhysicalDeviceImageFormatProperties(vk_ctx()->phys, image->format, image->imageType,
        image->tiling, image->usage, image->flags, &limits) == VK_SUCCESS &&
        (limits.sampleCounts & image->samples) && limits.maxMipLevels >= image->mipLevels &&
        limits.maxArrayLayers >= image->arrayLayers && limits.maxExtent.width >= image->extent.width &&
        limits.maxExtent.height >= image->extent.height && limits.maxExtent.depth >= image->extent.depth;
}

static VkImageAspectFlags aspect_of(const TexVkFormat *f) {
    VkImageAspectFlags a = 0;
    if (f->depth) a |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (f->stencil) a |= VK_IMAGE_ASPECT_STENCIL_BIT;
    return a ? a : VK_IMAGE_ASPECT_COLOR_BIT;
}

// Binds img into the pool memory behind its GPU address (physical pools, virtual pools through the page table) when
// the memory type, alignment and contiguous size allow; 0 otherwise.
// A depth / stencil image that needs more bytes than its NVN storage (guest_size) is not bound: AMD's RDNA2 driver
// (26.10.1) puts the depth compression metadata after the depth data, and above 1080p that tail lies over the next
// texture of the game's heap; each depth write then scrambled it (garbage band at the top, pink glow, blocks in the
// grass, a blue checkered scene in the menu). Colour images keep their place: the RX 9070 also sizes some of them
// above their storage, and nothing there showed that the GPU writes the excess.
static int format_compressed(VkFormat f) {   // vkCmdClearColorImage takes no block-compressed format
    return (f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) ||
           (f >= VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK && f <= VK_FORMAT_ASTC_12x12_SFLOAT_BLOCK);
}

// Image reuse (NX2NAVI_TEX_REUSE, default on): a GPU-only texture that needs an image of its own takes the image of a
// released entry made with the same parameters (ImgKey) instead of a new one, which then starts over as a new image
// would (init_image: undefined content, cleared). Ocarina places its per-frame render targets with a linear allocator
// behind small targets whose size follows an effect on screen (77x77 to 97x97), so every few frames the targets after
// them move to new addresses, new descriptors whose images were made again: vkCreateImage, the memory requirements and
// the binding of a dedicated allocation cost 8% of the replay in Kokiri Forest. The released entries of each parameter
// set are kept in a list, newest release first; create_tex takes the one nearest in address of those released at least
// two frames earlier, never during the current submission's replay, whose later parts may still use it, and an
// overwritten one (below) before any other.
static nvn_hmap reuse = {.klen = sizeof(ImgKey)};   // ImgKey -> the newest released reusable entry
static int tex_reuse = -1;
static uint64_t n_reused, n_reuse_new;   // since the last perf line: images taken from a released entry, made anew
static uint64_t n_restarts;              // superseded entries taken back (start_at)

// Moved render targets. Ocarina keeps about a thousand texture objects for its per-frame render targets and lays the
// targets out anew every frame with a linear allocator in one GPU-only pool. A target early in that layout changes its
// size with an effect on screen (811x811, then 778x778 a frame later in Kakariko Village), and every target after it
// then lies about 100 KB further on: eleven targets, 55 MiB of images, at new addresses in each frame the size
// changes, each a new entry with an image of its own, as few of them can lie in the pool memory itself (pool_fits).
// The game finalizes an old texture object only when it needs the object again, 90 to 300 frames later, and a
// descriptor in the texture pool goes on naming it, so the entries were neither released nor idle: after 6,000 frames
// of walking through the village 1,043 of them held 6.1 GiB of device memory, against 233 MiB in the targets still
// drawn, and once released they waited GPU_STALE_FRAMES more. A driver that charges device memory to the system's
// commit kept the commit low from then on, and the idle textures of the area went and came back (commit_evict).
//
// On the console those targets are views of one pool's memory: when another target is drawn over a target's bytes, its
// content is gone. overwrite_others says so here. When the GPU writes a texture in the GPU-only address window
// (nvn_gpu_only), each entry at another address whose storage overlaps it is marked overwritten and released as if
// the game had finalized it. Its image then goes to the next texture made with the same parameters (create_tex), or
// away OVERWRITTEN_KEEP presents later (drop_overwritten), or as early as an intact entry's while memory is short
// (reclaim_released). Left alone are an entry at the same address (start_at decides about those), an entry the written
// texture lies inside (a level or a layer of it, which a game draws through a texture of its own) and an entry
// written in this frame or the one before: two layouts that take turns within a frame keep their images. The mark
// goes when the game takes the entry back (entry_of).
// gwin: the entries this applies to (reusable, in the window), sorted by address; gwin_span: the largest storage size
// one of them had, which bounds how far below an address an overlapping entry can start.
#define OVERWRITE_FRAMES 2
#define OVERWRITTEN_KEEP PRESENTS(600)
static struct Tex **gwin;
static int ngwin, cgwin;
static uint64_t gwin_span;
static uint64_t n_overwritten, n_over_drops;   // since the last perf line: entries marked, dropped by drop_overwritten

static int gwin_lower(uint64_t a) {
    int lo = 0, hi = ngwin;
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (gwin[m]->key.addr < a) lo = m + 1;
        else hi = m;
    }
    return lo;
}

static void gwin_add(Tex *e) {
    if (ngwin == cgwin) {
        cgwin = cgwin ? 2 * cgwin : 256;
        if (!(gwin = realloc(gwin, sizeof *gwin * (size_t)cgwin))) rt_fatal("vk: out of memory for the render target list");
    }
    int i = gwin_lower(e->key.addr);
    memmove(gwin + i + 1, gwin + i, sizeof *gwin * (size_t)(ngwin - i));
    gwin[i] = e, ngwin++;
    if (e->t.L.size > gwin_span) gwin_span = e->t.L.size;
    e->in_gwin = 1;
}

static void gwin_remove(Tex *e) {
    if (!e->in_gwin) return;
    for (int i = gwin_lower(e->key.addr); i < ngwin && gwin[i]->key.addr == e->key.addr; i++)
        if (gwin[i] == e) {
            memmove(gwin + i, gwin + i + 1, sizeof *gwin * (size_t)(ngwin - i - 1));
            ngwin--;
            break;
        }
    e->in_gwin = 0;
}

static int tex_reuse_on(void) {
    if (tex_reuse < 0) {
        tex_reuse = cfg_bool("NX2NAVI_TEX_REUSE");
        rt_log("vk: texture image reuse %s (NX2NAVI_TEX_REUSE)", tex_reuse ? "on" : "off");
    }
    return tex_reuse;
}

static void destroy_tex(Tex *e);
static _Thread_local int tex_deferred;
static int pool_ctx;                // the texture pool refresh is looking slots up (vk_texture_pool_ctx)
static void content_image_forget(Tex *e);
static int content_early_prepare(Tex *e);
static uint64_t content_release(Tex *e, int reclaim);
static uint64_t content_retire(TextureMaterial *material);
static int content_write_begin(Tex *e, int preserve);
static uint64_t content_reclaim(uint64_t wanted, int live);
static uint64_t content_reclaim_in(uint64_t wanted, int live, uint32_t domain);
static int texture_reclaim_on_heap(VmaAllocation allocation, uint32_t domain) {
    if (!domain) return 1;
    RcAdmissionVector cost;
    return allocation && resource_core_vma_allocation_cost(allocation, &cost) == RC_ADMISSION_OK && cost.amount[domain];
}
static uint64_t content_drop_providers_pressure(uint64_t wanted, int preserve_reclaimable);
static void content_shutdown(void);
static void content_use(Tex *e);
static void content_use_image_add(TextureMaterialInstance *instance);
static void content_use_image_remove(TextureMaterialInstance *instance);
static void content_source_discard(Tex *e);
static int content_image_eligible(const Tex *e);
static int source_spans_init(Tex *e);
static void source_registration_release(Tex *e);
static void texture_registration_source_clear(Tex *e);
static Tex *texture_registration_source(const TexSlot *s);
static void texture_registration_source_dirty(Tex *e, void (*visit)(int, void *), void *arg);
static void slot_result_view(const TexSlot *s, const Tex *e, view_t *view, int *has_view);
static const TexSlot *texture_read_key_slot(VkTextureReadKey key);
static Tex *texture_read_key_source(const TexSlot *slot, VkImage expected);
static int source_access_matches(const Tex *e,RcRegistryHandle handle);
static int source_observe(Tex *e, const TextureSourceStamp *prior, TextureSourceObservation *out);
static void source_commit(Tex *e, const TextureSourceStamp *stamp, int same_contents);
static void tex_image_prepare(const Tex *e, uint64_t size);
static int source_permission_at(Tex *e, RcRegistryPosition position, RcRegistryReadObservation *out);
static int source_permission_current(Tex *e);
static const RcRegistrySourceAccess *source_access_anchor(const Tex *e) {
    return e->source_mapping ? e->source_mapping->access : &e->source_access;
}
static RcRegistryReadObservation source_latest_read(const Tex *e) {
    return e->source_mapping ? e->source_vector_read : rc_registry_source_access_permission(&e->source_access);
}
static uint64_t texture_owned_bytes(const Tex *e) { return e->material ? e->material->resident.bytes : e->bytes; }
// A normalized output can outlive its logical texture cache entry. The allocation and
// writer tickets move together to this record when the entry releases the old image.
struct NativeTextureOutput {
    Tex *entry;
    NativeTextureOutput *next;
    VkTexImage image;
    nvn_texdesc descriptor;
    TexVkFormat format;
    uint64_t guest_bytes, allocation_bytes;
    VmaAllocation allocation;
    RcRegistryWrite *holds;
    RcInterval *mapping;
    uint32_t hold_count, mapping_count;
    RcBackingId backing;
    int possible;
    RcBudgetTicket metadata;
};
static nvn_hmap alias_fragment_owners = {.klen = sizeof(VkImage)};
static NativeTextureOutput *detached_output_head, *detached_output_tail;
static uint64_t native_outputs_detached, native_outputs_destroyed;

static NativeTextureOutput *native_texture_output_create(void) {
    RcBudgetTicket metadata = {0};
    void *storage = NULL;
    if (vk_replay_metadata_allocate(sizeof(NativeTextureOutput), 1, RC_BUDGET_TEXTURE,
                                    &metadata, &storage) != VK_SUCCESS) return NULL;
    NativeTextureOutput *owner = storage;
    owner->metadata = metadata;
    return owner;
}

static void native_texture_output_drop(NativeTextureOutput *owner) {
    if (!owner) return;
    RcBudgetTicket metadata = owner->metadata;
    vk_replay_metadata_free(owner, &metadata);
}

static int native_texture_output_reserve(Tex *e) {
    if (e->native_output) return 1;
    if (!e->alloc || e->bound_to || e->pin_owned || e->material || !e->pub.image) return 0;
    NativeTextureOutput *owner = native_texture_output_create();
    if (!owner) return 0;
    owner->entry = e;
    e->native_output = owner;
    return 1;
}

static void native_texture_output_publish(Tex *e) {
    if (e->alias_fragment_owner) return;
    if (!e->native_output || nvn_hm_put(&alias_fragment_owners, &e->pub.image, e->native_output))
        rt_fatal("vk: duplicate or unreserved native texture output");
    e->alias_fragment_owner = 1;
}

static void native_texture_output_unpublish(VkImage image, NativeTextureOutput *owner) {
    if (nvn_hm_get(&alias_fragment_owners, &image) == owner)
        nvn_hm_del(&alias_fragment_owners, &image);
}

// A draw or descriptor use retains the placement independently. These operations manage
// discoverability and lifetime as a current normalized producer, even without any reader.
static int native_texture_output_transfer(Tex *e) {
    NativeTextureOutput *owner = e->native_output;
    if (!owner || (!owner->possible && !e->alias_fragment_owner) || !e->image_mapped_holds) return 0;
    if (owner->entry != e || !e->alloc || e->bound_to || e->material || e->pin_owned ||
        !e->image_private_mapping || !e->image_private_mapping_count ||
        e->image_private_mapping_count != e->image_mapped_hold_count)
        rt_fatal("vk: invalid independently placed native texture owner");
    owner->entry = NULL;
    owner->image = e->pub;
    owner->descriptor = e->t.d;
    owner->format = e->f;
    owner->guest_bytes = e->t.L.size;
    owner->allocation_bytes = e->bytes;
    owner->allocation = e->alloc;
    owner->holds = e->image_mapped_holds;
    owner->hold_count = e->image_mapped_hold_count;
    owner->mapping = e->image_private_mapping;
    owner->mapping_count = e->image_private_mapping_count;
    // Device image intervals normally come from one physical provider. Require the whole vector
    // to name that same exact incarnation before using backing reclamation as the retirement proof.
    const uint64_t backing = owner->mapping[0].range.backing;
    owner->backing.id = backing;
    for (uint32_t i = 1; i < owner->mapping_count; ++i)
        if (owner->mapping[i].range.backing != backing) { owner->backing.id = 0; break; }
    if (detached_output_tail) detached_output_tail->next = owner;
    else detached_output_head = owner;
    detached_output_tail = owner;
    __atomic_fetch_add(&native_outputs_detached, 1, __ATOMIC_RELEASE);
    e->alloc = NULL;
    e->image_private_mapping = NULL;
    e->image_private_mapping_count = 0;
    e->image_mapped_holds = NULL;
    e->image_mapped_hold_count = 0;
    e->native_output = NULL;
    e->alias_fragment_owner = 0;
    return 1;
}

static void native_texture_output_destroyed(void *unused) {
    (void)unused;
    __atomic_fetch_add(&native_outputs_destroyed, 1, __ATOMIC_RELEASE);
}

static void native_texture_output_retire(NativeTextureOutput *owner) {
    native_texture_output_unpublish(owner->image.image, owner);
    free(owner->holds);
    free(owner->mapping);
    const int captured = vk_mem_image_held(owner->image.image);
    vk_exec_image_gone(owner->image.image);
    vk_defer_image_notify(owner->image.image, owner->allocation, owner->allocation_bytes,
                          native_texture_output_destroyed, NULL);
    if (captured) vk_exec_texture_publications_request_reclaim();
    native_texture_output_drop(owner);
}

// Recheck a bounded rotating frontier. A positive disposal consumes the exact original
// normalized holds, without creating a new guest write or unlinking an earlier submitted reader.
static void native_texture_output_collect(unsigned limit) {
    NativeTextureOutput *last = detached_output_tail;
    RcRegistry *registry = rc_registry_runtime();
    while (limit-- && detached_output_head) {
        NativeTextureOutput *owner = detached_output_head;
        detached_output_head = owner->next;
        if (!detached_output_head) detached_output_tail = NULL;
        owner->next = NULL;
        const int stop = owner == last;
        const uint64_t image = (uint64_t)(uintptr_t)owner->image.image;
        const RcRegistryResult result = vk_mem_device_backing_reclaimed(&owner->backing) ?
            rc_registry_native_image_discard_reclaimed(registry, image, owner->backing.id, owner->holds, owner->hold_count) :
            rc_registry_native_image_discard_superseded(registry, image, owner->holds, owner->hold_count);
        if (result == RC_REGISTRY_OK) {
            native_texture_output_retire(owner);
        } else {
            if (detached_output_tail) detached_output_tail->next = owner;
            else detached_output_head = owner;
            detached_output_tail = owner;
        }
        if (stop) break;
    }
}
static nvn_hmap bound_alias_owners = {.klen = sizeof(VkImage)};

static void bound_alias_forget(Tex *e) {
    if (!e->bound_alias_whole) return;
    if (nvn_hm_del(&bound_alias_owners, &e->pub.image) != e)
        rt_fatal("vk: live bound texture owner changed");
    e->bound_alias_whole = 0;
}

static void alias_fragment_forget(Tex *e) {
    free(e->alias_full_demand);
    e->alias_full_demand = NULL;
    e->alias_full_count = 0;
    free(e->alias_plane_demand);
    e->alias_plane_demand = NULL;
    e->alias_plane_count = 0;
    bound_alias_forget(e);
    if (e->alias_fragment_owner) {
        if (!e->native_output || nvn_hm_get(&alias_fragment_owners, &e->pub.image) != e->native_output)
            rt_fatal("vk: native alias fragment owner changed");
        native_texture_output_unpublish(e->pub.image, e->native_output);
        e->alias_fragment_owner = 0;
    }
    native_texture_output_drop(e->native_output);
    e->native_output = NULL;
}

static const RcInterval *image_backing_intervals(const Tex *e, uint32_t *count) {
    if (e->image_device_count) {
        *count = e->image_device_count;
        return e->image_device_intervals;
    }
    if (e->image_private_mapping_count) {
        *count = e->image_private_mapping_count;
        return e->image_private_mapping;
    }
    return mem_backing_intervals(e->image_host_backing, count);
}

static void image_holds_end(Tex *e) {
    if (!e->image_mapped_holds) return;
    RcRegistry *registry = rc_registry_runtime();
    // A layout-copy may omit padding/levels. This retirement proves that the old owner cannot authorize a
    // typed binding, and leaves foreign coverage until an adapter proves an exact CPU-visible byte interval.
    if (rc_registry_image_hold_release_extents(registry, e->image_mapped_holds,
                                              e->image_mapped_hold_count, 0) != RC_REGISTRY_OK)
        rc_registry_fail_closed(registry);
    free(e->image_mapped_holds);
    e->image_mapped_holds = NULL;
    e->image_mapped_hold_count = 0;
}

static void storage_host_init_drop(Tex *);
static void storage_host_init_capture(Tex *, RcRegistryPosition);

static int image_owner_replaced(Tex *e, VkImage next) {
    // Range authority can outlive a particular allocation. Revoke its typed association before replacement,
    // including a detach to NULL, so later Vulkan handle recycling cannot resurrect the old physical identity.
    if (e->pub.image == next) return 0;
    e->sample_general_revision = 0;
    e->host_storage_init = 0;
    storage_host_init_drop(e);
    const int retained = native_texture_output_transfer(e);
    e->native_write = (RcRegistryPosition){0};
    if (e->image_authority.id) rc_registry_image_hold_forget(rc_registry_runtime(), e->image_authority);
    image_holds_end(e);
    if (e->pub.image) {
        free(e->image_device_intervals);
        e->image_device_intervals = NULL;
        e->image_device_count = 0;
        alias_fragment_forget(e);
        free(e->image_private_mapping);
        e->image_private_mapping = NULL;
        e->image_private_mapping_count = 0;
    }
    return retained;
}

// Why an entry was destroyed (drop_tex), in the order of drop_names.
enum { DROP_NONE, DROP_MAX, DROP_CAP, DROP_COMMIT, DROP_VRAM, DROP_IDLE_VRAM, DROP_IDLE_COMMIT, DROP_DISUSE,
       DROP_OVERWRITTEN, DROP_REPLACED, DROP_REUSED, DROP_RANGE, DROP_EXACT, DROP_SHUTDOWN, DROP_N };
static void drop_tex(Tex *e, int why);
// How an entry's content started (start_at; Tex.og_start), in the order of start_names.
enum { START_NEW, START_UPLOAD_LIVE, START_COPY_LIVE, START_COPY_RELEASED, START_EMPTY_LIVE, START_EMPTY_RELEASED,
       START_COPY_GONE, START_FILL, START_N };
// What put content into the image of an entry the CPU does not write (Tex.had); a GPU write is pub.gpu_owned.
enum { HAD_COPY = 1, HAD_TEXELS = 2, HAD_FILL = 4 };

// ---- split fill (NX2NAVI_TEX_SPLIT_FILL, tex_split_fill in nx2navi.ini: 1 the default, 0 off, 2 filled once)
// Two descriptors can name one storage the CPU writes: a texture whose content the cache takes from the CPU
// (tex_mirrored), and a second one with a texture flag for which tex_mirrored refuses. The second has no upload of its
// own: its slot shows the first one's image for as long as that entry is live (slot_resolve). Once the first is
// released, a lookup of the second's slot makes the second an entry of its own (entry_of), start_at destroys the
// released first one, and the new image has nothing to start from: cleared, never uploaded, and from then on what
// the slot shows, also after the first descriptor is registered again and gets a new entry beside it. On the console
// both descriptors read the same bytes. tex_probe.c test_split makes the sequence and reads the image back: zeros.
//
// With split fill, a new entry the CPU does not write, at storage the CPU can see, starts with those bytes:
//  - by a copy on the GPU from the released CPU-written entry start_at is about to destroy, when that image holds the
//    storage as it is now (uploaded, and no write since its last check) or content the GPU wrote, and
//    alias_compatible allows;
//  - else from the storage itself, uploaded as a CPU-written texture's is (upload).
// With 1 the image then follows the storage as a CPU-written one's does (from_storage: make_fresh, the pool's list)
// until the GPU or WriteTexels writes it. The texture pool refresh makes such an entry also for a slot whose descriptor
// the game has let go of, long before the next texture's bytes arrive in that memory, and when both descriptors are
// registered again the slot finds that entry: filled once (2), it shows the texture that was there before.
// Left out: depth, stencil and multisample images, buffer textures, pools the CPU has no access to, storage over
// SPLIT_FILL_MAX, and an entry made with a released entry's image, whose first transition is recorded at the replay's
// position, after the upload batch (init_new); so create_tex gives an entry that is to be filled a new image. Nothing
// is filled where a live entry at the address holds content the GPU wrote (that is what the new one should show, and
// start_at copies it when it can), nor with NX2NAVI_TEX_ALIAS off.
//
// What follows the storage also takes what a stale descriptor's entry does not need: an entry made for a slot the game
// let go of is uploaded again whenever its pages are written, by the next textures loaded into that memory, read in
// its own format. The perf line counts those ("filled again after a write"); 2 does without them.
//
// What it costs: an upload (a copy out of the storage, a decode for ASTC) for each such entry that finds no image to
// copy from, where the image was only cleared before. A render target in a CPU pool that the game makes anew often
// pays that every time and no longer takes a released entry's image; the perf line counts the fills, their bytes and
// their time. Until the GPU first writes it, its storage is also checked for writes once a submission.
// What it can show: the bytes in the storage, whatever they are. For a render target that is the last picture the
// game or a write-back left there, where the image was zero before: a pass that reads a new target before anything
// drew into it sees that older picture instead of nothing.
#define SPLIT_FILL_MAX ((uint64_t)32 << 20)
static int split_mode = -1;
// since the last perf line: entries started by a copy from the released entry they replace, filled from storage (with
// the bytes and the time), filled again after a write; left empty for a reused image, for their size
static uint64_t n_split_copy, n_split_fill, n_split_bytes, n_split_ns, n_split_refill, n_split_reused, n_split_big;
static uint64_t split_total[2];   // copies and fills so far (vk_texture_split_counts)

static int split_fill_mode(void) {
    if (split_mode < 0) {
        int v = cfg_int("NX2NAVI_TEX_SPLIT_FILL");
        split_mode = v == 0 ? 0 : v == 2 ? 2 : 1;
        rt_log("vk: a texture the CPU does not write, made at storage the CPU writes, %s (NX2NAVI_TEX_SPLIT_FILL=%d)",
               !split_mode ? "starts empty" : split_mode == 2 ? "starts with the storage's bytes, once"
                                                             : "starts with the storage's bytes and follows them", split_mode);
    }
    return split_mode;
}

// A test's hook (tex_probe.c): the mode from here on, and the copies and fills made so far.
void vk_texture_split_fill_set(int mode) { split_mode = mode; }
void vk_texture_split_counts(uint64_t *copies, uint64_t *fills) { *copies = split_total[0], *fills = split_total[1]; }

// Whether split fill gives a new entry for t its storage's bytes, apart from the size (SPLIT_FILL_MAX).
static int split_wants(const tex_t *t, const TexVkFormat *f) {
    if (!split_fill_mode() || !t->mem || nvn_gpu_only((uintptr_t)t->mem) || tex_mirrored(t)) return 0;
    if (!(t->pool_flags & (NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_CPU_CACHED))) return 0;
    if (f->depth || f->stencil || t->d.samples > 1 || t->d.target == NVN_TEXTURE_TARGET_BUFFER) return 0;
    int bw, bh;
    return nvn_fmt_bpb(t->d.format, &bw, &bh) != 0;
}

// Whether e's image takes its content from the storage: a texture the CPU writes, or one split fill fills.
static int from_storage(const Tex *e) { return e->pub.mirrored || e->sfill == 1 || (e->sfill == 2 && !e->uploaded); }

// Whether an image with these requirements can lie in the pool memory at e's address (*sp: that memory).
static int pool_fits(VkCtx *c, const Tex *e, const VkMemoryRequirements *req, uint64_t guest_size, VkMemSpan *sp) {
    if ((e->f.depth || e->f.stencil) && req->size > guest_size) return 0;
    if (!req->size) return 0;   // an image the device could not lay out (image_size)
    if (!vk_mem_lookup(e->pub.addr, req->size, sp) || !sp->alloc || sp->alloc_offset % req->alignment) return 0;
    VmaAllocationInfo info;
    vmaGetAllocationInfo(c->vma, sp->alloc, &info);
    return req->memoryTypeBits >> info.memoryType & 1;
}

// The memory requirements of each parameter set (ImgKey) an image was made with; images made with the same parameters
// have the same requirements. With them create_tex makes no image that pool_fits would turn down: Ocarina's moving
// render targets mostly miss the device's alignment, and making the image only to read its requirements
// (vkGetImageMemoryRequirements does most of the driver's layout work) cost 5% of the replay in Kokiri Forest.
static nvn_hmap img_reqs = {.klen = sizeof(ImgKey)};   // ImgKey -> VkMemoryRequirements (malloc'd)
static uint64_t n_bind_skips;   // since the last perf line
#define DEDICATED_MIN ((VkDeviceSize)32 << 20)   // create_tex: images this large get memory of their own

static VkMemImageAliasPlacement bind_pool_memory(VkCtx *c, Tex *e, const VkImageCreateInfo *create,
    uint64_t guest_size, VkImage *image, VkResult *native_failure) {
    const VkMemoryRequirements *cached = nvn_hm_get(&img_reqs, &e->ik);
    VkMemoryRequirements requirements;
    if (cached) requirements = *cached;
    else {
        *native_failure = vkCreateImage(c->device, create, NULL, image);
        if (*native_failure != VK_SUCCESS) {
            *image = VK_NULL_HANDLE;
            return VK_MEM_IMAGE_ALIAS_FAILED;
        }
        vkGetImageMemoryRequirements(c->device, *image, &requirements);
        VkMemoryRequirements *saved = malloc(sizeof *saved);
        if (!saved) rt_fatal("vk: out of memory");
        *saved = requirements;
        nvn_hm_put(&img_reqs, &e->ik, saved);
    }
    VkMemSpan span;
    if (!pool_fits(c, e, &requirements, guest_size, &span)) {
        if (cached) n_bind_skips++;
        return VK_MEM_IMAGE_ALIAS_FAILED;
    }
    RcInterval *mapping = NULL;
    const uint32_t count = vk_mem_device_intervals(&span, e->pub.addr, requirements.size, &mapping);
    if (!count) return VK_MEM_IMAGE_ALIAS_STALE;
    VkMemImageAliasPlacement outcome = VK_MEM_IMAGE_ALIAS_DIRECT;
    if (!*image) {
        outcome = vk_mem_image_alias_preplacement(e->pub.addr, &requirements, &span, mapping, count);
        if (outcome == VK_MEM_IMAGE_ALIAS_DIRECT) {
            *native_failure = vkCreateImage(c->device, create, NULL, image);
            if (*native_failure != VK_SUCCESS) {
                *image = VK_NULL_HANDLE;
                outcome = VK_MEM_IMAGE_ALIAS_FAILED;
            } else {
                VkMemoryRequirements actual;
                vkGetImageMemoryRequirements(c->device, *image, &actual);
                if (actual.size != requirements.size || actual.alignment != requirements.alignment ||
                    actual.memoryTypeBits != requirements.memoryTypeBits) outcome = VK_MEM_IMAGE_ALIAS_STALE;
            }
        }
    }
    if (outcome == VK_MEM_IMAGE_ALIAS_DIRECT)
        outcome = vk_mem_bind_image_alias(*image, e->pub.addr, &requirements, &span, mapping, count, native_failure);
    if (outcome == VK_MEM_IMAGE_ALIAS_DIRECT &&
        !vk_mem_image_alias_current(*image, e->pub.addr, requirements.size, span.alloc, mapping, count))
        outcome = VK_MEM_IMAGE_ALIAS_STALE;
    if (outcome == VK_MEM_IMAGE_ALIAS_DIRECT) {
        e->bound_to = span.alloc;
        e->image_device_size = requirements.size;
        e->image_device_intervals = mapping;
        e->image_device_count = count;
        return outcome;
    }
    free(mapping);
    if (outcome == VK_MEM_IMAGE_ALIAS_PRIVATE_PRESERVE) {
        // The selected physical provider is the same one used for the footprint decision.
        e->image_private_mapping_count = vk_mem_device_intervals(&span, e->pub.addr, guest_size,
                                                                 &e->image_private_mapping);
        if (!e->image_private_mapping_count) return VK_MEM_IMAGE_ALIAS_STALE;
        e->pub.preserve_pool_bytes = 1;
    }
    return outcome;
}

static void img_key_of(const VkImageCreateInfo *ci, ImgKey *k) {
    memset(k, 0, sizeof *k);
    k->flags = ci->flags, k->type = ci->imageType, k->format = ci->format, k->w = ci->extent.width;
    k->h = ci->extent.height, k->d = ci->extent.depth, k->levels = ci->mipLevels, k->layers = ci->arrayLayers;
    k->samples = ci->samples, k->usage = ci->usage;
}

// agl's BC4 encoder draws a BC texture's blocks through an RGBA16UI view, one texel per 8-byte block.
// Vulkan does it with an uncompressed
// view of a BLOCK_TEXEL_VIEW_COMPATIBLE image; EXTENDED_USAGE lets the BC image carry the COLOR_ATTACHMENT usage that
// only such views support. Whether the device takes that combination for this format and shape:
static int block_views_ok(const VkImageCreateInfo *ci) {
    VkPhysicalDeviceImageFormatInfo2 fi = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                                           .format = ci->format, .type = ci->imageType, .tiling = ci->tiling,
                                           .usage = ci->usage, .flags = ci->flags};
    VkImageFormatProperties2 p = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
    if (vkGetPhysicalDeviceImageFormatProperties2(vk_ctx()->phys, &fi, &p) != VK_SUCCESS) return 0;
    const VkImageFormatProperties *q = &p.imageFormatProperties;
    return ci->extent.width <= q->maxExtent.width && ci->extent.height <= q->maxExtent.height &&
           ci->extent.depth <= q->maxExtent.depth && ci->mipLevels <= q->maxMipLevels &&
           ci->arrayLayers <= q->maxArrayLayers;
}

// The memory the device wants for an image made from ci: 0 when it cannot lay it out. RADV on GFX9 (Vega, Renoir)
// hands back a 0-byte image for a mipmapped block-compressed 3D image at least as deep as it is wide in blocks, with
// COLOR_ATTACHMENT usage and no STORAGE: that usage asks for a thin 3D layout (Mesa radv_image.c), for which the GFX9
// address library has no swizzle mode left (gfx9addrlib.cpp), and the error is dropped; VMA then refuses the 0-byte
// allocation. The format properties call it supported, so only the size shows it.
static VkDeviceSize image_size(const VkImageCreateInfo *ci) {
    VkDeviceImageMemoryRequirements q = {.sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS, .pCreateInfo = ci};
    VkMemoryRequirements2 r = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
    vkGetDeviceImageMemoryRequirements(vk_ctx()->device, &q, &r);
    return r.memoryRequirements.size;
}

// UNDEFINED -> GENERAL; new depth / stencil images start cleared (LAS textures.c: the game copies depth
// without stencil, and the stencil of those images must not be whatever the memory held).
// A reused image (create_tex) was another texture's: the transition waits for every earlier command, which may still
// read or write it.
enum { HOST_STORAGE_ZERO = 1, HOST_STORAGE_COW = 2 };

static void init_image(Tex *e, VkCommandBuffer cb) {
    e->sample_general_revision = 0;
    e->host_storage_init = 0;
    storage_host_init_drop(e);
    e->native_write = (RcRegistryPosition){0};
    if (e->uploaded || e->material) content_image_forget(e);
    e->upload_mapping = 0;
    VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                .srcStageMask = e->reused ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_NONE,
                                .srcAccessMask = e->reused ? VK_ACCESS_2_MEMORY_WRITE_BIT : 0,
                                .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .image = e->pub.image, .subresourceRange = {e->pub.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
    vkCmdPipelineBarrier2(cb, &di);
    if (e->pub.preserve_pool_bytes) return; // This transition cannot supply logical contents.
    if (e->f.depth || e->f.stencil) {
        VkClearDepthStencilValue zero = {0.0f, 0};
        VkImageSubresourceRange rg = {e->pub.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdClearDepthStencilImage(cb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
        barrier(cb, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
    } else if (vk_fix_zero() && !e->bound_to && !e->pub.mirrored && !format_compressed(e->f.vk)) {
        // GPU-only storage that got memory of its own starts at zero, as the pool it stands for (vk_memory.c
        // alloc_physical). Images aliasing pool memory are not cleared: that would erase what other textures rendered
        // there; mirrored images are uploaded from their storage on first use.
        VkClearColorValue zero = {0};
        VkImageSubresourceRange rg = {e->pub.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdClearColorImage(cb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
        barrier(cb, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
        if (!nvn_gpu_only(e->pub.addr) && e->image_host_backing && e->alloc &&
            (e->pub.usage & VK_IMAGE_USAGE_STORAGE_BIT))
            e->host_storage_init = HOST_STORAGE_ZERO;
    }
}

// NX2NAVI_DEPTH_INIT_INLINE (default 1; 0: in the upload batch, as before): a new depth or stencil image goes through
// init_image at the replay's position too. Its clear writes the image's memory, and an image bound into pool memory
// (bind_pool_memory) shares that with the live texture at its address; from the upload batch, which runs before the
// whole part being recorded (vk_sync.c split_part), the clear can zero what earlier commands of the part still read as
// that texture. Ocarina makes a new depth descriptor over a live one about 40 times a second at the castle town gate
// (a 1280x720 DEPTH32F over a 640x360 one, its sun shadow maps as they resize), and for one frame a few times a minute
// the shadowing went fully dark. At the replay's position vk_exec_inline_begin's barrier orders the clear after them.
static int depth_init_inline(void) {
    static int on = -1;
    if (on < 0) on = rt_knob("DEPTH_INIT_INLINE", "1") != 0;
    return on;
}

static uint64_t sample_general_revision;

static void sample_general_record(Tex *e, RcRegistryPosition inline_position, uint64_t upload) {
    if (!upload && !rc_registry_position_valid(inline_position)) return;
    if (!e->host_storage_init &&
        (e->pub.type != VK_IMAGE_TYPE_2D || e->pub.layers != 1 ||
         e->pub.samples != 1 || !(e->pub.usage & VK_IMAGE_USAGE_SAMPLED_BIT))) return;
    if (rc_registry_position_valid(inline_position)) inline_position.ordinal |= 1;
    e->sample_general_inline = inline_position;
    e->sample_general_upload = upload;
    e->sample_general_revision = __atomic_add_fetch(&sample_general_revision, 1, __ATOMIC_RELAXED);
    if (!e->sample_general_revision) rt_fatal("vk: sampled layout revision exhausted");
}

// A new entry's first transition. A reused image goes through it at the replay's current position: earlier commands
// of the part being recorded may still use the image as the texture it was, and the upload batch runs before the part.
// So does a new depth or stencil image (depth_init_inline).
static void init_new(Tex *e) {
    int ds = !e->reused && (e->f.depth || e->f.stencil) && depth_init_inline();
    if (e->reused || ds) {
        int reopen;
        VkCommandBuffer cb = vk_exec_inline_begin(&reopen);
        if (cb) {
            init_image(e, cb);
            sample_general_record(e, vk_exec_resource_position(), 0);
            if (e->host_storage_init) storage_host_init_capture(e, vk_exec_resource_position());
            vk_exec_inline_end(reopen);
            if (ds) n_dinit_inline++, n_dinit_inpass += reopen != 0;
            return;
        }
    }
    if (ds) n_dinit_upload++;
    VkCommandBuffer cb = vk_upload_begin();
    init_image(e, cb);
    sample_general_record(e, (RcRegistryPosition){0}, vk_upload_recording_sequence(cb));
    vk_upload_end();
}

// NX2NAVI_SHADOW_SCALE (1 to 4): the game's shadow maps are made this many times larger on each side. NX2navi renders its
// sun cascades into a 960x960 DEPTH16 2D array of 4 layers and its static shadows into 1440x1440 and 720x720 arrays of 2,
// whatever the output resolution, and shrinks the cascades under load (872, 848, 800, 480 and so on). Those are made
// larger here: render passes into them scale the game's viewports and scissors (vk_exec.c resolve_rt, pass_scale),
// copies scale their regions (vk_exec_xfer.c sub_resolve), and shaders sample them with normalised coordinates, so the
// game sees nothing of it. A map whose storage the CPU writes (mirrored) or that aliases pool memory keeps its size,
// as its texels must match the guest layout.
static int shadow_scale(void) {
    static int scale = -1;
    if (scale < 0) {
        int s = cfg_int("NX2NAVI_SHADOW_SCALE");
        s = s < 1 ? 1 : s > 4 ? 4 : s;
        rt_log("vk: shadow map scale %d", s);
        scale = s;
    }
    return scale;
}

static int shadow_scale_of(const nvn_texdesc *d, const TexVkFormat *f, uint32_t samples, int mirrored) {
    int scale = shadow_scale();
    if (scale == 1 || mirrored || samples > 1 || d->format != NVN_FORMAT_DEPTH16 || !f->depth) return 1;
    if (d->target != NVN_TEXTURE_TARGET_2D_ARRAY || d->width != d->height || d->width < 256 || d->depth < 2 || d->depth > 4)
        return 1;
    uint32_t most = vk_ctx()->props.limits.maxImageDimension2D;
    return d->width * (uint32_t)scale <= most ? scale : 1;
}

// ---- ASTC as BC1 (NX2NAVI_ASTC_BC1, vk_astc.c)
// A texture the CPU provides whose ASTC blocks all decode opaque is held as BC1, not BC3: the encoder then writes only
// the colour half of the BC3 blocks it would have written (bc3_encode.comp), which BC1 decodes to the same texels, in
// half the memory. Every ASTC texture is made BC3 (create_tex); its first upload checks its blocks inside the copy into
// staging it makes anyway (astc_copy_opaque, tex_astc.c astc_blocks_opaque), and when all are opaque the entry gets a
// BC1 image in place of the BC3 one before the decode (astc_reformat). A check of its own where the texture is made
// cost 1.7 s of the render thread over a seven-minute teleport tour; the image made again costs a fraction of that.
// The check covers every 16-byte block of the storage that is copied, the padding between levels and layers included
// (zeros there decode as error blocks, opaque magenta; other bytes can only make it stricter). Each later upload into a
// BC1 image checks again: the game may load other content into the same storage, and content with alpha gets a BC3
// image back before it is decoded. Blocks of the endpoint modes with alpha are decoded to tell; past
// ASTC_OPAQUE_DECODES of them in one texture it counts as not opaque, as the check would cost more than it saves.
// Blocks the CPU untiles first (not astc_bl_regions) are checked in the storage before the copy (astc_opaque).
#define ASTC_OPAQUE_DECODES 4096
static uint64_t n_bc1_made, n_bc1_made_bytes, n_bc1_widened, n_bc1_checks, n_bc1_check_ns, n_bc1_check_bytes;

// 1 when every block of t's storage at addr decodes opaque; 0 when one does not or the storage is not mapped.
static int astc_opaque(const tex_t *t, uint64_t addr, const TexVkFormat *f, int snapshot) {
    uint64_t t0 = kern_now_ns(), n = t->L.size / 16;
    if (!t->mem || !n || (!snapshot && !mem_read_hold(addr, t->L.size))) return 0;
    uint32_t decoded = 0;
    int ok = astc_blocks_opaque_mt((const uint8_t *)t->mem, n, f->astc_bw, f->astc_bh, f->astc_srgb != 0,
                                   ASTC_OPAQUE_DECODES, &decoded, NULL);
    if (!snapshot) mem_read_release();
    n_bc1_checks++, n_bc1_check_ns += kern_now_ns() - t0, n_bc1_check_bytes += t->L.size;
    return ok;
}

// ---- texture detail (NX2NAVI_TEXTURE_DETAIL = auto | full | reduced | low, texture_detail in nx2navi.ini; read at
// the first texture, so a change waits for a restart)
// The material textures of a loaded area are what fills a small card, and three quarters of a mipmapped texture is its
// largest level. Over the budget Windows moves device memory into system memory and the frame rate falls to a
// fraction (a tester's RTX 3060 Laptop, 6 GiB with a budget of 4,730 MiB, ran the world at 5 to 15 fps).
//
// Measured on an RTX 5090 with the budget taken as those 4,730 MiB (NX2NAVI_VRAM_BUDGET_MB), a walk through Castle
// Town at 1440p with DLSS Balanced, device memory in use at its peak and the textures in it:
//   full     6,907 MiB, textures 4,302 MiB (2,852 MiB of them ASTC as BC3), 2,589 M ASTC texels decoded
//   reduced  5,472 MiB, textures 2,357 MiB (908 MiB), 826 M texels
//   low      4,987 MiB, textures 1,997 MiB (548 MiB), 503 M texels
// About 1.1 GiB of each is outside the textures and buffers (DLSS alone reports 0.7 GiB). What a level does not touch
// stays: about 0.8 GiB of BC4, BC5 and BC7 textures the game ships in those formats, 0.65 GiB of render targets and
// 0.9 GiB of buffer mirrors.
//
// reduced makes such a texture without its largest level, low without its two largest when it is 1024x1024 or more
// (detail_skip decides). The image then holds the game's levels from VkTexImage.skip on: image level i is the game's
// level i + skip, at that level's own size, so a level and a texel rectangle inside it mean the same in both and only
// the level index moves. Every path from a game level to the image subtracts skip: the upload and its ASTC regions
// (upload, astc_bl_regions), WriteTexels and the write-back (image_texels, write_back_n), the views (vk_exec_draw.c
// get_view) and the sampler's LOD clamp (vk_sampler_detail_by_id_locked). Shaders sample with normalised coordinates
// and derivatives, which pick the same game level as before wherever it is kept.
//
// Only a texture for which that holds is reduced: an ASTC texture this runtime decodes (not one the device samples as
// ASTC, whose copies run on the image, vk_exec_xfer.c sub_resolve), a 2D texture or 2D array, block-linear, one
// sample, mipmapped, DETAIL_MIN texels or more each way, whose content the CPU provides (tex_mirrored). That leaves
// out render targets and storage images (no ASTC format can be either), 3D and cube textures, the small and unmipped
// ones (interface art, glyph atlases, lookup tables, ramps) and whatever the GPU copies, as texture copies of a
// decoded ASTC texture are not replayed at all. Two more are left whole:
//  - a texture made over a live one that holds GPU-written content, which start_at copies in texel for texel;
//  - a texture a shader reads by texel position or whose size it asks for (exact, below): a fetch at a level the image
//    lacks, or coordinates worked out from the size of another texture, would read the wrong texels. The translated
//    shaders do that only through fixed bindings (gfx_shader.c reflect_exact; none of 44,081 prepared shaders of game
//    1.1.1 does it through the texture pool), so the replay sees the texture at the binding and asks for it whole
//    (vk_texture_exact_by_id_locked). The key then stays whole for the session.
// The size of a 2D array is also asked for by the layer clamp the translator puts before array samples; that reads
// the layer count alone, which no level changes, and does not count (reflect_exact).
//
// auto: full from DETAIL_FULL_MB of device-local budget on, low under DETAIL_LOW_MB, reduced between. Textures give
// way from 80% of the budget on (sweep_pressure), so a level wants its use at or under that: full, 6.9 to 7.5 GiB in
// the town and in Hyrule Field, on cards of 10 GiB and more (their budgets start near 9 GiB; an 8 GiB card's is about
// 7.2 GiB); reduced, 5.5 GiB, on 8 GiB cards; and every 6 GiB card, whose budget stays under 5.5 GiB, gets low.
#define DETAIL_MIN 256
#define DETAIL_LOW_MIN 1024
#define DETAIL_FULL_MB 8192
#define DETAIL_LOW_MB 6144
// The levels above assume the ASTC textures end as BC3 (or stay ASTC), a byte a texel. Where they stay RGBA8 (astc =
// cpu, a card without the decoder, astc_bc = 0) they take four times that, which is what one level left out gives
// back: under this budget auto then goes one step lower. A card with 8 GiB that decoded on the CPU held two texture
// arrays of 852 MiB each, was 560 MiB over its budget and lost its device.
#define DETAIL_RGBA8_MB 20480
#define EXACT_MAX 65536
static nvn_hmap exact = {.klen = sizeof(TexKey)};   // keys made whole whatever the setting; value 1
static uint64_t n_exact;                             // textures made whole again so far

static int alias_has_gpu_content(const struct Tex *src);

static int64_t detail_budget_mb = -1;   // the device-local budget auto went by, in MiB; 0: the device reports none

int vk_texture_detail_auto(void) {
    int64_t mb = __atomic_load_n(&detail_budget_mb, __ATOMIC_RELAXED);
    if (mb < 0 && !vk_ctx()) return 0;   // asked before there is a device: nothing is kept
    if (mb < 0) {   // read once: the budget moves with what else uses the card, the choice must not
        uint64_t used = 0, budget = 0;
        int exact_budget = 0;
        mb = vk_mem_vram(&used, &budget, &exact_budget) ? (int64_t)(budget >> 20) : 0;
        __atomic_store_n(&detail_budget_mb, mb, __ATOMIC_RELAXED);
    }
    int most = !mb || mb >= DETAIL_FULL_MB ? 0 : mb >= DETAIL_LOW_MB ? 1 : 2;
    if (mb && mb < DETAIL_RGBA8_MB && most < 2 && vk_astc_mode() != VK_ASTC_NATIVE && !vk_astc_bc()) most++;
    return most;
}

static const char *const detail_names[3] = {"full", "reduced", "low"};
static int detail_chosen = -1;   // detail_most's answer once it is made

// The texture detail in effect, for a fatal error's summary line. No lock, any thread.
const char *vk_texture_detail_name(void) {
    int most = __atomic_load_n(&detail_chosen, __ATOMIC_RELAXED);
    return most < 0 ? "not chosen yet (no texture made)" : detail_names[most];
}

static int detail_most(void) {   // the most levels a texture is made without: 0 full, 1 reduced, 2 low
    static int most = -1;
    if (most >= 0) return most;
    const char *v = cfg_value("NX2NAVI_TEXTURE_DETAIL");
    most = !strcmp(v, "full") ? 0 : !strcmp(v, "reduced") ? 1 : !strcmp(v, "low") ? 2 : -1;
    if (most >= 0) {
        rt_log("vk: texture detail: %s (texture_detail)", v);
    } else {
        most = vk_texture_detail_auto();
        if (!detail_budget_mb)
            rt_log("vk: texture detail: full (texture_detail = %s; the device reports no video memory budget)", v);
        else
            rt_log("vk: texture detail: %s, chosen for a video memory budget of %lld MiB (texture_detail = %s; full from "
                   "%d MiB, low under %d MiB%s)", detail_names[most],(long long)detail_budget_mb, v, DETAIL_FULL_MB, DETAIL_LOW_MB,
                   vk_astc_mode() != VK_ASTC_NATIVE && !vk_astc_bc() && detail_budget_mb < DETAIL_RGBA8_MB
                       ? "; one step lower because ASTC textures stay uncompressed here" : "");
    }
    __atomic_store_n(&detail_chosen, most, __ATOMIC_RELAXED);
    return most;
}

// The top mip levels the image of t is made without (the rule above). w, h, levels: the image as it would be whole.
static uint32_t detail_skip(const tex_t *t, const TexKey *k, const TexVkFormat *f, uint32_t w, uint32_t h, uint32_t levels,
                            uint32_t samples) {
    int most = detail_most();
    const nvn_texdesc *d = &t->d;
    if (!most || !f->astc_bw || samples > 1 || levels < 2 || w < DETAIL_MIN || h < DETAIL_MIN) return 0;
    if ((d->target != NVN_TEXTURE_TARGET_2D && d->target != NVN_TEXTURE_TARGET_2D_ARRAY) || nvn_tex_is_linear(d)) return 0;
    if (!tex_mirrored(t) || (exact.n && nvn_hm_get(&exact, k))) return 0;
    for (const struct Tex *p = nvn_hm_get(&by_addr, &k->addr); p; p = p->next_at)
        if (!p->released && alias_has_gpu_content(p)) return 0;
    return most >= 2 && levels >= 4 && w >= DETAIL_LOW_MIN && h >= DETAIL_LOW_MIN ? 2 : 1;
}

// A texture whose content the CPU provides (tex_mirrored), up to SUBALLOC_MAX, takes memory from VMA's device blocks:
// the driver prefers a dedicated allocation for most images, and vmaCreateImage follows that, so a scene load
// (about 2700 new textures in one frame entering Kokiri Forest) made as many vkAllocateMemory calls, 43% of that
// 680 ms frame. vmaAllocateMemory with the plain requirements sub-allocates instead, from the blocks the headroom
// thread keeps ahead (vk_headroom.c). Render targets keep vmaCreateImage and the driver's preference (vma_image).
// VK_NULL_HANDLE when the image does not take that memory.
enum { SUBALLOC_MAX = 32 << 20 };
static VkImage suballoc_image_try(VkCtx *c, const VkImageCreateInfo *ci, VmaAllocation *alloc,
                                  VkDeviceSize limit, VmaAllocationCreateFlags flags, int required) {
    VkImage img;
    if (vkCreateImage(c->device, ci, NULL, &img) != VK_SUCCESS) return VK_NULL_HANDLE;
    // an image the driver requires (not only prefers) dedicated memory for keeps it: vma_image
    VkMemoryDedicatedRequirements dr = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 mr2 = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, .pNext = &dr};
    VkImageMemoryRequirementsInfo2 ri = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, .image = img};
    vkGetImageMemoryRequirements2(c->device, &ri, &mr2);
    VkMemoryRequirements mr = mr2.memoryRequirements;
    VmaAllocationCreateInfo ai = {.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, .flags = flags};
    RcVmaRequest admission = {.producer = RC_BUDGET_TEXTURE, .required = required};
    int ok = !dr.requiresDedicatedAllocation && mr.size <= limit &&
             resource_core_vma_allocate_memory(&admission, c->vma, &mr, &ai, alloc, NULL, NULL) == VK_SUCCESS;
    if (ok && vmaBindImageMemory(c->vma, *alloc, img) != VK_SUCCESS) {
        resource_core_vma_free_memory(c->vma, *alloc);
        ok = 0;
    }
    if (!ok) {
        vkDestroyImage(c->device, img, NULL);
        img = VK_NULL_HANDLE, *alloc = NULL;
    }
    return img;
}

static VkImage suballoc_image_limit(VkCtx *c, const VkImageCreateInfo *ci, VmaAllocation *alloc,
                                    VkDeviceSize limit, VmaAllocationCreateFlags flags) {
    return suballoc_image_try(c, ci, alloc, limit, flags, !(flags & VMA_ALLOCATION_CREATE_NEVER_ALLOCATE_BIT));
}

static VkImage suballoc_image(VkCtx *c, const VkImageCreateInfo *ci, VmaAllocation *alloc) {
    return suballoc_image_limit(c, ci, alloc, SUBALLOC_MAX, 0);
}

#include "vk_stream_images.h"
#include "vk_texture_allocation.h"

// An image made with vmaCreateImage. One of DEDICATED_MIN or more gets memory of its own: freed inside one of VMA's
// 256 MiB blocks it left a hole the driver went on counting, with the rest of the block, against the budget and the
// system's commit (0.5 to 1.8 GiB of such free space in a session at 5120x2160), until the block emptied; its own
// memory goes back when it does.
static VkResult vma_image_mode(VkCtx *c, const VkImageCreateInfo *ci, const ImgKey *ik, VkImage *img, VmaAllocation *alloc,
                               int required, const char *purpose, int *capacity_failure) {
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    const VkMemoryRequirements *known = nvn_hm_get(&img_reqs, ik);
    if ((known ? known->size : image_size(ci)) >= DEDICATED_MIN) ai.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    return texture_image_allocate(c, ci, &ai, img, alloc, required, purpose, capacity_failure);
}
static VkResult vma_image(VkCtx *c, const VkImageCreateInfo *ci, const ImgKey *ik, VkImage *img, VmaAllocation *alloc) {
    return vma_image_mode(c, ci, ik, img, alloc, 1, "texture", NULL);
}

static void texture_image_components(const nvn_texdesc *d, const TexVkFormat *format, VkTexImage *image) {
    image->alpha_one = format->alpha_one;
    memcpy(image->chan, format->chan, sizeof image->chan);
    image->swz[0] = (uint8_t)d->swizzle_r;
    image->swz[1] = (uint8_t)d->swizzle_g;
    image->swz[2] = (uint8_t)d->swizzle_b;
    image->swz[3] = (uint8_t)d->swizzle_a;
    if (!(image->swz[0] | image->swz[1] | image->swz[2] | image->swz[3])) {
        image->swz[0] = NVN_TEXTURE_SWIZZLE_R;
        image->swz[1] = NVN_TEXTURE_SWIZZLE_G;
        image->swz[2] = NVN_TEXTURE_SWIZZLE_B;
        image->swz[3] = NVN_TEXTURE_SWIZZLE_A;
    }
}

// defer_init: the caller records the image's first transition (init_image or alias_copy).
enum { TEX_PRIVATE_STORAGE_OUTPUT = 2 };

static Tex *create_tex(const tex_t *t, const TexKey *k, int defer_init, int private_output, int *capacity_failure) {
    *capacity_failure = 0;
    static volatile int32_t n_unmapped, n_unsupported, n_failed, n_unbound, n_thick;
    VkCtx *c = vk_ctx();
    const nvn_texdesc *d = &t->d;
    if (!c || d->target == NVN_TEXTURE_TARGET_BUFFER) return NULL;
    TexVkFormat f;
    if (!tex_vk_format(d->format, &f)) {
        log_limited(&n_unmapped, "texture format %#x has no Vulkan format: %s", d->format, f.reason);
        return NULL;
    }
    if (!tex_vk_format_supported(&f)) {
        log_limited(&n_unsupported, "texture format %#x: VkFormat %d lacks features %#x", d->format, (int)f.vk, (unsigned)f.need);
        return NULL;
    }
    // ASTC as BC1: a texture the CPU provides, not one that lies in pool memory, may turn BC1 at its first upload
    int bc1_try = f.astc_bc == 1 && tex_mirrored(t) && !nvn_gpu_only(k->addr) && vk_astc_bc1();
    nvn_texlayout L;
    nvn_tex_layout(d, &L);
    uint32_t w = umax(d->width, 1), h = umax(d->height, 1), depth = 1, layers = 1;
    VkImageType type = VK_IMAGE_TYPE_2D;
    switch (d->target) {
    case NVN_TEXTURE_TARGET_1D: type = VK_IMAGE_TYPE_1D; h = 1; break;
    case NVN_TEXTURE_TARGET_1D_ARRAY: type = VK_IMAGE_TYPE_1D; h = 1; layers = L.layers; break;
    case NVN_TEXTURE_TARGET_3D: type = VK_IMAGE_TYPE_3D; depth = umax(d->depth, 1); break;
    case NVN_TEXTURE_TARGET_2D_ARRAY: case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY:
    case NVN_TEXTURE_TARGET_CUBEMAP: case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: layers = L.layers; break;
    default: break;
    }
    int scale = shadow_scale_of(d, &f, d->samples > 1 ? (uint32_t)d->samples : 1, tex_mirrored(t));
    w *= (uint32_t)scale, h *= (uint32_t)scale;
    uint32_t levels = umax(d->levels, 1), most = 1;
    for (uint32_t s = umax(umax(w, h), depth); s > 1; s >>= 1) most++;
    if (levels > most) levels = most;
    uint32_t samples = d->samples > 1 ? (uint32_t)d->samples : 1;
    if (samples > 1) levels = 1;
    uint32_t skip = detail_skip(t, k, &f, w, h, levels, samples);   // texture detail: the image starts at this level
    if (skip) w = mip(w, skip), h = mip(h, skip), levels -= skip;
    VkFormatFeatureFlags ff = features_of(f.vk);
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    int ds = f.depth || f.stencil;
    if (ds && (ff & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (!ds && (ff & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if ((d->flags & NVN_TEXTURE_FLAGS_IMAGE) && (ff & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && samples == 1)
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    // NVN2 titles (API 200+) number the texture flags differently: Ocarina's compute targets (the title movie's RGBA8
    // frames) carry 0x1, NVN1's DISPLAY. Every single-sample colour texture whose format allows it can be a storage
    // image there, so a compute write into one is never dropped.
    if (rt_nvn_api_version[0] >= 200 && !ds && (ff & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && samples == 1)
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    // contact shadows (vk_contact.c) darken the game's B10G11R11 scene colour in place from a compute shader
    if (f.vk == VK_FORMAT_B10G11R11_UFLOAT_PACK32 && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && samples == 1 &&
        (ff & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && w >= 640 && vk_contact_strength())
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    VkImageCreateFlags flags = ds ? 0 : VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;   // format-reinterpreting views
    // Cube compatible only for cube targets: the replay makes cube views of nothing else (vk_exec_draw.c get_view checks
    // the image's own view type). The flag on every square array of 6+ layers changed how AMD's Windows driver lays such
    // an image out, and terrain material arrays sampled through it came out in rainbow blocks that moved with the mip
    // level (seen on an RX 580 and a 7800 XT).
    if (type == VK_IMAGE_TYPE_2D && layers >= 6 && w == h && samples == 1 &&
        (d->target == NVN_TEXTURE_TARGET_CUBEMAP || d->target == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY))
        flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    // NVN renders into a 3D texture slice by slice (a view's min layer is the depth plane, nvn_mtl.m), e.g. the
    // grading LUT of the menu background blur. Vulkan needs a 2D view of the slice for that.
    if (type == VK_IMAGE_TYPE_3D && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = flags, .imageType = type, .format = f.vk,
                            .extent = {w, h, depth}, .mipLevels = levels, .arrayLayers = layers,
                            .samples = (VkSampleCountFlagBits)samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    int bw, bh, block_views = 0;
    // NX2NAVI_BLOCK_VIEWS_3D (default 0): a 3D BC image also gets block views. On RDNA2 cards (driver 26.10.1, issue #5)
    // the 32x32x32 BC4 volume the game creates at the logo, made BLOCK_TEXEL_VIEW_COMPATIBLE and 2D_ARRAY_COMPATIBLE,
    // took a GPU write just past the end of its memory: device lost at the first submit after it when the image ended
    // its memory block. Draws into a 3D BC image go through a stand-in instead (vk_exec.c bc_target).
    static int bv3d = -1;
    if (bv3d < 0) {
        bv3d = rt_knob("BLOCK_VIEWS_3D", "0");
        rt_log("vk: 3D BC textures %s (NX2NAVI_BLOCK_VIEWS_3D=%d)", bv3d ? "get block views (renderable)" : "have no block views",
               bv3d);
    }
    if (!ds && samples == 1 && f.vk == f.ideal && nvn_fmt_bpb(d->format, &bw, &bh) && bw == 4 && bh == 4 &&
        (type != VK_IMAGE_TYPE_3D || bv3d)) {
        VkImageCreateInfo bc = ci;   // BC formats: renderable through views of their blocks (block_views_ok)
        bc.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        bc.flags |= VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        if (type == VK_IMAGE_TYPE_3D) bc.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
        VkImageUsageFlags hidden = 0;   // creation usage the replay never uses (views restrict theirs, vk_exec.c)
        int ok = block_views_ok(&bc);
        if (ok && type == VK_IMAGE_TYPE_3D && !image_size(&bc)) {
            // STORAGE usage keeps RADV on GFX9 from the thin layout (image_size), so agl's BC4 encoder still renders
            // into the volume; else the image is made without block views and its encoder passes are left out
            bc.usage |= VK_IMAGE_USAGE_STORAGE_BIT, hidden = VK_IMAGE_USAGE_STORAGE_BIT;
            ok = block_views_ok(&bc) && image_size(&bc);
            log_limited(&n_thick, "texture fmt %#x %ux%ux%u: the device cannot lay out a 3D image with block views; %s",
                        d->format, w, h, depth, ok ? "made with storage usage (a thick layout)" : "made without them");
        }
        if (ok) ci = bc, usage = bc.usage & ~hidden, flags = bc.flags, block_views = 1;
    }
    // Feedback loops (vk.h VkCtx.feedback): every attachable image may be sampled by a draw of a pass that renders it,
    // so it gets the usage now; adding it when a loop shows up would mean recreating the image (that lost the
    // grass tile maps once).
    int fb_usage = c->feedback == VK_FEEDBACK_LAYOUT && !block_views &&
                   (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT));
    if (fb_usage) ci.usage = usage |= VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
    Tex *e = calloc(1, sizeof *e);
    if (!e) rt_fatal("vk: out of memory for a texture");
    e->key = *k;
    e->t = *t;
    e->f = f;
    e->pub.addr = k->addr;
    if (!nvn_gpu_only(k->addr) && t->L.size) {
        e->image_host_cutoff = mem_mapping_serial();
        mem_backing_capture(k->addr, t->L.size, &e->image_host_backing);
    }
    img_key_of(&ci, &e->ik);
    e->material_intent = e->ik;
    VkTexImage *p = &e->pub;
    p->format = f.vk;
    p->rgba8_linear_view = d->format == NVN_FORMAT_RGBA8_SRGB && d->target == NVN_TEXTURE_TARGET_2D &&
        rgba8_linear_view_supported(&ci);
    p->type = type;
    p->usage = usage;
    p->aspect = aspect_of(&f);
    p->width = w, p->height = h, p->depth = depth, p->levels = levels, p->layers = layers, p->samples = samples;
    p->view_type = type == VK_IMAGE_TYPE_1D ? (d->target == NVN_TEXTURE_TARGET_1D_ARRAY ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D)
                 : type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D
                 : d->target == NVN_TEXTURE_TARGET_CUBEMAP && (flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) ? VK_IMAGE_VIEW_TYPE_CUBE
                 : d->target == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY && (flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
                 : layers > 1 || d->target == NVN_TEXTURE_TARGET_2D_ARRAY || d->target == NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY
                     ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    texture_image_components(d, &f, p);
    p->mirrored = (uint8_t)tex_mirrored(t);
    p->block_views = (uint8_t)block_views;
    p->fb_usage = (uint8_t)fb_usage;
    p->scale = (uint8_t)scale;
    p->skip = (uint8_t)skip;
    p->preserve_pool_bytes = private_output == TEX_PRIVATE_STORAGE_OUTPUT;

    e->bc1_try = (uint8_t)bc1_try;
    if (content_early_prepare(e)) return e;
    VkImage img = VK_NULL_HANDLE;
    if (!private_output && scale == 1 && nvn_gpu_only(k->addr)) {
        VkResult native_failure = VK_SUCCESS;
        VkMemImageAliasPlacement outcome = bind_pool_memory(c, e, &ci, L.size, &img, &native_failure);
        if (outcome != VK_MEM_IMAGE_ALIAS_DIRECT && img) {
            // The atomic bind may have succeeded just before its selected mapping became stale.
            if (outcome == VK_MEM_IMAGE_ALIAS_STALE) vk_defer_image(img, NULL);
            else vkDestroyImage(c->device, img, NULL);
            img = VK_NULL_HANDLE;
        }
        if (native_failure == VK_ERROR_DEVICE_LOST) {
            vk_device_lost_check(native_failure, "placing a texture in its native pool");
            *capacity_failure = 1;
            goto failed;
        }
        if (outcome == VK_MEM_IMAGE_ALIAS_STALE) {
            // No candidate from a later mapping may replace this selected placement.
            tex_deferred = 1;
            *capacity_failure = 1;
            goto failed;
        }
        if (outcome == VK_MEM_IMAGE_ALIAS_FAILED)
            log_limited(&n_unbound, "texture %#llx (%ux%u fmt %#x) cannot alias its pool memory; own memory instead",
                        (unsigned long long)k->addr, w, h, d->format);
    }
    if (!img && tex_mirrored(t) && samples == 1) {
        if (stream_images_enabled() && !nvn_gpu_only(k->addr))
            img = stream_image_take(d, &ci, &e->ik, &e->alloc);
        if (!img) img = suballoc_image_try(c, &ci, &e->alloc, SUBALLOC_MAX, 0, !pool_ctx);
    }
    int gpu_only = !tex_mirrored(t);
    // an entry split fill is to fill gets a new image: start_at uploads into it in the upload batch (see "split fill")
    int to_fill = gpu_only && split_wants(t, &f) && L.size <= SPLIT_FILL_MAX;
    for (const Tex *p = to_fill ? nvn_hm_get(&by_addr, &k->addr) : NULL; p; p = p->next_at)
        if (alias_has_gpu_content(p)) { to_fill = 0; break; }   // start_at copies that in instead
    if (!img && gpu_only && !to_fill && tex_reuse_on()) {   // the image of a released entry with these parameters (reuse, above)
        // Not one released in this frame or the one before: Ocarina releases its render targets and registers them
        // again every frame, and DLSS's scene target (2560x1440 at a fixed address in Kokiri Forest) lost its image
        // to a moving target of the same size in between, and DLSS its history (vk_dlaa.c evaluate), several times a
        // second. Not one at this address either: its own descriptor comes back for it (start_at). Of the others the
        // one nearest in address, so a target the allocator moves keeps the image it had; an overwritten one first
        // (overwrite_others): nothing can ask for its content again.
        uint64_t now = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
        Tex *a = NULL, *kept = NULL;
        uint64_t best = UINT64_MAX, best_kept = UINT64_MAX;
        int n = 0;
        for (Tex *q = nvn_hm_get(&reuse, &e->ik); q && n < 128; q = q->ru_next, n++) {
            if (q->pin_owned || q->rel_epoch == submit_epoch || now - q->rel_frame < 2 || q->key.addr == k->addr) continue;
            if (q->native_output || vk_mem_image_held(q->pub.image)) continue;
            uint64_t dist = q->key.addr > k->addr ? q->key.addr - k->addr : k->addr - q->key.addr;
            if (q->overwritten) {
                if (dist < best) best = dist, a = q;
            } else if (dist < best_kept) best_kept = dist, kept = q;
        }
        if (!a) a = kept;
        if (a) {
            img = a->pub.image, e->alloc = a->alloc;
            vk_exec_image_gone(img);   // the views and records of the texture it was
            image_owner_replaced(a, VK_NULL_HANDLE);
            a->pub.image = VK_NULL_HANDLE, a->alloc = NULL;
            drop_tex(a, DROP_REUSED);
            e->reused = 1, e->og_reimg = 1;
            n_reused++;
        }
    }
    if (!img) {
        if (gpu_only) n_reuse_new++;
        VkResult r = vma_image_mode(c, &ci, &e->ik, &img, &e->alloc, !pool_ctx, "texture", capacity_failure);
        if (r != VK_SUCCESS) {
            log_limited(&n_failed, "image creation failed (%d): nvn fmt %#x %ux%ux%u target %d levels %u layers %u", (int)r,
                        d->format, w, h, depth, d->target, levels, layers);
            goto failed;
        }
    }
    if (e->alloc) {
        VmaAllocationInfo own;
        vmaGetAllocationInfo(c->vma, e->alloc, &own);
        e->bytes = own.size;
    }
    e->bc1_try = (uint8_t)bc1_try;
    e->reusable = e->alloc && gpu_only;
    e->gw_frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (e->reusable && nvn_gpu_only(k->addr)) gwin_add(e);
    // A new image's handle can be one a destroyed image had. Views are purged with the image (destroy_tex), so none
    // should be cached under it: one that is was made from a destroyed texture's record after its purge, and would
    // reach this image's memory through the dead one's. Dropped here, and counted in the log.
    if (!e->reused) {
        static volatile int32_t n_stale;
        int stale = vk_exec_image_gone(img);
        if (stale)
            log_limited(&n_stale, "new image %#llx had %d cached views of a destroyed image with its handle; dropped",
                        (unsigned long long)(uintptr_t)img, stale);
    }
    image_owner_replaced(e, img);
    e->pub.image = img;
    e->pub.bound = e->bound_to != NULL;
    if (e->pub.preserve_pool_bytes) {
        const char *probe = cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS");
        if (probe && (!strcmp(probe, "25") || !strcmp(probe, "26"))) {
            const VkMemoryRequirements *required = nvn_hm_get(&img_reqs, &e->ik);
            const RcRegistryPosition origin = vk_exec_resource_position();
            rt_log("vk: alias placement preserved RAW addr %#llx VkImage %p format %u extent %ux%u levels %u layers %u "
                   "serial %llu alignment %#llx granularity %#llx read %llu/%llu",
                   (unsigned long long)e->pub.addr, (void *)img, (unsigned)e->pub.format, w, h, levels, layers,
                   (unsigned long long)e->t.serial, (unsigned long long)(required ? required->alignment : 0),
                   (unsigned long long)c->props.limits.bufferImageGranularity,
                   (unsigned long long)origin.scene, (unsigned long long)origin.ordinal);
        }
    }
    // A separately placed Vulkan image can still own logical bytes in a GPU-only guest mapping.
    // This range is the NVN footprint, independent of the required native allocation size.
    if (e->alloc && !e->bound_to && !e->pub.mirrored && scale == 1 && nvn_gpu_only(k->addr) &&
        !e->image_private_mapping_count) {
        VkMemSpan logical;
        if (vk_mem_lookup(e->pub.addr, L.size, &logical))
            e->image_private_mapping_count = vk_mem_device_intervals(&logical, e->pub.addr, L.size,
                                                                     &e->image_private_mapping);
    }

    if (!defer_init) init_new(e);
    return e;
failed:
    content_source_discard(e);
    source_registration_release(e);
    free(e->source_spans);
    mem_backing_release(&e->image_host_backing);
    free(e->image_private_mapping);
    free(e);
    return NULL;
}

static int owned_lower(uint64_t a) {
    int lo = 0, hi = nowned;
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (owned[m]->pub.addr < a) lo = m + 1;
        else hi = m;
    }
    return lo;
}

static void image_alias_possible_written(Tex *e);

static void image_hold_mapped(Tex *e) {
    uint32_t count;
    const RcInterval *intervals = image_backing_intervals(e, &count);
    if (!count || !e->pub.image) return;
    const uint64_t image = (uint64_t)(uintptr_t)e->pub.image;
    RcRegistryPosition output = vk_exec_resource_position();
    if (rc_registry_position_valid(output)) output.ordinal |= 1;
    RcRegistry *registry = rc_registry_runtime();
    const int first_write = !e->image_mapped_holds;
    if (first_write) {
        RcRegistryWrite *holds = calloc(count, sizeof *holds);
        RcRegistryResult begun = holds ? rc_registry_image_hold_begin_extents(registry, image, intervals, count, holds)
                                      : RC_REGISTRY_CAPACITY;
        if (begun == RC_REGISTRY_OK) {
            e->image_mapped_holds = holds;
            e->image_mapped_hold_count = count;
        } else {
            free(holds);
        }
    }
    if (e->image_mapped_holds) {
        resource_image_owned_mapped(image, e->pub.addr, intervals, e->image_mapped_holds, e->image_mapped_hold_count);
        const int ordered = rc_registry_position_valid(output) && count == e->image_mapped_hold_count &&
            resource_effects_image_emitted_intervals(image, intervals, e->image_mapped_holds, count, output, first_write);
        if (!ordered)
            rc_registry_image_hold_unordered(registry, image, e->image_mapped_holds, e->image_mapped_hold_count);
        else if (e->image_private_mapping_count && nvn_gpu_only(e->pub.addr) &&
                 (!e->native_output || !e->native_output->possible))
            image_alias_possible_written(e);
    }
}

static void image_bound_written(Tex *e) {
    if (!e->bound_to || !e->image_device_count || e->image_mapped_hold_count != e->image_device_count) return;
    RcRegistryPosition output = e->native_write;
    if (rc_registry_position_valid(output) && !(output.ordinal & 1)) output.ordinal++;
    rc_registry_native_image_written(rc_registry_runtime(), (uint64_t)(uintptr_t)e->pub.image,
                                     e->image_device_intervals, e->image_mapped_holds, e->image_device_count, output);
}

static void own_add(Tex *e) {
    image_hold_mapped(e);
    if (nvn_gpu_only(e->pub.addr)) return;
    // Keep GPU authority independently of the legacy image search list. This ticket ends at an actual
    // read-back or image retirement.
    if (!e->image_authority.id && e->t.L.size) {
        RcRegistry *r = rc_registry_runtime();
        rc_registry_hold_begin(r, (RcSourceRange){1, e->pub.addr, e->t.L.size}, RC_REGISTRY_IMAGE,
                               &e->image_authority);
    }
    if (e->image_authority.id) {
        // Associate the physical image only after an actual GPU write/copy.
        uint64_t image = (uint64_t)(uintptr_t)e->pub.image;
        rc_registry_image_hold_bind(rc_registry_runtime(), e->image_authority, image);
        resource_image_owned(image, e->pub.addr, e->image_authority);
    }
    if (e->listed) return;
    plat_mutex_lock(&owned_lock);
    if (nowned == cowned) {
        cowned = cowned ? 2 * cowned : 256;
        if (!(owned = realloc(owned, sizeof *owned * (size_t)cowned))) rt_fatal("vk: out of memory for the owned-texture list");
    }
    int i = owned_lower(e->pub.addr);
    memmove(owned + i + 1, owned + i, sizeof *owned * (size_t)(nowned - i));
    owned[i] = e;
    __atomic_store_n(&nowned, nowned + 1, __ATOMIC_RELEASE);
    if (e->t.L.size > max_owned) max_owned = e->t.L.size;
    e->listed = 1;
    plat_mutex_unlock(&owned_lock);
}

static void own_remove(Tex *e) {
    image_holds_end(e);
    if (e->image_authority.id) {
        rc_registry_hold_release(rc_registry_runtime(), e->image_authority, 0);
        e->image_authority = (RcRegistryWrite){0};
    }
    if (!e->listed) return;
    plat_mutex_lock(&owned_lock);
    for (int i = owned_lower(e->pub.addr); i < nowned && owned[i]->pub.addr == e->pub.addr; i++)
        if (owned[i] == e) {
            memmove(owned + i, owned + i + 1, sizeof *owned * (size_t)(nowned - i - 1));
            __atomic_store_n(&nowned, nowned - 1, __ATOMIC_RELEASE);
            break;
        }
    e->listed = 0;
    plat_mutex_unlock(&owned_lock);
}

static uint64_t rel_bytes;   // own memory of the released entries (Tex.bytes)

static void ru_link(Tex *e) {
    Tex *head = nvn_hm_get(&reuse, &e->ik);
    e->ru_prev = NULL, e->ru_next = head;
    if (head) head->ru_prev = e;
    nvn_hm_put(&reuse, &e->ik, e);
    e->ru_on = 1;
}

static void ru_unlink(Tex *e) {
    if (!e->ru_on) return;
    if (e->ru_prev) e->ru_prev->ru_next = e->ru_next;
    else if (e->ru_next) nvn_hm_put(&reuse, &e->ik, e->ru_next);
    else nvn_hm_del(&reuse, &e->ik);
    if (e->ru_next) e->ru_next->ru_prev = e->ru_prev;
    e->ru_prev = e->ru_next = NULL;
    e->ru_on = 0;
}

static void rel_append(Tex *e) {
    e->rel_next = NULL;
    e->rel_prev = rel_tail;
    if (rel_tail) rel_tail->rel_next = e;
    else rel_head = e;
    rel_tail = e;
    rel_bytes += e->bytes;
    if (e->reusable && tex_reuse_on()) ru_link(e);
}

static Tex *sweep_at;   // where sweep_released goes on
static Tex *reclaim_at; // bounded pressure scan; rel_unlink keeps this pointer live
static int reclaim_gpu_phase; // GPU-only candidates wait until a complete reproducible-content sweep
static int reclaim_cpu_seen;  // eligible reproducible content anywhere in the current bounded sweep
static Tex *overwritten_at;  // independent bounded scan for overwritten images
static void rel_unlink(Tex *e) {
    if (sweep_at == e) sweep_at = e->rel_next;
    if (reclaim_at == e) reclaim_at = e->rel_next;
    if (overwritten_at == e) overwritten_at = e->rel_next;
    ru_unlink(e);
    rel_bytes -= e->bytes;
    if (e->rel_prev) e->rel_prev->rel_next = e->rel_next;
    else rel_head = e->rel_next;
    if (e->rel_next) e->rel_next->rel_prev = e->rel_prev;
    else rel_tail = e->rel_prev;
    e->rel_prev = e->rel_next = NULL;
}

// The entries the bindless texture pool's slots resolved to, for a submission's freshness check (make_fresh_snap once
// per entry), which looked at every slot instead: 33,000 slots, 1.5 ms of the replay thread a submission in Kokiri
// Forest. vk_exec_draw.c pool_fill notes a slot's entry after it resolved the slot; only entries whose content the CPU
// provides are listed (the check does nothing for the others; one the GPU took over, gpu_owned, never uploads again
// and leaves), and an entry stays listed until it is destroyed: the list holds every entry a slot resolves to, and
// some that no slot does any more. Each keeps its storage range and the page generation of its last check here, so
// that the check of an entry whose 2 MiB regions took no write since (vk_mem_unchanged_locked, one shared lock for the
// whole list) touches neither the entry nor the lock: 5,600 entries took 0.77 ms a submission one by one. Texture lock
// held.
typedef struct { Tex *e; uint64_t addr, size; uint32_t since, dep; int ok; } PEnt;   // ok: uploaded as of since
static PEnt *pent;
static int npent, cpent, *pq;
static uint64_t n_pool_checks, n_pool_skips;
// The region check's misses (vk_mem_unchanged_why_locked): not uploaded, a region without this epoch's snapshot yet, one
// untracked, one written since, nothing to check; and the snapshot queries its own pass made (NX2NAVI_POOL_PRESNAP).
static uint64_t n_pool_miss[5], n_presnap_q;
static void make_fresh_snap(Tex *e);
static int source_binding_ready(Tex *e);

// reference: unchanged discovery; observe: maintain dependencies with the reference consumer; worklist: only dirty
// entries reach freshness preparation; integrated: draw bindings also use clean certificates; check: compare with
// the original candidate oracle and check every certified answer. Configuration is fixed for the process.
static FreshDeps *pool_deps;
static uint32_t pool_deps_epoch;
static uint64_t pool_deps_map;
static uint64_t pool_deps_protection;
static uint64_t pool_deps_serial;
static uint64_t pool_map_cursor, pool_protection_cursor, pool_content_cursor;
static uint64_t resource_change_cursor;
static struct {
    uint64_t observed, blocked, notifications, rebuilds;
    uint64_t source_capacity, source_stale, source_other, observe_authority, observe_stale, observe_other, raced;
    uint64_t canonical_eligible, canonical_excluded, canonical_blocked, canonical_ready;
} resource_bridge;
static void source_dirty_slot(Tex *e, int id, void (*visit)(int, void *), void *arg) {
    if (id < 0 || id >= ntslots || id >= VK_POOL_TEX) return;
    const TexSlot *s = &tslots[id];
    // A stale association is covered by the descriptor-token history, not by dereferencing its retired Tex.
    if (s->used && !texture_registration_source(s) && s->cgen == agen[sinfo[id] & 0xffff] && s->ce == e) visit(id, arg);
}

int vk_texture_source_dirty_slots_locked(uint64_t *cursor, void (*visit)(int, void *), void *arg) {
    static uint64_t round;
    RcRegistry *r = rc_registry_runtime();
    const uint64_t end = rc_registry_change_position(r);
    if (!cursor || !visit) return 0;
    if (!rc_registry_authority_epoch(r) || *cursor > end || round == UINT64_MAX) {
        *cursor = end;
        return 0;
    }
    if (*cursor == end) return 1;
    ++round;
    RcRegistryChange changes[128];
    while (*cursor < end) {
        uint64_t left = end - *cursor;
        uint32_t cap = left < 128 ? (uint32_t)left : 128;
        int overflow = 0;
        uint32_t n = rc_registry_changes(r, cursor, changes, cap, &overflow);
        if (overflow || !n) { *cursor = end; return 0; }
        for (uint32_t i = 0; i < n; ++i) {
            const RcRegistryChange *change = &changes[i];
            uint64_t address=change->range.backing==RC_GUEST_COMPATIBILITY_BACKING?change->range.offset:change->association;
            if (!address) continue;
            for (Tex *e = nvn_hm_get(&by_addr, &address); e; e = e->next_at) {
                if (e->pub.addr != address) continue;
                if (e->source_registrations && e->source_registration_visit != round &&
                    change->object_serial == e->t.serial && source_access_matches(e, change->handle)) {
                    e->source_registration_visit = round;
                    texture_registration_source_dirty(e, visit, arg);
                }
                if (e->source_dirty_visit == round) continue;
                // entry_of can replace the source serial, size or lease before this drain while a pool
                // member still carries the earlier receipt. Invalidate resolved associations at that start
                // address too; exact source identity belongs to proof reuse, not retirement filtering.
                e->source_dirty_visit = round;
                if (!slot_next || !sinfo) continue;
                uint32_t b = agen_idx(e->pub.addr);
                for (int32_t id = bucket_head[b]; id >= 0; id = slot_next[id]) source_dirty_slot(e, id, visit, arg);
                for (int32_t g = bucket_ghead[b]; g >= 0; g = grp[g].gnext)
                    for (int32_t id = grp[g].pub.head; id >= 0; id = slot_next[id]) source_dirty_slot(e, id, visit, arg);
            }
        }
    }
    // An epoch sampled before this drain and after consumer proof publication remains the race bracket. The
    // cursor deliberately stops at the entry snapshot, leaving concurrently arriving changes for the next drain.
    return rc_registry_authority_epoch(r) != 0;
}

// Schedule-only events invalidate binding permission, never uploaded bytes or the freshness worklist.
int vk_texture_schedule_dirty_slots_locked(uint64_t *cursor, void (*visit)(int, void *), void *arg) {
    static uint64_t round;
    RcRegistry *r = rc_registry_runtime();
    const uint64_t end = rc_registry_schedule_change_position(r);
    if (!cursor || !visit) return 0;
    if (!rc_registry_authority_epoch(r) || *cursor > end || round == UINT64_MAX) {
        *cursor = end; return 0;
    }
    if (*cursor == end) return 1;
    ++round;
    RcRegistryScheduleChange changes[128];
    while (*cursor < end) {
        uint64_t left = end - *cursor;
        uint32_t cap = left < 128 ? (uint32_t)left : 128;
        int overflow = 0;
        uint32_t n = rc_registry_schedule_changes(r, cursor, changes, cap, &overflow);
        if (overflow || !n) { *cursor = end; return 0; }
        for (uint32_t i = 0; i < n; ++i) {
            const RcRegistryScheduleChange *change = &changes[i];
            uint64_t address=change->range.backing==RC_GUEST_COMPATIBILITY_BACKING?change->range.offset:change->association;
            if (!address) continue;
            for (Tex *e = nvn_hm_get(&by_addr, &address); e; e = e->next_at) {
                if (e->pub.addr != address) continue;
                if (e->source_registrations && e->schedule_registration_visit != round &&
                    change->object_serial == e->t.serial && source_access_matches(e, change->handle)) {
                    e->schedule_registration_visit = round;
                    texture_registration_source_dirty(e, visit, arg);
                }
                if (e->schedule_dirty_visit == round) continue;
                e->schedule_dirty_visit = round;
                if (!slot_next || !sinfo) continue;
                uint32_t b = agen_idx(e->pub.addr);
                for (int32_t id = bucket_head[b]; id >= 0; id = slot_next[id]) source_dirty_slot(e, id, visit, arg);
                for (int32_t g = bucket_ghead[b]; g >= 0; g = grp[g].gnext)
                    for (int32_t id = grp[g].pub.head; id >= 0; id = slot_next[id]) source_dirty_slot(e, id, visit, arg);
            }
        }
    }
    return rc_registry_authority_epoch(r) != 0;
}

static int source_access_matches(const Tex *e,RcRegistryHandle handle) {
    const RcRegistrySourceAccess *access=source_access_anchor(e);
    uint32_t count=e->source_mapping?e->source_mapping->count:1;
    for (uint32_t i=0;i<count;i++)
        if (access[i].owner.handle.id==handle.id && access[i].owner.handle.index==handle.index) return 1;
    return 0;
}

static void source_changes_apply(void) {
    RcRegistry *r = rc_registry_runtime();
    uint64_t end = rc_registry_change_position(r);
    if (end == resource_change_cursor) return;
    // A bounded notification history normally reaches only affected source identities. A consumer that falls
    // behind explicitly rebuilds its active view; it never treats lost history as evidence of unchanged contents.
    RcRegistryChange changes[128];
    int rebuild = end < resource_change_cursor;
    while (!rebuild && resource_change_cursor < end) {
        int overflow = 0;
        uint64_t left = end - resource_change_cursor;
        uint32_t n = rc_registry_changes(r, &resource_change_cursor, changes,
                                         left < 128 ? (uint32_t)left : 128, &overflow);
        if (overflow || !n) { rebuild = 1; break; }
        for (uint32_t i = 0; i < n; ++i) {
            resource_bridge.notifications++;
            RcRegistryChange *change = &changes[i];
            uint64_t address=change->range.backing==RC_GUEST_COMPATIBILITY_BACKING?change->range.offset:change->association;
            if (!address) continue;
            for (Tex *e = nvn_hm_get(&by_addr, &address); e; e = e->next_at) {
                if (!source_access_matches(e,change->handle) || e->t.serial != change->object_serial ||
                    source_permission_current(e)) continue;
                e->checked = 0;
                e->checked_authority = 0;
                if (e->pidx) {
                    PEnt *p = &pent[e->pidx - 1];
                    p->ok = 0;
                    if (pool_deps) fresh_deps_mark(pool_deps, p->dep);
                }
            }
        }
    }
    if (rebuild) {
        resource_bridge.rebuilds++;
        resource_change_cursor = end;
        for (int i = 0; i < npent; ++i) pent[i].ok = 0, pent[i].e->checked = 0, pent[i].e->checked_authority = 0;
        if (pool_deps) fresh_deps_mark_all(pool_deps);
    }
}
static struct {
    uint64_t calls, entries, regions, notifications, candidates, certificates, misses, verified, attempts;
    uint64_t reject[5];   // no membership/content, epoch, mapping, observation serial, node state
    uint64_t regional_checks, regional_hits, node_reject[4];   // metadata, generation, owner, dirty
    uint64_t observe_ns, select_ns, refresh_ns;
    uint64_t mapping_regions, mapping_notifications;
    uint64_t dormant_visits, history_fallbacks, absence_learned, absence_reused;
} PD;

static int pool_deps_mode(void) {
    static int mode = -1;
    if (mode < 0) {
        const char *s = cfg_value("NX2NAVI_RESOURCE_DEPS");
        mode = !s || !strcmp(s, "reference") || !strcmp(s, "0") ? 0 : !strcmp(s, "observe") ? 1 :
               !strcmp(s, "worklist") ? 2 : !strcmp(s, "integrated") || !strcmp(s, "1") ? 3 :
               !strcmp(s, "check") ? 4 : 0;
        if (mode) {
            pool_deps = fresh_deps_create((uint32_t)(RT_ADDRESS_LIMIT >> 21), 21);
            if (!pool_deps) rt_fatal("vk: out of memory for texture dependencies");
            vk_mem_dependency_watch();
        }
        rt_log("vk: resource dependencies mode %d", mode);
    }
    return mode;
}

static int pool_deps_timing(void) {
    static int on = -1;
    if (on < 0) {
        const char *s = cfg_get("NX2NAVI_RESOURCE_DEPS_TIME");
        on = s && !strcmp(s, "1");
    }
    return on;
}

static int pool_deps_original_order(void) {
    static int on = -1;
    if (on < 0) {
        const char *s = cfg_get("NX2NAVI_RESOURCE_DEPS_ORDER");
        on = s && !strcmp(s, "original");
    }
    return on;
}

static void pool_deps_wake(uint32_t first, uint32_t last, void *unused) {
    (void)unused;
    if (last >= (RT_ADDRESS_LIMIT >> 21)) {
        fresh_deps_mark_all(pool_deps);
        fresh_deps_wake_all(pool_deps);
        return;
    }
    for (uint32_t r = first; r <= last; r++) fresh_deps_wake_region(pool_deps, r);
}

static void pool_deps_adopt(uint32_t region, void *unused) {
    (void)unused;
    PD.dormant_visits++;
    if (!vk_mem_dependency_adopt_locked(region, submit_epoch)) fresh_deps_wake_region(pool_deps, region);
}

static void pool_deps_observe(int query) {   // texture lock and exclusive generation lock held
    uint32_t nr;
    // Capture before observation: a mapping completed during this pass must not be covered by a certificate whose
    // content check may precede it. Unsupported/reset tracking keeps the conservative worklist and rejects reuse.
    pool_deps_map = mem_mapping_serial();
    pool_deps_protection = mem_protection_serial();
    int complete = mem_mapping_events(&pool_map_cursor, pool_deps_wake, NULL);
    complete &= mem_protection_events(&pool_protection_cursor, pool_deps_wake, NULL);
    complete &= vk_mem_dependency_events_locked(&pool_content_cursor, pool_deps_wake, NULL);
    if (!complete || !pool_deps_map || !pool_deps_protection) {
        PD.history_fallbacks++;
        fresh_deps_mark_all(pool_deps);
        fresh_deps_wake_all(pool_deps);
    }
    // This is a small membership-only pass, not producer polling. It preserves the original once-per-submission
    // snapshot point for dormant regions before any later draw can use their clean dependency certificate.
    fresh_deps_visit_sleeping(pool_deps, pool_deps_adopt, NULL);
    const uint32_t *regions = fresh_deps_poll_regions(pool_deps, &nr);
    // Preserve batching over contiguous watched regions; do not query gaps solely for this index.
    for (uint32_t i = 0; query && i < nr;) {
        uint32_t first = regions[i], last = first;
        while (++i < nr && regions[i] == last + 1) last = regions[i];
        n_presnap_q += vk_mem_snap_range_locked((uint64_t)first << 21, (uint64_t)(last - first + 1) << 21,
                                               submit_epoch);
    }
    // Sleeping swap-removes a region. Descending traversal ensures its replacement has already been observed.
    for (uint32_t i = nr; i-- > 0;) {
        uint32_t version;
        int tracked = vk_mem_dependency_region_locked(regions[i], submit_epoch, &version);
        uint32_t mapped = fresh_deps_observe_mapping(pool_deps, regions[i], mem_mapping_region(regions[i]));
        PD.mapping_notifications += mapped;
        PD.notifications += mapped;
        PD.notifications += fresh_deps_observe(pool_deps, regions[i], version, tracked);
        if (complete && vk_mem_dependency_sleep_locked(regions[i])) fresh_deps_sleep_region(pool_deps, regions[i]);
    }
    PD.regions += nr;
    PD.mapping_regions += nr;
    pool_deps_epoch = submit_epoch;
    pool_deps_serial = vk_mem_dependency_serial();
}

static int pool_deps_certificate(Tex *e) {   // called only at the ordinary binding's existing freshness boundary
    if ((e->source_canonical || e->source_access.owner.handle.id) &&
        !source_permission_current(e)) return 0;
    int mode = pool_deps_mode();
    if (mode < 3) return 0;
    PD.attempts++;
    if (!e->pidx || !e->uploaded || e->released || e->retiring || e->pub.gpu_owned || !from_storage(e))
        return PD.reject[0]++, 0;
    if (pool_deps_epoch != submit_epoch) return PD.reject[1]++, 0;
    if (!mem_mapping_range_unchanged(e->pub.addr, e->t.L.size, pool_deps_map) ||
        !mem_protection_range_unchanged(e->pub.addr, e->t.L.size, pool_deps_protection)) return PD.reject[2]++, 0;
    uint64_t serial = vk_mem_dependency_serial();
    if (!pool_deps_serial || !serial) return PD.reject[3]++, 0;
    if (pool_deps_serial != serial) {
        PD.regional_checks++;
        if (!vk_mem_dependency_range_unchanged(e->pub.addr, e->t.L.size, pool_deps_serial))
            return PD.reject[3]++, 0;
        PD.regional_hits++;
    }
    const PEnt *p = &pent[e->pidx - 1];
    // A direct fallback may advance wgen while an unchanged pool entry retains its earlier since. A clean proof
    // since the older generation also proves freshness since the newer one; equality would prevent later reuse.
    int bad = !p->ok || p->e != e || p->addr != e->pub.addr || p->size != e->t.L.size ? 0 :
              p->since > e->wgen ? 1 : fresh_deps_owner(pool_deps, p->dep) != (uintptr_t)e ? 2 :
              fresh_deps_dirty(pool_deps, p->dep) ? 3 : -1;
    if (bad >= 0) {
        PD.node_reject[bad]++;
        PD.misses++;
        PD.reject[4]++;
        return 0;
    }
    if (mode == 4) {
        // A completion thread can publish an observation after the lock-free certificate read. Check its serial
        // again under the generation lock, so the verification compares the same logical observation.
        vk_mem_gen_lock_shared();
        serial = vk_mem_dependency_serial();
        int moved = !serial || !mem_mapping_range_unchanged(p->addr, p->size, pool_deps_map) ||
                    !mem_protection_range_unchanged(p->addr, p->size, pool_deps_protection) ||
                    (pool_deps_serial != serial &&
                     !vk_mem_dependency_range_unchanged(p->addr, p->size, pool_deps_serial));
        int changed = !moved && vk_mem_unchanged_why_locked(p->addr, p->size, p->since, submit_epoch);
        vk_mem_gen_unlock_shared();
        if (moved) return 0;
        if (changed)
            rt_fatal("vk: texture dependency certificate disagrees with memory freshness");
        PD.verified++;
    }
    e->last_ch = 0;   // preserve the debug view of the freshness answer even though no page check ran
    PD.certificates++;
    return 1;
}

static void pool_unlist(Tex *e) {
    if (!e->pidx) return;
    int i = e->pidx - 1;
    if (pool_deps) fresh_deps_remove(pool_deps, pent[i].dep);
    pent[i] = pent[--npent];
    pent[i].e->pidx = i + 1;
    e->pidx = 0;
}

// A released image can remain resident and keep its slot references. Its CPU storage is
// checked again only after the game takes the image back. New dependency nodes start dirty.
static void pool_watch_storage(PEnt *p) {
    if (!pool_deps_mode()) return;
    p->dep = fresh_deps_add(pool_deps, (uintptr_t)p->e, p->addr, p->size);
    if (!p->dep) rt_fatal("vk: out of memory for texture dependency links");
}

// Only entries held by a descriptor pool participate in recurring freshness and use tracking. Retained images
// without pool users remain in the resource cache, but own no dependency node or active-list traversal cost.
#define POOL_TOUCH_DIV 64
// RESOURCE_MEMBERSHIP_BEGIN: the host fixture compiles these production transitions with controlled resources.
typedef struct {
    Tex *e;
    uint32_t refs;
    int next;
    uint32_t active_prev, active_next;
    uint8_t gown, active;
} PRef;
static PRef *pref;
static int npref, cpref, pref_free;
static struct { uint32_t head, cursor, count; } pool_active[2];
static void touch(Tex *e);
static void pool_list(Tex *e);

static void pool_active_add(uint32_t id) {
    PRef *q = &pref[id - 1];
    if (q->active || !q->refs || !q->e) return;
    unsigned kind = q->gown != 0;
    q->active_next = pool_active[kind].head;
    q->active_prev = 0;
    if (q->active_next) pref[q->active_next - 1].active_prev = id;
    pool_active[kind].head = id;
    pool_active[kind].count++;
    q->active = 1;
}

static void pool_active_remove(uint32_t id) {
    PRef *q = &pref[id - 1];
    if (!q->active) return;
    unsigned kind = q->gown != 0;
    if (q->active_prev) pref[q->active_prev - 1].active_next = q->active_next;
    else pool_active[kind].head = q->active_next;
    if (q->active_next) pref[q->active_next - 1].active_prev = q->active_prev;
    if (pool_active[kind].cursor == id)
        pool_active[kind].cursor = q->active_next ? q->active_next : pool_active[kind].head;
    pool_active[kind].count--;
    q->active_prev = q->active_next = 0;
    q->active = 0;
}

static uint32_t pool_ref(Tex *e) {
    if (e->ph) return (uint32_t)e->ph;
    int i;
    if (pref_free) i = pref_free - 1, pref_free = pref[i].next;
    else {
        if (npref == cpref) {
            int n = cpref ? cpref * 2 : 1024;
            PRef *q = realloc(pref, sizeof *q * (size_t)n);
            if (!q) rt_fatal("vk: out of memory for texture pool reference counts");
            pref = q, cpref = n;
        }
        i = npref++;
    }
    pref[i] = (PRef){.e = e, .gown = e->pub.gpu_owned};
    return (uint32_t)(e->ph = i + 1);
}

void vk_texture_pool_hold_locked(uint32_t old, uint32_t ent) {
    // Acquire first: replacing a slot with the same entry must not detach and rebuild its dependencies.
    if (ent) {
        PRef *q = &pref[ent - 1];
        if (!q->refs++ && q->e) {
            pool_active_add(ent);
            pool_list(q->e);
        }
    }
    if (old) {
        PRef *q = &pref[old - 1];
        if (!--q->refs) {
            pool_active_remove(old);
            if (q->e) {
                if (q->e->pidx) resource_path.dependency_detach++;
                pool_unlist(q->e);
            } else q->next = pref_free, pref_free = (int)old;
        }
    }
}

static void pool_forget(Tex *e) {
    if (!e->ph) return;
    PRef *q = &pref[e->ph - 1];
    pool_active_remove((uint32_t)e->ph);
    q->e = NULL;
    if (!q->refs) q->next = pref_free, pref_free = e->ph;
    e->ph = 0;
}

static void pool_touch(void) {
    uint64_t visits = 0;
    for (uint32_t id = pool_active[1].head; id; id = pref[id - 1].active_next) {
        touch(pref[id - 1].e);
        visits++;
    }
    uint32_t count = (pool_active[0].count + POOL_TOUCH_DIV - 1) / POOL_TOUCH_DIV;
    uint32_t id = pool_active[0].cursor ? pool_active[0].cursor : pool_active[0].head;
    for (uint32_t k = 0; id && k < count; k++) {
        const PRef *q = &pref[id - 1];
        touch(q->e);
        id = q->active_next ? q->active_next : pool_active[0].head;
        visits++;
    }
    pool_active[0].cursor = id;
    resource_path.live_visits += visits;
    uint64_t old_visits = (uint64_t)npref + ((uint64_t)npref + POOL_TOUCH_DIV - 1) / POOL_TOUCH_DIV;
    resource_path.avoided_visits += old_visits > visits ? old_visits - visits : 0;
}

static void pool_gpu_owned(Tex *e) {
    pool_unlist(e);
    if (e->ph) {
        uint32_t id = (uint32_t)e->ph;
        pool_active_remove(id);
        pref[id - 1].gown = 1;
        pool_active_add(id);
    }
}
// RESOURCE_MEMBERSHIP_END

static void pool_list(Tex *e) {
    if (e->pidx || !from_storage(e) || e->pub.gpu_owned) return;
    if (npent == cpent) {
        int n = cpent ? cpent * 2 : 1024;
        PEnt *p = realloc(pent, sizeof *p * (size_t)n);
        int *q = realloc(pq, sizeof *q * ((size_t)n + ((size_t)n + 31) / 32));
        if (!p || !q) rt_fatal("vk: out of memory for texture pool freshness entries");
        pent = p, pq = q, cpent = n;
    }
    PEnt *p = &pent[npent++];
    *p = (PEnt){.e = e, .addr = e->pub.addr, .size = e->t.L.size};
    e->pidx = npent;
    if (!e->released) pool_watch_storage(p);
}

int vk_texture_pool_note_locked(int id, uint32_t *ent) {
    *ent = 0;
    if (id < 0 || id >= ntslots || !tslots[id].used) return 0;
    TexSlot *slot = &tslots[id];
    Tex *e = texture_registration_source(slot);
    if (!e) {
        if (slot->cgen == agen[sinfo[id] & 0xffff]) e = slot->ce;
        else if (slot->ce) e = (Tex *)vk_texture_by_id_locked(id, NULL, NULL);
    }
    if (!e) return 0;
    content_use(e);
    *ent = pool_ref(e);
    // A previously retired entry can return while older descriptor pools still hold its reference.
    if (pref[*ent - 1].refs) pool_list(e);
    return 1;
}

// A group association certifies a direct image selected under a stable address generation. Finalized non-CPU
// descriptors can also retain their own released image: the same selector key follows live aliases first and
// otherwise keeps that nonsuperseded entry. CPU stale-kept providers retain their separate content checks.
// The PRef names the selection for activity accounting; native publications retain installed physical images.
int vk_texture_group_direct_locked(int group, uint64_t incarnation, int id, VkImage expected, uint32_t *entry) {
    if(entry)*entry=0;
    if(!entry || !expected || !vk_texture_group_member_locked(group,incarnation,id))return 0;
    const TexSlot *slot=&tslots[id];
    if(slot->cgen!=agen[sinfo[id]&0xffff] || !slot->ce)return 0;
    const Tex *e=slot->ce;
    if(e->retiring || e->up_retry || e->pub.gone || e->pub.image!=expected ||
       (from_storage(e) && !e->pub.gpu_owned))return 0;
    if(e->released && (!slot->finalized || tex_mirrored(&slot->t) || e->superseded ||
       nvn_hm_get(&by_key,&grp[group].key.texture)!=e))return 0;
    RcRegistryPosition edge={0};
    if(vk_texture_binding_receipt_locked(id,expected,&edge)!=VK_TEXTURE_BINDING_DIRECT || edge.scene)return 0;
    *entry=pool_ref(slot->ce);
    return 1;
}

// Released entries are left out: a slot resolves to none of those whose content the CPU provides (slot_resolve's stale
// rule), and the game may be unmapping their storage.
// NX2NAVI_POOL_PRESNAP=1 (default), 0, ab: the check takes the write-watch snapshot of an entry's regions that have
// none in this submission yet before it looks at them (one exclusive hold of the generation table's lock for the list),
// so an unchanged entry in such a region passes there. Without it 97 % of the 5,600 entries missed the region check for
// want of a snapshot and went the long way, one entry and one lock at a time. With it 97 % pass, 3.5 snapshot queries
// a submission: the check 0.50 to 0.19 ms a submission, the replay thread -0.37 ms against the control.
static int pool_presnap(void) {
    static int mode = -1;
    if (mode < 0) mode = rt_knob("POOL_PRESNAP", "1");
    return RT_KNOB_ON(mode);
}

// The submission being recorded checked the pool's entries by this list: for the idle clock it walked the pool
// (vk_texture_new_submit).
static int pool_by_list;

static int pool_index_compare(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

// Resolve highest indices first: unlisting an image can move the last entry into its slot.
// Each selected entry has exactly one dependency node. For dense lists, enumerate bits in
// index order instead of repeatedly comparing the same indices under the texture lock.
static void pool_order_candidates(int count) {
    if (count < 2) return;
    size_t words = ((size_t)npent + 31) / 32;
    if (count <= 32 || (size_t)count < words) {
        qsort(pq, (size_t)count, sizeof *pq, pool_index_compare);
        return;
    }
    unsigned *bits = (unsigned *)(pq + cpent);
    memset(bits, 0, words * sizeof *bits);
    for (int i = 0; i < count; i++)
        bits[pq[i] >> 5] |= 1u << (pq[i] & 31);
    int out = 0;
    for (size_t w = 0; w < words; w++)
        for (unsigned v = bits[w]; v; v &= v - 1)
            pq[out++] = (int)(w * 32 + __builtin_ctz(v));
}

int vk_texture_pool_fresh_locked(void) {
    source_changes_apply();
    int nq = 0, ps = pool_presnap();
    int mode = pool_deps_mode(), indexed = mode && ps && vk_mem_dependency_serial();
    int timing = mode && pool_deps_timing();
    uint64_t t0 = timing ? kern_now_ns() : 0;
    pool_by_list = 1;
    if (ps) vk_mem_gen_lock();
    else vk_mem_gen_lock_shared();
    if (indexed) {
        int original = pool_deps_original_order();
        if (original) for (int i = 0; i < npent; i++)
            if (pent[i].ok) n_presnap_q += vk_mem_snap_range_locked(pent[i].addr, pent[i].size, submit_epoch);
        pool_deps_observe(!original);
        if (!pool_deps_serial) indexed = 0, pool_deps_epoch = 0;
    }
    else pool_deps_epoch = 0;
    uint64_t t1 = timing ? kern_now_ns() : 0;
    if (mode) PD.calls++, PD.entries += (uint64_t)npent;
    if (indexed && mode >= 2) {
        for (uint32_t id = fresh_deps_first(pool_deps); id;) {
            uint32_t next = fresh_deps_next(pool_deps, id);
            Tex *e = (Tex *)fresh_deps_owner(pool_deps, id);
            int i = e->pidx - 1;
            const PEnt *p = &pent[i];
            int why = p->ok ? vk_mem_unchanged_why_locked(p->addr, p->size, p->since, submit_epoch) : 0;
            if (!p->ok || why) {
                n_pool_miss[p->ok ? why : 0]++;
                pq[nq++] = i;
            } else fresh_deps_clean(pool_deps, id);
            id = next;
        }
        if (mode == 4) for (int i = 0; i < npent; i++) {
            const PEnt *p = &pent[i];
            if (p->e->released) continue;
            int required = !p->ok || vk_mem_unchanged_why_locked(p->addr, p->size, p->since, submit_epoch);
            if (required && !fresh_deps_dirty(pool_deps, p->dep))
                rt_fatal("vk: texture dependency worklist omitted a required entry");
            PD.verified++;
        }
    } else for (int i = 0; i < npent; i++) {
        const PEnt *p = &pent[i];
        if (p->e->released) continue;
        if (p->ok) {
            if (ps) n_presnap_q += vk_mem_snap_range_locked(p->addr, p->size, submit_epoch);
            int why = vk_mem_unchanged_why_locked(p->addr, p->size, p->since, submit_epoch);
            if (!why) {
                if (indexed) fresh_deps_clean(pool_deps, p->dep);
                continue;
            }
            n_pool_miss[why]++;
        } else {
            n_pool_miss[0]++;
        }
        pq[nq++] = i;
    }
    if (ps) vk_mem_gen_unlock();
    else vk_mem_gen_unlock_shared();
    if (indexed && mode >= 2) pool_order_candidates(nq);
    uint64_t t2 = timing ? kern_now_ns() : 0;
    if (mode) PD.candidates += (uint64_t)nq;
    n_pool_skips += (uint64_t)(npent - nq);
    for (int k = nq; k-- > 0;) {   // from the end: an entry leaving swaps the last one into its place
        int i = pq[k];
        PEnt *p = &pent[i];
        Tex *e = p->e;
        if (e->pub.gpu_owned) {
            pool_unlist(e);
            continue;
        }
        if (e->released) continue;
        uint64_t authority = rc_registry_authority_epoch(rc_registry_runtime());
        if (!e->uploaded || e->checked != submit_epoch || !source_binding_ready(e)) {
            make_fresh_snap(e);
            if (tex_deferred) continue;
            e->checked = submit_epoch;
            e->checked_authority = authority;
            n_pool_checks++;
        }
        p->since = e->wgen, p->ok = e->uploaded;
    }
    if (indexed) {
        vk_mem_gen_lock_shared();
        // Certify only nodes that passed the authoritative predicate. Untracked or not-yet-uploaded entries remain
        // on the queue. Later observations require a regional check before a downstream certificate can be used.
        for (uint32_t id = fresh_deps_first(pool_deps); id;) {
            uint32_t next = fresh_deps_next(pool_deps, id);
            Tex *e = (Tex *)fresh_deps_owner(pool_deps, id);
            const PEnt *p = &pent[e->pidx - 1];
            if (!e->released && p->ok && !vk_mem_unchanged_why_locked(p->addr, p->size, p->since, submit_epoch))
                fresh_deps_clean(pool_deps, id);
            id = next;
        }
        vk_mem_gen_unlock_shared();
    }
    if (timing) PD.observe_ns += t1 - t0, PD.select_ns += t2 - t1, PD.refresh_ns += kern_now_ns() - t2;
    pool_touch();
    return npent;
}

// slot_resolve's last answer was none because of its stale rule (vk_texture_slot_retry_locked)
static int resolve_stale;

// NX2NAVI_TRACE=perf, since the last perf line: slots a finalize marked (its own texture object's), slots at the storage
// with the same parameters registered with another texture object, which a finalize leaves current
// (vk_texture_release), and lookups the stale rule answered with the stand-in (slot_resolve). _hm: of them, the
// terrain's streamed heightmaps (R32F 260x260), whose stand-in draws a chunk of ground at height zero.
static uint64_t n_fin_own, n_fin_other, n_fin_other_hm, n_stale, n_stale_hm, n_stale_kept;
static int terrain_heightmap(const tex_t *t) {
    return t->d.format == NVN_FORMAT_R32F && t->d.width == 260 && t->d.height == 260;
}

int vk_texture_slot_retry_locked(int id) {
    if (id < 0 || id >= ntslots || !tslots[id].used || !tslots[id].t.mem) return -1;
    resolve_stale = 0;
    if (vk_texture_by_id_locked(id, NULL, NULL)) return 1;
    return resolve_stale ? -1 : 0;
}

static void retire_remove(Tex *e);

static void free_tex(Tex *e, int retained_output) {
    storage_host_init_drop(e);
    if (e->pin_detached) image_holds_end(e);
    alias_fragment_forget(e);
    mem_backing_release(&e->image_host_backing);
    free(e->image_device_intervals);
    e->image_device_intervals = NULL;
    e->image_device_count = 0;
    free(e->image_private_mapping);
    e->image_private_mapping = NULL;
    e->image_private_mapping_count = 0;
    if (e->material) content_release(e, e->reclaim);
    else if (!retained_output) {
        if (vk_mem_image_held(e->pub.image)) vk_exec_texture_publications_request_reclaim();
        if (e->pub.image) vk_exec_image_gone(e->pub.image);
        vk_defer_image_reclaim(e->pub.image, e->alloc, e->reclaim ? e->bytes : 0);
    }
    content_source_discard(e);
    source_registration_release(e);
    free(e->source_spans);
    e->source_spans = NULL;
    while (e->flat3d) {
        TextureFlat3D *copy = e->flat3d;
        e->flat3d = copy->next;
        flat3d_retire(copy);
    }
    free(e->snap);
    // Replay and DLSS can keep &pub through the recorded part. The storage and record retire with their actual work.
    e->pub.gone = 1;
    vk_defer_free(e);
}

static void pin_owner_release(void *owner) {
    Tex *e = owner;
    lock();
    if (e->pending_write) rt_fatal("vk: texture pin released before its pending write settled");
    e->pin_owned = 0;
    if (e->pin_detached) free_tex(e, 0);
    unlock();
}

static void destroy_tex(Tex *e) {
    texture_registration_source_clear(e);
    if (e->retiring) retire_remove(e);
    pool_unlist(e);
    pool_forget(e);
    const int retained = native_texture_output_transfer(e);
    own_remove(e);
    gwin_remove(e);
    n_site[0]++;
    tex_gen_bump(e->key.addr);
    nvn_hm_del(&by_key, &e->key);
    Tex *head = nvn_hm_get(&by_addr, &e->key.addr);
    if (head == e) {
        if (e->next_at) nvn_hm_put(&by_addr, &e->key.addr, e->next_at);
        else nvn_hm_del(&by_addr, &e->key.addr);
    } else {
        for (Tex *p = head; p; p = p->next_at)
            if (p->next_at == e) { p->next_at = e->next_at; break; }
    }
    if (e->released) nreleased--, rel_unlink(e);
    if (e->pin_owned) {
        e->pin_detached = 1;
        e->next_at = NULL;
        e->gpu_dirty = 0;
        e->reclaim = 0;
        return;
    }
    free_tex(e, retained);
}

// ---- a flat texture sampled as a 3D one
// Maxwell samples a texture by its own descriptor, whatever the shader's instruction says: a 2D texture under a 3D
// sample gives its texel at (u, v), and the third coordinate does nothing. Vulkan has no 3D view of a 2D image, so
// get_view (vk_exec_draw.c) otherwise has no view for such a binding and samples a stand-in.
// A derived 3D instance contains one source layer at one ordered content version. Copies record on the
// consuming scene's command buffer after preceding producers, never in an upload submitted before that scene.
#define FLAT3D_MAX (1024u * 1024u)
static volatile int32_t n_flat3d;

static void flat3d_retire(TextureFlat3D *copy) {
    if (copy->material) {
        if (texture_material_release(copy->material, 1)) content_retire(copy->material);
    } else {
        vk_exec_image_gone(copy->image.image);
        vk_defer_image(copy->image.image, copy->allocation);
    }
    copy->image.gone = 1;
    vk_defer_free(copy);
}

static int flat3d_current(const Tex *source, const TextureFlat3D *copy, RcRegistryPosition position, int strict) {
    if (copy->image.gone || copy->source != source->pub.image || copy->upload != source->n_up) return 0;
    if (copy->material) {
        if (!source->material || !source->material->resident.instance ||
            source->material->resident.instance->value.id != copy->source_instance ||
            (!rc_registry_position_valid(position) || (copy->position.scene != position.scene &&
             !rc_registry_position_handed(rc_registry_runtime(), copy->position)))) return 0;
    }
    int ordered = source->pub.gpu_owned || source->content_revision || source->material_writable || !from_storage(source);
    if (!ordered && copy->ordered) return 0;
    if (ordered) {
        // Parallel workers can announce later writes before this operation reaches its turn. An ordered copy is
        // valid only for its consuming operation; pass preparation in that operation can announce its own write.
        return rc_registry_position_valid(position) && !rc_registry_position_compare(position, copy->position) &&
            (!strict || (copy->ordered && copy->revision == source->content_revision));
    }
    return copy->revision == source->content_revision;
}

static int flat3d_material_attach(uint64_t source_instance, TextureFlat3D *copy, const VkImageCreateInfo *ci) {
    TextureMaterial *material = malloc(sizeof *material);
    if (!material) return 0;
    ImgKey key;
    img_key_of(ci, &key);
    VmaAllocationInfo allocation;
    vmaGetAllocationInfo(vk_ctx()->vma, copy->allocation, &allocation);
    if (!texture_material_init(material, &material_ledger, copy->image.image, copy->allocation, &key, allocation.size, 1)) {
        free(material);
        return 0;
    }
    texture_material_require(rc_lifetime_recovery_set(&material->lifetime, material->id, RC_LIFETIME_RECOVERY_NONE));
    material->ready = 1;
    copy->material = material;
    copy->allocation = 0;
    copy->source_instance = source_instance;
    content_use_image_add(material->resident.instance);
    return 1;
}

static int flat3d_recipe(const VkTexImage *image, uint32_t layer, VkImageCreateInfo *info) {
    static int on = -1;
    if (on < 0) on = rt_knob("TEX_FLAT3D", "1") == 1;
    if (!on || !image || image->gone || !image->image || image->type != VK_IMAGE_TYPE_2D || image->samples > 1 ||
        image->aspect != VK_IMAGE_ASPECT_COLOR_BIT || image->block_views || format_compressed(image->format) ||
        (uint64_t)image->width * image->height > FLAT3D_MAX || layer >= image->layers ||
        !image->levels || image->levels > 16) return 0;
    *info = (VkImageCreateInfo){.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_3D,
        .format = image->format, .extent = {image->width, image->height, 1}, .mipLevels = image->levels,
        .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    return 1;
}

static void flat3d_record(const VkTexImage *img, TextureFlat3D *copy, const VkImageCreateInfo *ci,
                          uint32_t layer, VkCommandBuffer cb, RcRegistryPosition position) {
    VkTexImage *f = &copy->image;
    f->type = VK_IMAGE_TYPE_3D; f->view_type = VK_IMAGE_VIEW_TYPE_3D; f->depth = f->layers = 1;
    f->usage = ci->usage; f->bound = f->block_views = f->fb_usage = f->fb_learned = f->gone = 0;
    VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_NONE, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = f->image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                           .pImageMemoryBarriers = &ib};
    vkCmdPipelineBarrier2(cb, &di);
    VkImageCopy regions[16];
    for (uint32_t level = 0; level < img->levels; level++) {
        regions[level] = (VkImageCopy){.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1},
            .extent = {mip(img->width, level), mip(img->height, level), 1}};
    }
    barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    vkCmdCopyImage(cb, img->image, VK_IMAGE_LAYOUT_GENERAL, f->image, VK_IMAGE_LAYOUT_GENERAL,
                   img->levels, regions);
    barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
    copy->source = img->image;
    copy->layer = layer;
    copy->position = position;
    log_limited(&n_flat3d, "texture %#llx layer %u: immutable 3D sampling copy recorded at scene %llu operation %llu",
        (unsigned long long)img->addr, layer, (unsigned long long)position.scene, (unsigned long long)position.ordinal);
}

static const VkTexImage *texture_flat3d_prepare(const VkTexImage *img, Tex *e, uint32_t layer,
                                               VkCommandBuffer ordered_cb, int required) {
    VkImageCreateInfo ci;
    if (!flat3d_recipe(img, layer, &ci)) return NULL;
    // The argument may be an immutable value capture, not the first member of a live Tex.
    int selected = e != NULL;
    if (!e) {
        e = nvn_hm_get(&by_addr, &img->addr);
        while (e && (e->pub.image != img->image || e->pub.gone)) e = e->next_at;
    }
    if (!e) return NULL;
    int owned = selected && e->material && e->material->ready && e->material->resident.instance;
    RcRegistryPosition position = vk_exec_resource_position();
    TextureFlat3D **link = &e->flat3d;
    while (*link && (*link)->layer != layer) link = &(*link)->next;
    TextureFlat3D *old = *link;
    // An earlier compatibility image has no material captures. Create its exact successor at an ordered
    // copy point rather than changing the ownership contract of descriptors which may already refer to it.
    if (old && (!owned || old->material) && flat3d_current(e, old, position, ordered_cb || required != 1)) {
        return &old->image;
    }
    if (!ordered_cb || vk_exec_turn_due() || !rc_registry_position_valid(position)) {
        if (required || ordered_cb) tex_deferred = 1;
        return NULL;
    }
    TextureFlat3D *copy = calloc(1, sizeof *copy);
    if (!copy) { if (required) tex_deferred = 1; return NULL; }
    copy->image = e->pub;
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (texture_image_allocate(vk_ctx(), &ci, &ai, &copy->image.image, &copy->allocation,
                               required, "3D sampling", NULL) != VK_SUCCESS) {
        free(copy);
        if (required) tex_deferred = 1;
        return NULL;
    }
    if (owned && !flat3d_material_attach(e->material->resident.instance->value.id, copy, &ci)) {
        resource_core_vma_destroy_image(vk_ctx()->vma, copy->image.image, copy->allocation);
        free(copy);
        if (required) tex_deferred = 1;
        return NULL;
    }
    if (copy->material) {
        const VkImage images[] = {img->image, copy->image.image};
        vk_texture_use_images(images, 2); // The actual GPU copy owns both physical instances.
    }
    flat3d_record(img, copy, &ci, layer, ordered_cb, position);
    copy->revision = e->content_revision; copy->upload = e->n_up;
    copy->ordered = e->pub.gpu_owned || e->content_revision || e->material_writable || !from_storage(e);
    copy->next = old ? old->next : NULL;
    *link = copy;
    if (old) flat3d_retire(old);
    tex_gen_bump(e->key.addr);
    return &copy->image;
}

const VkTexImage *vk_texture_flat3d_locked(const VkTexImage *img, uint32_t layer,
                                          VkCommandBuffer ordered_cb, int required) {
    return texture_flat3d_prepare(img, NULL, layer, ordered_cb, required);
}

const VkTexImage *vk_texture_flat3d_selected_locked(const VkTexImage *img, VkTextureReadKey key, uint32_t layer,
                                                    VkCommandBuffer ordered_cb, int required) {
    if (!key.canonical || !img) return vk_texture_flat3d_locked(img, layer, ordered_cb, required);
    const TexSlot *slot = texture_read_key_slot(key);
    Tex *source = slot ? texture_read_key_source(slot, img->image) : NULL;
    if (!source) {
        if (required) tex_deferred = 1;
        return NULL;
    }
    return texture_flat3d_prepare(img, source, layer, ordered_cb, required);
}

// ---- origins (NX2NAVI_TRACE=perf; a run without it tests the flag and counts the drops, nothing more)
// A texture drawn without its content leaves nothing in the log: no call fails and the image exists. What can still be
// told afterwards is where the entry came from, so each entry keeps how it was made and how its content started
// (og_*, had), and the last DROPS_N destroyed entries keep their descriptor and the reason they went. An entry made
// for a descriptor that is still in that ring says which drop it follows (origin_made), and the lines about one
// address list what was dropped there (others_at). The users are marks_check, which names an entry a shader sampled
// while nothing had ever put content into its image, and the lines of start_at.
#define DROPS_N 4096
typedef struct { uint64_t kh, addr, frame; uint32_t format, flags, w, h; uint8_t why, mirrored, released; } DropRec;
static DropRec drops[DROPS_N];
static uint64_t ndrops;
static uint64_t n_drop_by[DROP_N];   // entries destroyed since the last perf line, by reason
static const char *const drop_names[DROP_N] = {
    "", "past RELEASED_MAX released entries", "past the released entries' size cap", "under commit pressure",
    "under VRAM pressure", "idle, under VRAM pressure", "idle, under commit pressure", "unsampled (disuse)",
    "overwritten at another address", "replaced by another descriptor at its address", "its image went to another texture",
    "its storage went", "made whole again (texture detail)", "shutdown"};
static const char *const start_names[START_N] = {
    "started on its own", "filled from storage over a live entry", "content copied from a live entry",
    "content copied from a released entry", "started empty over a live entry", "started empty over a released entry",
    "content copied from the released CPU-written entry it replaced (split fill)", "filled from its storage (split fill)"};
const char *vk_texture_start_name(int start) { return start >= 0 && start < START_N ? start_names[start] : "?"; }
const char *vk_texture_drop_name(int why) { return why >= 0 && why < DROP_N ? drop_names[why] : "?"; }

// An entry's event for the flight recorder (flight.h flight_tex, FLIGHT_TF_*): a no-op while the recorder is off.
static void flight_ev(const Tex *e, int kind, uint32_t detail, uint32_t us) {
    if (!flight_on) return;
    uint32_t fl = (e->f.depth ? FLIGHT_TF_DEPTH : 0) | (e->f.stencil ? FLIGHT_TF_STENCIL : 0) |
                  (e->pub.mirrored ? FLIGHT_TF_MIRRORED : 0) | (e->bound_to ? FLIGHT_TF_BOUND : 0) |
                  (e->f.astc_bw ? FLIGHT_TF_ASTC : 0) | (e->pub.gpu_owned ? FLIGHT_TF_GPU : 0);
    flight_tex(kind, e->key.addr, (uint32_t)e->t.d.format, e->pub.width, e->pub.height, e->pub.layers, fl, detail, us);
}

static uint64_t frames_now(void) { return __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED); }

static uint64_t key_hash(const TexKey *k) {   // FNV-1a; make_key zeroes the key's padding
    uint64_t h = 0xcbf29ce484222325ull;
    const uint8_t *b = (const uint8_t *)k;
    for (size_t i = 0; i < sizeof *k; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

// Drops for a low commit that come back (tex_lock held throughout). A texture dropped because the system's commit ran
// low frees its memory only for as long as the game does not ask for it again; when it does, it is made and uploaded
// again and holds the same memory as before. With other programs holding 49 of an 84 GB limit, the commit sat at the
// low line for whole sessions: 340 to 590 released textures a second went, most were made again within seconds (178
// re-uploads a second against 21 without the drops), and the uploads inside the draws held the texture lock and the
// game's threads behind it, a 35-45 ms frame several times a second, while the commit stayed where it was.
// So each drop under the commit rule notes its texture (by its key, CB_SLOTS slots, the newest wins), and a texture
// made again within CB_WITHIN presents counts as come back. Over each CB_PERIOD, when at least CB_MIN_DROPS went and
// half or more came back, the commit drops (released entries and idle live ones) pause for CB_HOLD_MIN presents,
// doubled at each such period up to CB_HOLD_MAX; a period in which fewer came back ends the doubling. Below half the
// low line (commit_critical) nothing pauses: there the commit running out ends the game.
#define CB_SLOTS 8192
#define CB_WITHIN PRESENTS(600)
#define CB_PERIOD PRESENTS(240)
#define CB_MIN_DROPS 64
#define CB_HOLD_MIN PRESENTS(600)
#define CB_HOLD_MAX PRESENTS(7200)
static struct { uint64_t kh, frame; } cb_slot[CB_SLOTS];
static uint64_t cb_drops, cb_backs, cb_t0, cb_hold, cb_hold_until;
static uint64_t n_commit_back, n_commit_held;   // since the last perf line
static int commit_critical, cb_logs;

static uint64_t cb_key(const Tex *e) { return key_hash(&e->key) ^ (e->key.addr * 0x9e3779b97f4a7c15ull); }

static void commit_drop_note(const Tex *e) {
    uint64_t kh = cb_key(e);
    cb_slot[kh & (CB_SLOTS - 1)].kh = kh, cb_slot[kh & (CB_SLOTS - 1)].frame = frames_now() | 1;
    cb_drops++;
}

static void commit_back_note(const Tex *e) {   // a new entry
    uint64_t kh = cb_key(e), now = frames_now();
    typeof(cb_slot[0]) *s = &cb_slot[kh & (CB_SLOTS - 1)];
    if (s->kh != kh || !s->frame || now - s->frame > CB_WITHIN) return;
    s->frame = 0;
    cb_backs++, n_commit_back++;
}

// 1 while the commit drops pause (above); judges the period that ended.
static int commit_drops_held(void) {
    uint64_t now = frames_now();
    if (now - cb_t0 >= CB_PERIOD) {
        if (cb_drops >= CB_MIN_DROPS && cb_backs * 2 >= cb_drops) {
            cb_hold = cb_hold ? (cb_hold * 2 < CB_HOLD_MAX ? cb_hold * 2 : CB_HOLD_MAX) : CB_HOLD_MIN;
            cb_hold_until = now + cb_hold;
            if (cb_logs < 12) {
                cb_logs++;
                rt_log("vk: commit low, but %llu of the %llu textures dropped for it were made again within %llu presents: "
                       "the commit drops pause for %llu presents", (unsigned long long)cb_backs,
                       (unsigned long long)cb_drops, (unsigned long long)CB_WITHIN, (unsigned long long)cb_hold);
            }
        } else if (cb_drops >= CB_MIN_DROPS) {
            cb_hold = 0;
        }
        cb_t0 = now, cb_drops = cb_backs = 0;
    }
    if (commit_critical || now >= cb_hold_until) return 0;
    n_commit_held++;
    return 1;
}

// destroy_tex with the reason, which every caller gives.
// An entry the GPU drew into since its last write-back holds texels its storage lacks. Dropped for a reason that leaves
// the storage to the game (a budget, a commit or video memory squeeze, its release, a replacement at its address), a
// texture the game makes again from that storage (the drawn-once maps the fence write-back is for, moved or remade)
// would start from what the storage held before the GPU drew. Such an entry goes back first when the fence write-back
// would take it (wb_wanted) and the CPU has not rewritten its storage since; the commit drop pause above counts it the
// same either way. Not an entry another target drew over (DROP_OVERWRITTEN: the storage is the newer one's), nor at
// shutdown.
static int wb_wanted(const Tex *e);
static void wb_cfg_init(void);
static int storage_rewritten(const Tex *e, uint32_t since, uint32_t *now);
static void write_back_n(Tex **v, int n);
static uint64_t n_drop_wb;   // entries written back before their drop since the last perf line

static void drop_tex(Tex *e, int why) {
    e->reclaim = why == DROP_CAP || why == DROP_COMMIT || why == DROP_VRAM ||
                 why == DROP_IDLE_COMMIT || why == DROP_IDLE_VRAM;
    flight_ev(e, FLIGHT_TEX_DROP, (uint32_t)why, 0);
    if (why == DROP_COMMIT || why == DROP_IDLE_COMMIT) commit_drop_note(e);
    if (e->gpu_dirty && why != DROP_OVERWRITTEN && why != DROP_SHUTDOWN &&
        (!e->pin_owned || mem_backing_current(e->image_host_backing))) {
        uint32_t now;
        wb_cfg_init();
        if (storage_rewritten(e, e->gpu_gen, &now) == 1) e->gpu_dirty = 0;
        else if (wb_wanted(e)) write_back_n(&e, 1), n_drop_wb++;
    }
    n_drop_by[why]++;
    if (rt_trace & RT_TRACE_PERF)
        drops[ndrops++ % DROPS_N] = (DropRec){key_hash(&e->key), e->key.addr, frames_now(), (uint32_t)e->t.d.format,
                                              (uint32_t)e->t.d.flags, e->t.d.width, e->t.d.height, (uint8_t)why,
                                              e->pub.mirrored, e->released != 0};
    destroy_tex(e);
}

// A new entry: the frame, and the drop of its descriptor's last entry when the ring still holds it.
static void origin_made(Tex *e) {
    e->og_frame = frames_now();
    commit_back_note(e);
    if (!(rt_trace & RT_TRACE_PERF)) return;
    uint64_t kh = key_hash(&e->key), n = ndrops < DROPS_N ? ndrops : DROPS_N;
    for (uint64_t i = 1; i <= n; i++) {   // newest first
        const DropRec *r = &drops[(ndrops - i) % DROPS_N];
        if (r->kh != kh || r->addr != e->key.addr) continue;
        e->og_drop = r->why, e->og_drop_frame = r->frame;
        return;
    }
}

// "fmt 0x25 (vk 37) 256x256x1, 9 levels, 1 layers, target 1, samples 0, flags 0x1, pool flags 0x22"
static int desc_text(char *out, size_t n, const Tex *e) {
    const nvn_texdesc *d = &e->t.d;
    return snprintf(out, n, "fmt %#x (vk %d) %ux%ux%u, %u levels, %u layers, target %d, samples %d, flags %#x, pool flags %#x",
                    d->format, (int)e->f.vk, d->width, d->height, d->depth, e->pub.levels + e->pub.skip, e->pub.layers,
                    d->target, d->samples, (unsigned)d->flags, (unsigned)e->t.pool_flags);
}

// "made at frame 100 again after a drop at frame 90 (under commit pressure); started empty over a released entry; ..."
static int origin_text(char *out, size_t n, const Tex *e) {
    int k = snprintf(out, n, "made at frame %llu", (unsigned long long)e->og_frame);
    if (e->og_drop && k < (int)n)
        k += snprintf(out + k, n - (size_t)k, " again after a drop at frame %llu (%s)", (unsigned long long)e->og_drop_frame,
                      drop_names[e->og_drop]);
    if (k < (int)n) k += snprintf(out + k, n - (size_t)k, "; %s", start_names[e->og_start]);
    if (e->og_reimg && k < (int)n) k += snprintf(out + k, n - (size_t)k, "; with a released entry's image");
    if (e->og_backs && k < (int)n)
        k += snprintf(out + k, n - (size_t)k, "; taken back %u times, last at frame %llu", e->og_backs,
                      (unsigned long long)e->og_back_frame);
    return k < (int)n ? k : (int)n - 1;
}

// Whether nothing ever put content into e's image: an entry the CPU writes that was not uploaded, or one it does not
// write, at an address the CPU can see, that the GPU never wrote and that got no copy, no texels and no split fill.
static int no_content(const Tex *e) {
    if (e->pub.gpu_owned) return 0;
    if (e->pub.mirrored) return !e->uploaded;
    return !e->had && !(e->sfill && e->uploaded) && e->key.addr && !nvn_gpu_only(e->key.addr);
}

// Lines per address for one kind of event: up to `most` each, in a table of the first SAID_N addresses that had one
// (a later address always gets its line), so a session's limit is by address, not a count of lines.
#define SAID_N 4096
typedef struct { uint64_t addr[SAID_N]; uint16_t n[SAID_N]; } SaidAt;
static int said_at(SaidAt *s, uint64_t addr, unsigned most) {
    uint32_t i = (uint32_t)(addr * 0x9E3779B97F4A7C15ull >> 52);
    for (int probe = 0; probe < 64; probe++, i = (i + 1) % SAID_N) {
        if (s->addr[i] && s->addr[i] != addr) continue;
        s->addr[i] = addr;
        return s->n[i] < most ? (s->n[i]++, 1) : 0;
    }
    return 1;
}

// The other descriptors at e's address: every entry in the cache with its state, and what the ring knows was dropped
// there, newest first. skip: an entry the caller describes itself (NULL: none).
static int others_at(char *out, size_t n, const Tex *e, const Tex *skip) {
    int k = 0, any = 0;
    out[0] = 0;
    for (const Tex *p = nvn_hm_get(&by_addr, &e->key.addr); p && k < (int)n - 1; p = p->next_at) {
        if (p == e || p == skip) continue;
        k += snprintf(out + k, n - (size_t)k, "%s[%s%s%s%s: fmt %#x flags %#x %ux%u, %s, %s]", any++ ? " " : "",
                      p->released ? "released" : "live", p->superseded ? ", superseded" : "", p->retiring ? ", retiring" : "",
                      p->pub.gpu_owned ? ", GPU-written" : "", p->t.d.format, (unsigned)p->t.d.flags, p->t.d.width,
                      p->t.d.height, p->pub.mirrored ? (p->uploaded ? "CPU-written, uploaded" : "CPU-written, not uploaded")
                                                     : (no_content(p) ? "not CPU-written, no content" : "not CPU-written"),
                      start_names[p->og_start]);
    }
    uint64_t have = ndrops < DROPS_N ? ndrops : DROPS_N;
    int listed = 0;
    for (uint64_t i = 1; i <= have && listed < 4 && k < (int)n - 1; i++) {
        const DropRec *r = &drops[(ndrops - i) % DROPS_N];
        if (r->addr != e->key.addr) continue;
        k += snprintf(out + k, n - (size_t)k, "%s[dropped at frame %llu (%s): fmt %#x flags %#x %ux%u, %s%s]", any++ ? " " : "",
                      (unsigned long long)r->frame, drop_names[r->why], r->format, r->flags, r->w, r->h,
                      r->mirrored ? "CPU-written" : "not CPU-written", r->released ? ", released then" : ", live then");
        listed++;
    }
    if (!any) k = snprintf(out, n, "none");
    return k < (int)n ? k : (int)n - 1;
}

// Released entries with another descriptor at the same address are replaced; past RELEASED_MAX released entries one
// goes at each release (it comes back on demand, a mirrored one re-uploaded from its storage). NX2navi
// finalizes and initializes transient textures every frame, so a released entry is mostly taken back within frames.
// Dropping all of them at once when the count passed 4096 destroyed thousands of images in one frame: 333-422 ms
// frames every 40-50 s on a GTX 1050 Ti, then the textures still in use were created and uploaded again.
//
// The one that goes is the oldest release that nothing sampled or drew into lately (samp_frame) or whose content is
// gone (overwritten), not the oldest release as such. A released entry is not dead to the game (reclaim_released, below, has the
// reasons): a descriptor registered for it still resolves to it. Ocarina reads its scene picture in every frame through
// a second descriptor at the picture's address (RGB9E5, 1920x1080, the input of its own upscaler) whose entry was
// released once, a few seconds into the area, and was looked up from then on: it headed the list for the rest of
// the session. One frame at the limit, as it was:
//   1. the count of released entries passes RELEASED_MAX at a release, and the head of the list, that entry, is
//      destroyed although the frame before sampled it;
//   2. later in the frame the game's descriptor is looked up, finds no entry, and one is made again; its content is
//      copied from the released scene target at its address (start_at);
//   3. the frame comes out with the 3D scene black and the interface intact; the next one is whole again. Why the
//      frame with the remade entry is black was not traced.
// The count reaches the limit where released entries pile up: with the game's own upscaler in use (upscaler = fsr)
// its render targets lie at new addresses in every frame, 2 to 13 new entries a frame, and the count went from 540
// to 2,040 within 2,400 frames in Hyrule Field. Measured there (RTX 5090, 2026-11-11, Link running, 13,630 frames
// kept of each run): 8 black frames in 5 of 7 runs. Where the remake was logged (3 runs, 4 black frames) each is the
// frame after it, and where the drop was logged (2 runs) it is this sweep taking that entry as the count first
// reaches the limit; in one of the two runs without a black frame that came after the frames kept. With the rule
// below a run of 18,730 frames dropped 834 released entries past the limit from frame 11,600 on and showed no black
// frame. A session with DLSS as the upscaler had the same black frame at Lon Lon Ranch while its log showed 2,032 to
// 2,047 released entries, kept there by a low system commit; that it is the same drop is read from those counts, not
// logged.
// "Lately" is by sampling, not by lookups. The first form of this rule spared every entry a lookup still reached
// (idle), and the texture pool's refresh looks up every registered slot in each submission that draws through the
// pool: an entry whose descriptor the game merely leaves registered counts as looked up for good. With the game's own
// upscaler in use its render targets move to new addresses in every frame and each leaves such an entry behind, 3 to
// 7 a frame: over a town all 2,049 released entries were "looked up", the sweep fell back to the oldest lookup, which
// among entries all stamped in the same submission is no order at all, and took entries still drawn: 200 to 450 a
// window of 60 frames, with buildings black or wrongly lit for single frames. samp_frame is stamped when a marked
// shader samples the entry's slot (vk_pool_marks_read) and by every lookup that is not the pool refresh (touch: a
// draw's fixed binding, a render target, a copy), so a target the game draws into or reads is recent by it and one
// it only keeps registered is not.
// With this rule a player's session of 30,000 frames through eight areas kept the list at its limit, dropped
// 50,182 entries past it, and showed none of those frames (2026-11-11, a hand test; no scripted run was made).
// When every released entry was sampled within SWEEP_UNSAMPLED presents, the one sampled longest ago goes.
//
// That rule holds from RELEASED_HARD entries on. Between RELEASED_MAX and RELEASED_HARD only an entry that loses
// nothing goes: one that comes back intact or an overwritten one, released STALE_FRAMES presents ago or earlier (a
// younger one is mostly taken back within frames). An entry whose content exists only in its image can be used again
// long after anything sampled it. In Kokiri Forest the count stays at RELEASED_MAX, and two render targets at one
// address (a 40x24x64 volume and a 2240x1260 picture), released at the area's load and last sampled within seconds
// of it, went as unsampled about two minutes later; the game used them again after that, they were made again empty,
// and one frame came out with the scene black. On an 85 s route there (Link running, six runs a batch): a black
// frame in 10 of 24 runs with the oldest release going; in 1 of 12 with the unsampled one going (the two targets went
// in 7 of those runs and were made again empty in 4; the black frame is one in which the sweep took a row of render
// targets); in 0 of 18 with such entries kept. Kept, the count reached 6,200 in the runs that pass the busiest part
// of the route early and 2,300 to 2,500 in the others; frame times and the peak of the device memory in use were the
// same in all three forms, the device memory at the end of a run 0.3 to 0.5 GiB higher with 6,200 kept.
// A kept entry bound into pool memory owns no memory and goes with its pool (vk_texture_range_gone); the memory of
// the others is bounded by NX2NAVI_TEX_RELEASED_MB (reclaim_released).
// Each call looks at up to SWEEP_LOOK entries from where the last one stopped (sweep_at; rel_unlink moves it off an
// entry that leaves): with thousands of entries that stay, a walk from the head at every release would cross them all.
// RELEASED_MAX is the floor of that limit; released_max raises it by the card (NX2NAVI_TEX_RELEASED_MAX sets it).
#define RELEASED_MAX 2048
#define RELEASED_MAX_TOP 8192
#define RELEASED_HARD 16384
#define SWEEP_LOOK 64
#define SWEEP_UNSAMPLED PRESENTS(120)

static int comes_back_intact(const Tex *e);

static uint64_t stale_after(const Tex *e);

// The limit of released entries past which the sweep drops those that lose nothing: one per 2 MiB of the video memory
// budget, from RELEASED_MAX to RELEASED_MAX_TOP. In Castle Town market on a 16 GB card (RTX 5060 Ti) with 2048 the
// sweep dropped 412 entries in a session and a few textures blinked black for a moment; with 8192 (and
// NX2NAVI_TEX_RELEASED_MB = 4096) it dropped none, 6,863 were kept and none blinked. Their memory stays bounded by
// NX2NAVI_TEX_RELEASED_MB and the VRAM pressure. Read once the budget is known.
static int released_max(void) {
    static int max;
    if (max) return max;
    const char *s = cfg_get("NX2NAVI_TEX_RELEASED_MAX");
    if (s && *s) {
        long long n = atoll(s);
        max = n < 1 ? 1 : n > RELEASED_HARD ? RELEASED_HARD : (int)n;
    } else {
        uint64_t vused = 0, vbudget = 0;
        int exact = 0;
        if (!vk_mem_vram(&vused, &vbudget, &exact) || !vbudget) return RELEASED_MAX;
        long long n = (long long)(vbudget >> 21);
        max = n < RELEASED_MAX ? RELEASED_MAX : n > RELEASED_MAX_TOP ? RELEASED_MAX_TOP : (int)n;
    }
    rt_log("vk: released textures: the sweep keeps up to %d entries (NX2NAVI_TEX_RELEASED_MAX)", max);
    return max;
}

static void sweep_released(void) {
    int lim = released_max();
    if (nreleased <= lim) return;
    {
        uint64_t now = frames_now();
        const uint64_t stale = PRESENTS(120);   // STALE_FRAMES, defined below
        Tex *e = sweep_at ? sweep_at : rel_head;
        for (int n = 0; n < SWEEP_LOOK && nreleased > lim; n++) {
            if (!e || now - e->rel_frame < stale) { e = rel_head; break; }   // the rest is younger: from the oldest again
            Tex *next = e->rel_next;
            // an entry the game took back before waits out GAP_TIMES the longest of those releases (stale_after)
            if ((comes_back_intact(e) || e->overwritten) && now - e->rel_frame >= stale_after(e)) drop_tex(e, DROP_MAX);
            e = next;
        }
        sweep_at = e;
    }
    while (nreleased > RELEASED_HARD && rel_head) {
        uint64_t now = frames_now();
        Tex *gone = NULL, *lru = rel_head;
        for (Tex *e = rel_head; e && !gone; e = e->rel_next) {   // in release order
            if (e->overwritten || now - e->samp_frame >= SWEEP_UNSAMPLED) gone = e;
            else if (e->samp_frame < lru->samp_frame) lru = e;
        }
        if (!gone) {
            static volatile int32_t n_all_used;
            log_limited(&n_all_used, "all %d released textures were sampled or drawn into lately: the one longest ago goes "
                        "(%#llx fmt %#x %ux%u, last in frame %llu)", nreleased, (unsigned long long)lru->key.addr,
                        lru->t.d.format, lru->t.d.width, lru->t.d.height, (unsigned long long)lru->samp_frame);
        }
        drop_tex(gone ? gone : lru, DROP_MAX);
    }
}

// NX2NAVI_TEX_VRAM_PRESSURE (percent of the device-local budget, default VRAM_PRESSURE_DEFAULT; 0 = off): above it, each
// submit drops up to PRESSURE_STEP of the oldest released entries, so a 4 GiB card does not keep RELEASED_MAX released
// images (each ASTC one decoded to RGBA8) while the heap spills into system memory. A few per submit, for the reason
// above. Only entries that come back intact are dropped: mirrored ones the GPU never wrote, re-uploaded from their
// storage. A render target lives only in its image; dropping it brought the texture back empty (black flashes in a
// Depths boss fight, ~170 "left uninitialised" aliases a minute).
//
// The default lies under the seven eighths of the budget past which a pool gets no VRAM mirror (vk_memory.c
// mirror_create), and the evictions aim 2% under it, so textures give way before mirrors are refused: on an 8 GiB card
// that leaves the mirrors about 0.7 GiB, on a 24 GiB one 2 GiB. With the default at 90 the order was the other way
// round: at 88% of a 22 GiB budget, full of textures of areas left long before, 0.4 MiB mirrors were refused and the
// draws that read their pools over PCIe brought the game to 11-20 fps, while no texture had been asked to go.
#define VRAM_PRESSURE_DEFAULT 80
#define PRESSURE_STEP 32
static int vram_pressure = -1;
static uint64_t n_pressure_drops;

static int comes_back_intact(const Tex *e) { return e->pub.mirrored && !e->pub.gpu_owned && !e->gpu_dirty; }

// When a lookup last reached an entry: entry_of (every texture get and slot resolution) and the per-submit check of a
// slot lookup (vk_texture_by_id_locked). The texture pool refresh looks every registered slot up once in each
// submission that draws through the pool (vk_exec_draw.c pool_sync_entries), so an entry no lookup reached for
// IDLE_ROUNDS such submissions and STALE_FRAMES presents (below) has no live descriptor naming it: the game keeps the
// texture object, nothing samples it. The clock is look_round, which only a submission whose slot checks reached half
// of the registered pool slots moves on (vk_texture_new_submit): counted in submissions, a pause screen or a fade that
// draws nothing through the pool made the whole world's textures idle within seconds.
// With NX2NAVI_POOL_FAST the refresh checks the entries by list instead (vk_texture_pool_fresh_locked), which is no
// lookup. Such a submission counts for the clock all the same, and the entries the pool's slots hold get their stamp
// from the count of those slots (pool_touch), each at least once in POOL_TOUCH_DIV submissions: an entry a slot names
// never comes near IDLE_ROUNDS.
#define IDLE_ROUNDS 240
static uint32_t look_round = 1;     // submissions whose lookups walked the texture pool
static uint32_t round_checks;       // slot checks of the submission being recorded (vk_texture_by_id_locked)
static uint32_t pool_slots;         // registered slots the pool covers (id < VK_POOL_TEX)
static void touch(Tex *e) {
    content_use(e);
    if (e->material && e->material->resident.image)
        texture_material_note_use(e->material, vk_exec_recording_fence(), submit_epoch);
    e->use_round = look_round;
    e->use_frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (!pool_ctx) e->samp_frame = e->use_frame;   // a draw binds it, or the game or the replay reads it otherwise
}

void vk_texture_pool_ctx(int on) { pool_ctx = on; }

static int idle(const Tex *e, uint64_t now);

// Retained textures have a size cap scaled to the machine (released_cap_bytes), but actual VRAM and system commit
// pressure take priority. System pressure is measured independently of resident RAM: commit is an allocation
// guarantee, not evidence of paging. The automatic headroom floor and a small recovery band are shared with optional
// pipeline admission (resource_budget.h). Reclamation targets the measured deficit rather than shrinking retained
// contents to a fixed minimum. The process-only threshold remains diagnostic; dropping device allocations cannot
// reliably reduce the non-device part of that figure.
#define PROC_COMMIT_MIN_MB 24576
static uint64_t released_cap;   // bytes; 0 = not read yet, UINT64_MAX = no limit
#define RELEASED_CAP_MAX_MB 8192
static long long commit_free_mb = -2;   // -2: not read yet, -1: the default
static long long proc_commit_mb;        // this process's bound in MB; 0 = none
static int commit_low, commit_logs;     // commit_low: either of the two below at the last check
static int sys_low, proc_high;          // the system's commit is low; this process's is above its bound
static uint64_t commit_deficit;        // measured bytes needed to recover headroom; never credits deferred frees
static uint64_t n_cap_drops, n_commit_drops, n_commit_past;

static uint64_t released_cap_bytes(void) {
    if (!released_cap) {
        const char *s = cfg_get("NX2NAVI_TEX_RELEASED_MB");
        long long mb;
        int by_vram = 0;
        if (s && *s) mb = atoll(s);
        else {
            float used, total, proc;
            plat_mem_info(&used, &total, &proc);
            mb = total > 0 ? (long long)(total / 32) : 1024;
            mb = mb < 512 ? 512 : mb > 2048 ? 2048 : mb;
            // By the card too: a quarter of its budget where the PC has an eighth of its memory to match, up to
            // RELEASED_CAP_MAX_MB. The game lets go of the textures of what leaves the view and takes them back when
            // it returns; walking through a village the released ones passed 1 GiB within two or three minutes, and
            // from then on each release dropped an older one that was decoded and encoded again on its way back,
            // hundreds a second, on a card with 30 GiB free. The two pressure rules still come first: released
            // entries go before anything else above NX2NAVI_TEX_VRAM_PRESSURE of the budget, and the bound falls to
            // the measured deficit while the commit is low.
            uint64_t vused = 0, vbudget = 0;
            int exact = 0;
            if (vk_mem_vram(&vused, &vbudget, &exact) && total > 0) {
                long long by_card = (long long)(vbudget >> 22), by_ram = (long long)(total / 8);   // a quarter, in MiB
                long long more = by_card < by_ram ? by_card : by_ram;
                if (more > RELEASED_CAP_MAX_MB) more = RELEASED_CAP_MAX_MB;
                if (more > mb) mb = more, by_vram = 1;
            }
        }
        released_cap = mb > 0 ? (uint64_t)mb << 20 : UINT64_MAX;
        if (mb > 0) rt_log("vk: released textures keep at most %lld MiB of their own memory%s (NX2NAVI_TEX_RELEASED_MB)", mb,
                           by_vram ? ", a quarter of the video memory budget" : "");
        else rt_log("vk: released textures: no size limit");
    }
    return released_cap;
}

static int commit_is_low(void) {
    if (commit_free_mb == -2) {
        const char *s = cfg_get("NX2NAVI_TEX_COMMIT_FREE_MB");
        commit_free_mb = s && *s ? atoll(s) : -1;
        if (commit_free_mb < -1) commit_free_mb = -1;
        s = cfg_get("NX2NAVI_TEX_PROC_COMMIT_MB");
        proc_commit_mb = s && *s ? atoll(s) : -1;
        if (proc_commit_mb < 0) {
            float ram_used, ram_total, ram_proc;
            plat_mem_info(&ram_used, &ram_total, &ram_proc);
            proc_commit_mb = ram_total > PROC_COMMIT_MIN_MB ? (long long)ram_total : PROC_COMMIT_MIN_MB;
        }
        if (!plat_commit_enforced()) commit_free_mb = proc_commit_mb = 0;   // no limit known
        char note[2048];   // the platform layer's own lines go to stderr only, so the log file gets this through here
        if (plat_commit_note(note, sizeof note)) rt_log("platform: %s", note);
        if (proc_commit_mb)
            rt_log("vk: this process's commit%s is logged when it passes %lld MB (NX2NAVI_TEX_PROC_COMMIT_MB; 0 = off); "
                   "textures give way only when the system's commit is low",
                   plat_commit_counts_vram() ? ", less the video memory in use on a discrete card," : "", proc_commit_mb);
    }
    if (!commit_free_mb && !proc_commit_mb) {
        commit_deficit = 0;
        __atomic_store_n(&commit_low, 0, __ATOMIC_RELAXED);
        return 0;
    }
    double proc, used, limit;
    plat_commit_info(&proc, &used, &limit);
    int low = sys_low;
    commit_deficit = 0;
    commit_critical = 0;
    if (commit_free_mb && used >= 0 && limit > 0) {
        double want = resource_commit_headroom_mb(limit, (double)commit_free_mb);
        double deficit = resource_commit_deficit_mb(&low, used, limit, want);
        commit_deficit = deficit > 0 ? (uint64_t)ceil(deficit * 1048576.0) : 0;
        commit_critical = limit - used < want / 2;   // the pause for drops that come back ends here
    } else low = 0;
    double dev = 0;   // device-local memory in use, MB: in the commit (plat_commit_counts_vram), not in RAM (see above)
    VkCtx *c = vk_ctx();
    uint64_t dev_used, dev_budget;
    int exact;
    if (proc_commit_mb && plat_commit_counts_vram() && c &&
        c->props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU && vk_mem_vram(&dev_used, &dev_budget, &exact))
        dev = dev_used / 1048576.0 < proc ? dev_used / 1048576.0 : proc;
    int high = proc_commit_mb &&
               proc - dev > (double)(proc_high ? proc_commit_mb - proc_commit_mb / 32 : proc_commit_mb);
    if (high != proc_high && commit_logs < 40) {
        commit_logs++;
        rt_log("vk: this process's commit %s: %.0f MB less %.0f MB of video memory, the bound is %lld MB (system: %.0f "
               "of %.0f MB in use); released textures kept %d, %.0f MiB of own memory%s", high ? "high" : "no longer high",
               proc, dev, proc_commit_mb, used, limit, nreleased, rel_bytes / 1048576.0,
               high ? ": the host's own memory, which dropping textures does not lower; textures give way only when the "
                      "system's commit is low" : "");
    }
    proc_high = high;
    if (low != sys_low && commit_logs < 40) {   // a few lines, however often it flips
        commit_logs++;
        rt_log("vk: system commit %s: %.0f of %.0f MB in use (this process %.0f MB); released textures kept %d, %.0f MiB "
               "of own memory%s", low ? "low" : "no longer low", used, limit, proc, nreleased, rel_bytes / 1048576.0,
               low ? ": dropping the stale ones" : "");
        // A page file Windows sizes grows only slowly and by little, so the limit stays near the installed memory plus
        // what the page file held at the boot: on a 16 GB PC with a 16 GB card it ran low in Hyrule Field at 32 GB,
        // and textures gave way (white or black ground). A fixed page file of 32 GB or more raised the limit to 49 GB.
        static int hinted;
        if (low && !hinted && plat_page_file_managed() == 1) {
            hinted = 1;
            rt_log("vk: the page file is sized by Windows, which grows it only slowly: a fixed page file whose initial "
                   "size is at least 32 GB keeps the system's commit from running low (System > About > Advanced system "
                   "settings > Performance Settings > Advanced > Virtual memory > Change: untick the automatic "
                   "management, Custom size with an initial size of 32768 MB or more, Set, then restart Windows)");
        }
    }
    sys_low = low;
    // Only the system's figure makes textures give way. The process's bound compares its commit less the video memory
    // in use, and a texture dropped lowers both by the same amount: past the bound nothing a drop does could bring it
    // back under, and textures went one after the other for as long as the rest of the process stayed large, the ground
    // flickering white with the system's commit to spare (#434). What is above it is the host's own memory (the
    // game's heap, pipelines, caches); the bound is logged, and the system's figure still acts when the commit runs low.
    __atomic_store_n(&commit_low, low, __ATOMIC_RELAXED);
    return low;
}

int vk_texture_commit_low(void) { return __atomic_load_n(&commit_low, __ATOMIC_RELAXED); }

// Released does not mean unused: descriptors and unfinished submissions can still name the image. Preserve
// lookup/age protections, and give GPU-only content its longer retention interval. An overwritten entry no longer
// owns recoverable content. The bounded reclaim scan below prioritizes reproducible images and leaves actual
// allocation destruction to the existing upload/submission lifetime gates.
#define STALE_FRAMES PRESENTS(120)
#define GPU_STALE_FRAMES PRESENTS(1800)
#define GAP_TIMES 8
static int idle(const Tex *e, uint64_t now) {
    return look_round - e->use_round >= IDLE_ROUNDS && now - e->use_frame >= STALE_FRAMES;
}

// NX2NAVI_TEX_KEEP_TAKEN (default 1; 0: as before): an entry that comes back intact waits out GAP_TIMES the longest it
// stayed released before the game took it back, as one whose content lives only in its image does, and not
// STALE_FRAMES alone. Coming back intact is not free: the descriptor finds no entry, the frame samples its stand-in
// while the entry is made and uploaded again, and the next frame has it. Kakariko's hazy air is drawn with ASTC
// textures the game releases and takes back every few hundred frames; with the released entries at RELEASED_MAX the
// sweep dropped about 30 of them as soon as their 120 presents were up, and the frame that needed them again came out
// without the haze, darker and sharper, once every few seconds.
static int keep_taken(void) {
    static int on = -1;
    if (on < 0) on = rt_knob("TEX_KEEP_TAKEN", "1") == 1;
    return on;
}

static uint64_t stale_after(const Tex *e) {
    uint64_t gap = (uint64_t)e->back_gap * GAP_TIMES;
    if (e->overwritten) return STALE_FRAMES;
    if (comes_back_intact(e)) return keep_taken() && gap > STALE_FRAMES ? gap : STALE_FRAMES;
    return gap > GPU_STALE_FRAMES ? gap : GPU_STALE_FRAMES;
}

// All reasons share one bounded inspection budget. Keep the cursor across checks instead of repeatedly walking
// the same protected entries; unlink updates it if a game thread takes back or destroys the pointed-to texture.
#define RECLAIM_LOOK 512
static struct { uint64_t checks, inspected, scheduled, pending, ns; } reclaim_stats;
static uint64_t reclaim_released(uint64_t want, uint64_t *count, int why, uint32_t domain) {
    if (why == DROP_VRAM) reclaim_gpu_phase = 0;
    uint64_t now = frames_now(), freed = 0;
    Tex *recoverable[PRESSURE_STEP], *other[PRESSURE_STEP];
    int nr = 0, no = 0, dropped = 0;
    Tex *e = reclaim_at ? reclaim_at : rel_head;
    for (int n = 0; e && n < RECLAIM_LOOK && nr < PRESSURE_STEP; n++) {
        reclaim_stats.inspected++;
        if (now - e->rel_frame < STALE_FRAMES) { e = NULL; break; }
        Tex *next = e->rel_next;
        int eligible = !e->pin_owned && !e->material && !e->native_output && texture_owned_bytes(e) && now - e->rel_frame >= stale_after(e) &&
                       (e->overwritten || idle(e, now));
        // VRAM pressure has never authorized destroying the only GPU copy of a released texture.
        if (why == DROP_VRAM && !comes_back_intact(e)) eligible = 0;
        if (eligible && texture_reclaim_on_heap(e->alloc, domain)) {
            if (comes_back_intact(e) || e->overwritten) {
                recoverable[nr++] = e;
                reclaim_cpu_seen = 1;
            }
            else if (reclaim_gpu_phase && no < PRESSURE_STEP) other[no++] = e;
        }
        e = next;
    }
    reclaim_at = e;
    if (!e) {
        // A slice can observe more reproducible candidates than this byte target needs. Finish a whole sweep
        // without any such candidates before permitting GPU-only content on the next sweep.
        reclaim_gpu_phase = why != DROP_VRAM && !reclaim_gpu_phase && !reclaim_cpu_seen;
        reclaim_cpu_seen = 0;
    }
    // Preserve the previous priority: reproducible/overwritten content first, GPU-only content only after its
    // stronger age and lookup protections qualified it. All selected pointers remain protected by tex_lock.
    for (int kind = 0; kind < 2 && freed < want; kind++) {
        Tex **v = kind ? other : recoverable;
        int n = kind ? no : nr;
        for (int i = 0; i < n && dropped < PRESSURE_STEP && freed < want; i++) {
            uint64_t before = material_ledger.resident_bytes, private_bytes = v[i]->bytes;
            drop_tex(v[i], why);
            freed += private_bytes + before - material_ledger.resident_bytes;
            dropped++, (*count)++;
        }
    }
    return freed;
}

// Drops up to PRESSURE_STEP entries that were marked overwritten OVERWRITTEN_KEEP presents ago or earlier
// (overwrite_others): the image reuse found no texture to give their images to in that time.
static void drop_overwritten(void) {
    uint64_t now = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    int dropped = 0, inspected = 0;
    Tex *e = overwritten_at ? overwritten_at : rel_head;
    while (e && inspected++ < RECLAIM_LOOK && dropped < PRESSURE_STEP) {
        reclaim_stats.inspected++;
        if (now - e->rel_frame < OVERWRITTEN_KEEP) { e = NULL; break; }
        Tex *next = e->rel_next;
        if (e->overwritten && now - e->ow_frame >= OVERWRITTEN_KEEP) {
            drop_tex(e, DROP_OVERWRITTEN);
            dropped++, n_over_drops++;
        }
        e = next;
    }
    overwritten_at = e;
}

// NX2NAVI_TEX_EVICT (default on; 0 = only released entries go under VRAM pressure, as before): above the VRAM pressure
// threshold, once the released entries that come back intact are gone, live entries go too, least recently looked up
// first: those that come back intact and that no lookup reached for IDLE_ROUNDS pool walks and STALE_FRAMES presents
// (touch: no live descriptor names them). A later lookup creates the image again and uploads it from its storage, as
// for a texture seen the first time. Up to EVICT_STEP entries per check, until the device-local use is 2% of the budget
// under the threshold. The use counts the free space inside VMA's blocks as free (vk_mem_vram_live): a freed texture
// leaves a hole the driver still counts, and measured that way the evictions went on until nearly every idle texture
// was gone. The next check waits until the GPU is past the submissions that may still name the images, as their
// memory goes back to VMA only then (vk_defer_image). The shared budget service may request the same eligible
// giveback for a particular heap below the ordinary texture pressure threshold.
#define EVICT_STEP 64
static int tex_evict = -1;
static uint64_t evict_wait;                       // vk_sync_fence_done value the next eviction waits for
static uint64_t n_evict, n_evict_bytes;           // since the last perf line
static int evict_logs;
static uint64_t evict_idle(uint64_t want, uint64_t used, uint64_t budget, int why, uint32_t domain) {
    if (vk_sync_fence_done() < evict_wait) return 0;
    Tex *v[EVICT_STEP];
    int nv = 0;
    uint64_t now = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    static uint32_t scan_at;
    uint32_t checks = by_key.cap < RECLAIM_LOOK ? by_key.cap : RECLAIM_LOOK;
    for (uint32_t k = 0; k < checks; k++) {   // oldest eligible entries within a bounded slice of the table
        if (scan_at >= by_key.cap) scan_at = 0;
        uint32_t i = scan_at++;
        reclaim_stats.inspected++;
        Tex *e = by_key.vals[i];
        if (!e || e->pin_owned || e->material || e->native_output || e->released || e->retiring ||
            !texture_owned_bytes(e) || !comes_back_intact(e) || !idle(e, now)) continue;
        if (!texture_reclaim_on_heap(e->alloc, domain)) continue;
        uint32_t age = look_round - e->use_round;
        int at = nv;
        while (at > 0 && look_round - v[at - 1]->use_round < age) at--;
        if (at == EVICT_STEP) continue;
        if (nv < EVICT_STEP) nv++;
        memmove(v + at + 1, v + at, sizeof *v * (size_t)(nv - 1 - at));
        v[at] = e;
    }
    uint64_t freed = 0;
    int n = 0;
    for (; n < nv && freed < want; n++) {
        uint64_t before = material_ledger.resident_bytes, private_bytes = v[n]->bytes;
        drop_tex(v[n], why);
        freed += private_bytes + before - material_ledger.resident_bytes;
    }
    if (!n) return 0;
    n_evict += (uint64_t)n, n_evict_bytes += freed;
    evict_wait = vk_sync_issued() + 2;
    if (evict_logs < 8 || ((rt_trace & RT_TRACE_PERF) && evict_logs < 64)) {
        evict_logs++;
        rt_log("vk: VRAM %.0f of %.0f MiB in use: %d idle textures evicted (%.1f MiB), least recently used first; they "
               "are uploaded again when the game uses them", used / 1048576.0, budget / 1048576.0, n, freed / 1048576.0);
    }
    return freed;
}

// ---- disuse (NX2NAVI_TEX_DISUSE, default on; vk_pipeline.c "texture pool marks", vk_exec_draw.c "pool marks")
// Ocarina keeps the textures of the areas it has loaded registered in the pool, and the pool refresh looks every
// registered slot up, so idle (above) never holds for them, and their memory, which the driver charges to the system's
// commit, only grew. Marked shaders tell which slots they sample: vk_pool_marks_read sets samp_frame of the texture of
// each marked slot. Where evict_idle frees too little, evict_disused takes live textures that come back intact and that
// nothing sampled for DISUSE_FRAMES presents, least recently sampled first, in two steps:
//  - retired (retire): the entry stays whole, but the pool refresh no longer resolves a slot to it (slot_resolve), so
//    every slot that names it gets the kind's stand-in. Any use in the meantime takes it back as it is (retire_cancel):
//    a lookup other than the pool refresh, or a mark on one of its slots (the stand-in was sampled).
//  - destroyed (retire_sweep) once the texture pool has taken every set of its ring since, each brought up to date
//    when taken (vk_exec_draw.c pool_take_set, pool_catch_up), after a sync that left no slot behind wrote its stand-in
//    (vk_pool_takes counts only such takes), and the GPU has finished the submissions recorded until
//    then: no set can be bound with its view any more, and no submission that bound one is still running. Its key is
//    held then: a held key makes no entry in the pool refresh (held_out), so the slot keeps its stand-in; a mark on the
//    slot drops the hold and the next refresh makes the texture again, as does any other lookup.
// An image freed at the eviction itself, as before, faulted the GPU once (a read of freed memory in a pass, 0.6.1.14)
// without a path to it found in the code; the delay leaves no window in the pool sets, and the cancels count uses the
// marks missed. NX2NAVI_TEX_DISUSE=2 retires and never destroys (stand-ins only, nothing freed): it tells the marks and
// stand-ins from the freeing as the cause of a fault. Only while every module that indexes the pool was marked and two
// reads arrived: an unmarked shader could sample what the marks call unused.
// Two minutes, not the thirty seconds it was: a texture out of view that long and then seen again shows its stand-in
// for the frames until its mark is read, which is a flash of missing ground or a dark object each time the camera
// turns back, and a batch of such textures gave back 0.4 to 31 MiB in a recorded session. The textures of an area
// left behind, which are what the memory grows by, still go two minutes after it.
#define DISUSE_SECONDS 120
#define DISUSE_FRAMES PRESENTS(DISUSE_SECONDS * 60)
#define HOLDS_MAX 65536
static nvn_hmap holds = {.klen = sizeof(TexKey)};   // value: 1
static uint32_t marks_reads;
// Whether the scene is being drawn, from the marks: marks_peak is the most slots one read marked lately (in 1/256,
// halving in about a minute of reads), marks_live the reads in a row that marked at least a quarter of it. A pause
// screen, a menu or a fade draws next to nothing through the pool for longer than DISUSE_SECONDS: every texture of the
// scene behind it then counted as unsampled, went under memory pressure, and the scene came back as stand-ins.
// evict_disused waits for two such reads in a row: the first one after a pause is what notes the scene's textures as
// sampled again.
static uint64_t marks_peak;
static uint32_t marks_live;
static int resolve_held;            // slot_resolve left the slot out for a held key or a retired entry
static uint64_t n_disuse, n_disuse_bytes, n_disuse_back;   // since the last perf line
// since the last perf line: eviction candidates kept because another descriptor is registered at their address
// (shared_address), and holds dropped by a mark that another entry at the address had taken (vk_pool_marks_read)
static uint64_t n_disuse_shared, n_disuse_diverted;
static uint64_t n_retire_cancel, n_retire_freed;           // since the last perf line
static uint64_t n_retire_stalled;                          // retired textures taken back because they never came due
#define RETIRE_PATIENCE PRESENTS(5 * 60)
static int disuse_logs;
static Tex **retiring;              // retired entries not destroyed yet
static int nretiring, cretiring;
static uint64_t retiring_bytes;

// Takes a retired entry back as it is: something uses it. Its slots resolve to it again (the bump).
static void retire_cancel(Tex *e) {
    e->retiring = 0;   // it leaves retiring[] at the next retire_sweep
    retiring_bytes -= e->bytes;
    if (holds.n) nvn_hm_del(&holds, &e->key);
    n_retire_cancel++, n_disuse_back++;
    // In use as of now: while retired the pool refresh left it out, so it carries no use stamp of that time and
    // counted as idle the moment it came back. A sweep over the budget (sweep_pressure calls retire_sweep and then
    // evict_idle) could evict it in the same call that took it back.
    e->use_round = look_round;
    e->use_frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    tex_gen_bump(e->key.addr);
}

static void retire_remove(Tex *e) {   // destroy_tex: the entry goes another way (released and dropped, shutdown)
    for (int i = 0; i < nretiring; i++)
        if (retiring[i] == e) { retiring[i] = retiring[--nretiring]; break; }
    if (e->retiring) e->retiring = 0, retiring_bytes -= e->bytes;
}

// Each submission: destroys the retired entries the pool sets and the GPU are done with (above). TEX_DISUSE=2 keeps them.
static void retire_sweep(void) {
    if (!nretiring) return;
    static int keep = -1;
    if (keep < 0) keep = rt_knob("TEX_DISUSE", "1") == 2;
    uint64_t takes = vk_pool_takes(), done = vk_sync_fence_done();
    uint64_t now = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    int k = 0;
    for (int i = 0; i < nretiring; i++) {
        Tex *e = retiring[i];
        if (!e->retiring) continue;   // taken back
        if (!e->retire_due && takes - e->retire_takes > VK_POOL_SETS) e->retire_due = vk_sync_issued();
        // The takes that count are those of syncs that left no slot behind, and a PC that has no creation time over
        // in most frames leaves some behind in nearly every sync: there a retired texture was never destroyed and its
        // slots showed the stand-in for as long as that lasted, minutes in one report. One that is still not due
        // after RETIRE_PATIENCE presents is taken back and counts as sampled now.
        if (!e->retire_due && now - e->retire_frame > RETIRE_PATIENCE) {
            retire_cancel(e);
            e->samp_frame = now;
            n_retire_stalled++;
            continue;
        }
        if (!keep && e->retire_due && done >= e->retire_due) {
            e->retiring = 0, retiring_bytes -= e->bytes;
            nvn_hm_put(&holds, &e->key, (void *)(uintptr_t)1);
            n_retire_freed++;
            drop_tex(e, DROP_DISUSE);
            continue;
        }
        retiring[k++] = e;
    }
    nretiring = k;
    static uint64_t stalled_logged;
    static int stalled_logs;
    if (n_retire_stalled != stalled_logged && stalled_logs < 8) {
        stalled_logs++;
        rt_log("vk: %llu textures evicted as unsampled were taken back: the texture pool had not been brought up to "
               "date completely in %d s, so they could not be destroyed and their slots showed stand-ins",
               (unsigned long long)(n_retire_stalled - stalled_logged), 5);
        stalled_logged = n_retire_stalled;
    }
}

// A lookup of key k that found no entry: 1 when the pool refresh asks for a held key (it gets the stand-in). Any other
// lookup ends the hold: the game uses the texture.
static int held_out(const TexKey *k) {
    if (!holds.n || !nvn_hm_get(&holds, k)) return 0;
    if (pool_ctx) return 1;
    nvn_hm_del(&holds, k);
    n_disuse_back++;
    return 0;
}

// tex_lock held. Whether a registered slot at e's address names another descriptor than e's: the same bytes through
// another swizzle or format, or a view the game draws through. Such a texture is not retired by disuse. Its slots
// do not all come back by the marks: a slot of the other descriptor that followed e gets an image of its own once
// e is gone, an empty one when the descriptor is not a CPU-written one, and from then on that image takes the
// marks of every slot at the address, so the held key of e was never dropped and the slots that named e showed
// the stand-in for good: the ground of Hyrule Field and of Lon Lon Ranch drawn flat and see-through after 6,663
// textures went under low commit and 928 came back.
static int slot_names_other(int32_t id, const Tex *e) {
    const TexSlot *s = &tslots[id];
    if (!s->used || s->finalized || (uintptr_t)s->t.mem != e->key.addr) return 0;
    TexKey sk;
    make_key(&s->t, &sk);
    return memcmp(&sk, &e->key, sizeof sk) != 0;
}

static int shared_address(const Tex *e) {
    if (!sinfo || !slot_next) return 0;
    uint32_t b = agen_idx(e->key.addr);
    for (int32_t id = bucket_head[b]; id >= 0; id = slot_next[id])
        if (slot_names_other(id, e)) return 1;
    for (int32_t g = bucket_ghead[b]; g >= 0; g = grp[g].gnext)
        for (int32_t id = grp[g].pub.head; id >= 0; id = slot_next[id])
            if (slot_names_other(id, e)) return 1;
    return 0;
}

// NX2NAVI_TEX_DISUSE_EVICT (default 0; 1 = textures no shader sampled for a while are retired under pressure, as
// before). Off since players' ground went flat and see-through after such evictions and stayed so (Hyrule Field, Lon
// Lon Ranch; 1,441 retired on arriving in a village, 82 back): with the eviction off the same play kept its ground,
// and neither of the two holes closed in the way back (shared_address, the hold drop in vk_pool_marks_read) acted
// in the session that still lost it. What takes the retired texture's place for good is not known yet; a draw that
// samples the stand-in once into a picture the game keeps would do it, and no mark can undo that. The shaders keep
// their marks (NX2NAVI_TEX_DISUSE), so turning this on changes no pipeline. Released textures and the idle ones the
// game no longer names still give way under pressure.
static int disuse_evict_on(void) {
    static int on = -1;
    if (on < 0) {
        on = rt_knob("TEX_DISUSE_EVICT", "0") == 1;
        rt_log("vk: textures no shader sampled for a while %s under pressure (NX2NAVI_TEX_DISUSE_EVICT)",
               on ? "are retired" : "stay");
    }
    return on;
}

// tex_lock held; returns the bytes retired (freed a few submissions later), counting those still retiring as freed
static uint64_t evict_disused(uint64_t want, uint32_t domain) {
    if (!disuse_evict_on()) return 0;
    if (!want || !vk_pool_marks_enabled() || __atomic_load_n(&vk_pool_marks_missed, __ATOMIC_RELAXED) || marks_reads < 2 ||
        marks_live < 2 || vk_sync_fence_done() < evict_wait)
        return 0;
    uint64_t selected = retiring_bytes;
    if (domain) {
        selected = 0;
        for (int i = 0; i < nretiring; i++)
            if (retiring[i]->retiring && texture_reclaim_on_heap(retiring[i]->alloc, domain)) selected += retiring[i]->bytes;
    }
    if (selected >= want) return selected;   // what is on its way out covers it
    want -= selected;
    Tex *v[EVICT_STEP];
    int nv = 0;
    uint64_t now = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), disuse = DISUSE_FRAMES;
    for (uint32_t i = 0; i < by_key.cap; i++) {   // the EVICT_STEP least recently sampled candidates, oldest first
        Tex *e = by_key.vals[i];
        if (!e || e->pin_owned || e->material || e->released || e->retiring ||
            !texture_owned_bytes(e) || !comes_back_intact(e) || now - e->samp_frame < disuse)
            continue;
        if (!texture_reclaim_on_heap(e->alloc, domain)) continue;
        int at = nv;
        while (at > 0 && v[at - 1]->samp_frame > e->samp_frame) at--;
        if (at == EVICT_STEP) continue;
        if (nv < EVICT_STEP) nv++;
        memmove(v + at + 1, v + at, sizeof *v * (size_t)(nv - 1 - at));
        v[at] = e;
    }
    // A candidate whose address another descriptor shares stays (shared_address), and counts as sampled now, so the
    // walk over its bucket is made once per disuse time and the next candidates get their turn.
    int kept = 0;
    for (int i = 0; i < nv; i++) {
        if (shared_address(v[i])) v[i]->samp_frame = now, n_disuse_shared++;
        else v[kept++] = v[i];
    }
    nv = kept;
    if (!nv) return 0;
    if (holds.n + (uint32_t)nv > HOLDS_MAX) {
        // keys of textures the game has let go of pile up: keep those a slot still holds out (cheld). Dropping them all
        // would make the pool refresh create every evicted texture again while memory is short.
        nvn_hm_clear(&holds, NULL);
        for (int id = 0; id < ntslots; id++) {
            if (!tslots[id].used || !tslots[id].cheld) continue;
            TexKey k;
            make_key(&tslots[id].t, &k);
            nvn_hm_put(&holds, &k, (void *)(uintptr_t)1);
        }
        rt_log("vk: holds of textures evicted by disuse past %d: kept the %u that registered slots still name", HOLDS_MAX,
               holds.n);
    }
    uint64_t freed = 0;
    int n = 0;
    uint64_t takes = vk_pool_takes();
    for (; n < nv && freed < want; n++) {   // retire: the pool refresh gives their slots the stand-in from now on
        Tex *e = v[n];
        if (nretiring == cretiring) {
            int c = cretiring ? cretiring * 2 : 256;
            Tex **r = realloc(retiring, sizeof *r * (size_t)c);
            if (!r) break;
            retiring = r, cretiring = c;
        }
        retiring[nretiring++] = e;
        e->retiring = 1, e->retire_takes = takes, e->retire_due = 0, e->retire_frame = now;
        pool_unlist(e);   // no slot resolves to it in the pool refresh; taken back, the refill of its slots lists it again
        retiring_bytes += e->bytes;
        freed += e->bytes;
        tex_gen_bump(e->key.addr);
    }
    n_disuse += (uint64_t)n, n_disuse_bytes += freed;
    evict_wait = vk_sync_issued() + 2;
    if (disuse_logs < 8 || ((rt_trace & RT_TRACE_PERF) && disuse_logs < 64)) {
        disuse_logs++;
        rt_log("vk: %d textures no shader sampled for %d s or more evicted (%.1f MiB), least recently sampled first; their "
               "images go once the texture pool sets no longer name them, and one sampled again is made again within a "
               "few frames", n, DISUSE_SECONDS, freed / 1048576.0);
    }
    return selected + freed;
}

// The registered slots at e's address, for marks_check's line: how many, those of e's own descriptor ("f": finalized),
// those whose last lookup gave e (a slot of another descriptor among them follows e), and the other descriptors' with
// format and flags; up to 8 ids of each.
static void slot_note(int32_t id, const Tex *e, int *n, int *n_own, int *n_show, int *n_other, char *own, char *show,
                      char *other, size_t own_cap, size_t other_cap) {
    const TexSlot *s = &tslots[id];
    if (!s->used || (uintptr_t)s->t.mem != e->key.addr) return;
    ++*n;
    TexKey sk;
    make_key(&s->t, &sk);
    size_t at;
    if (!memcmp(&sk, &e->key, sizeof sk)) {
        if (++*n_own <= 8 && (at = strlen(own)) < own_cap - 1)
            snprintf(own + at, own_cap - at, " %d%s", (int)id, s->finalized ? "f" : "");
    } else if (++*n_other <= 8 && (at = strlen(other)) < other_cap - 1) {
        snprintf(other + at, other_cap - at, " %d (fmt %#x flags %#x%s)", (int)id, s->t.d.format, (unsigned)s->t.d.flags,
                 s->finalized ? ", finalized" : "");
    }
    if (s->ce == e && s->cgen == agen[sinfo[id] & 0xffff] && ++*n_show <= 8 && (at = strlen(show)) < own_cap - 1)
        snprintf(show + at, own_cap - at, " %d", (int)id);
}

static void slots_text(char *out, size_t n, const Tex *e) {
    char own[112] = "", show[112] = "", other[360] = "";
    int total = 0, n_own = 0, n_show = 0, n_other = 0;
    uint32_t b = agen_idx(e->key.addr);
    for (int32_t id = bucket_head[b]; id >= 0; id = slot_next[id])
        slot_note(id, e, &total, &n_own, &n_show, &n_other, own, show, other, sizeof own, sizeof other);
    for (int32_t g = bucket_ghead[b]; g >= 0; g = grp[g].gnext)
        for (int32_t id = grp[g].pub.head; id >= 0; id = slot_next[id])
            slot_note(id, e, &total, &n_own, &n_show, &n_other, own, show, other, sizeof own, sizeof other);
    snprintf(out, n, "%d registered; %d of this descriptor:%s; %d showing this entry:%s; %d of other descriptors:%s", total,
             n_own, n_own ? own : " none", n_show, n_show ? show : " none", n_other, n_other ? other : " none");
}

// NX2NAVI_TRACE=perf, from vk_pool_marks_read: a shader sampled slot id, and nothing has ever put content into e, the
// entry the slot shows or one credited with the mark (no_content): the picture drawn through it is an empty or
// undefined image, which nothing else reports. One line per entry and up to MARK_LINES per address (said_at); the
// marked slots that met such an entry are counted in the texture origins line whether or not a line was written.
static uint64_t n_mark_empty, n_mark_none;   // since the last perf line: marked slots that met such an entry; that show none
#define MARK_LINES 6
#define MARK_LINES_ALL 20000
static void marks_check(Tex *e, uint32_t id, uint64_t now, int followed) {
    if (!no_content(e)) return;
    // an entry the CPU writes is uploaded by its first check, which one just made (again) has not had yet
    if (e->pub.mirrored && now - e->og_frame < 4) return;
    n_mark_empty++;
    if (e->said) return;
    e->said = 1;
    static SaidAt said;
    static uint32_t total;
    if (total >= MARK_LINES_ALL || !said_at(&said, e->key.addr, MARK_LINES)) return;
    total++;
    char d[224], og[320], state[160], slots[640], others[640];
    desc_text(d, sizeof d, e);
    origin_text(og, sizeof og, e);
    slots_text(slots, sizeof slots, e);
    others_at(others, sizeof others, e, NULL);
    if (e->pub.mirrored)
        snprintf(state, sizeof state, "CPU-written, not uploaded%s",
                 e->up_retry ? " (an upload that had no memory waits for its next try)" : "");
    else
        snprintf(state, sizeof state, "not CPU-written (%s), never drawn into, copied into or filled", mirror_refused(&e->t));
    rt_log("perf: frame %llu: sampled without content: texture %#llx (%llu bytes) [%s]: %s; %s; marked slot %u%s; slots "
           "at the address: %s; other descriptors there: %s", (unsigned long long)now, (unsigned long long)e->key.addr,
           (unsigned long long)e->t.L.size, d, state, og, id, followed ? " (of another descriptor, credited to this entry)" : "",
           slots, others);
}

void vk_pool_marks_read(const uint32_t *marks, uint32_t n) {
    lock();
    uint64_t now = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    int trace = (rt_trace & RT_TRACE_PERF) != 0;
    if (n > (uint32_t)ntslots) n = (uint32_t)ntslots;
    uint32_t marked = 0;
    for (uint32_t id = 0; id < n; id++) {
        if (!marks[id] || !tslots[id].used) continue;
        marked++;
        TexSlot *s = &tslots[id];
        if (s->ce && s->cgen == agen[sinfo[id] & 0xffff]) {   // what the slot resolves to now
            if (s->ce->retiring) retire_cancel(s->ce);   // not expected: retiring bumps the slot's generation
            s->ce->samp_frame = now;
            if (trace) marks_check(s->ce, id, now, 0);
            continue;
        }
        if (trace && !s->ce && s->cgen == agen[sinfo[id] & 0xffff]) n_mark_none++;   // its last lookup gave no entry
        TexKey k;
        make_key(&s->t, &k);
        Tex *e = nvn_hm_get(&by_key, &k);
        if (e && !e->released) {
            if (e->retiring) retire_cancel(e);   // retired, and its stand-in was sampled: back as it is
            e->samp_frame = now;
            if (trace) marks_check(e, id, now, 0);
            continue;
        }
        // The slot has no entry of its own: it samples another descriptor's image at its address (slot_resolve follows
        // one of the same target, as a second descriptor with another swizzle does). That image is what was sampled.
        // With the mark given to the slot's own key alone, a texture sampled only through such slots was never noted
        // as sampled while the slots' cached resolution was out of date, which it is at most reads in a bucket the
        // game keeps changing: it was retired as unused after two minutes, and a mark on its stand-in could not take
        // it back. While the pool's syncs kept leaving slots behind, a retired texture was never destroyed either
        // (retire_sweep waits for complete takes), so its slots kept the stand-in: the ground of the field drawn
        // without its textures and its height.
        int followed = 0;
        for (Tex *p = nvn_hm_get(&by_addr, &k.addr); p; p = p->next_at) {
            if (p->released || p->key.d.target != k.d.target) continue;
            if (p->retiring) retire_cancel(p);
            p->samp_frame = now;
            followed = 1;
            if (trace) marks_check(p, id, now, 1);
        }
        // The slot's own key may be held although an entry at its address took the mark: the slot shows the stand-in
        // then (slot_resolve follows fewer entries than the loop above credits), and only this drop makes its texture
        // again. Left to the case where the loop found nothing, such a slot kept the stand-in for good.
        if (holds.n && nvn_hm_del(&holds, &k)) {   // the stand-in was sampled: the next pool refresh makes it
            n_disuse_back++;
            n_disuse_diverted += followed != 0;
            s->cheld = 0;
            s->cwant = 1;   // on screen as a stand-in: made at the next refresh, whatever the frame's creation time
            tex_gen_bump(k.addr);
        }
    }
    marks_reads++;
    marks_peak -= marks_peak >> 14;
    if ((uint64_t)marked << 8 > marks_peak) marks_peak = (uint64_t)marked << 8;
    if (marked >= 16 && ((uint64_t)marked << 10) >= marks_peak) marks_live += marks_live < 1000;
    else marks_live = 0;
    unlock();
}

// Commit and VRAM pressure share a byte target. Idle live entries are eligible only after released entries have
// contributed toward that target. Their existing lifetime and content checks remain authoritative; disuse eviction
// remains separately disabled by default. A retained-size cap alone never authorizes live-entry eviction.
static int commit_evict_on = -1;

static void sweep_pressure(void) {   // tex_lock held
    if (vram_pressure < 0) {
        const char *s = cfg_get("NX2NAVI_TEX_VRAM_PRESSURE");
        vram_pressure = s && *s ? atoi(s) : VRAM_PRESSURE_DEFAULT;
        if (vram_pressure < 0 || vram_pressure > 100) vram_pressure = VRAM_PRESSURE_DEFAULT;
        tex_evict = rt_knob("TEX_EVICT", "1");
        rt_log("vk: textures under VRAM pressure: %s%d%%%s", vram_pressure ? "dropped above " : "off", vram_pressure,
               !vram_pressure ? "" : tex_evict ? ", released ones first, then idle live ones (NX2NAVI_TEX_EVICT=0: released only)"
                                               : ", released ones only (NX2NAVI_TEX_EVICT=0)");
    }
    retire_sweep();
    if (submit_epoch & 7) return;   // the budget and commit queries every 8 submits
    uint64_t started = kern_now_ns();
    reclaim_stats.checks++;
    uint64_t used = 0, budget = 0;
    int exact;
    int known = vram_pressure && (rel_head || tex_evict) &&
                (tex_evict ? vk_mem_vram_live(&used, &budget) : vk_mem_vram(&used, &budget, &exact));
    uint64_t over = 0;
    if (known) {
        uint64_t limit = budget / 100 * (uint64_t)vram_pressure;
        if (used > limit) over = used - limit + budget / 50;
    }
    int low = commit_is_low();
    // Raw providers consume host commit, not image heap space. Give back optional host copies before detaching
    // selected images, then measure actual relief: allocator retention can make freed bytes differ from commit.
    // Keep cold reconstruction providers when GPU pressure can instead reclaim their image allocations.
    if (low && content_drop_providers_pressure(commit_deficit, over != 0)) {
        resource_core_budget_refresh();
        low = commit_is_low();
    }
    int held = low && commit_drops_held();   // the commit drops came back (commit_back_note)
    if (rel_head) drop_overwritten();
    uint64_t cap = released_cap_bytes();
    uint64_t retained = rel_bytes + material_ledger.retained_bytes;
    uint64_t cap_need = retained > cap ? retained - cap : 0;
    uint64_t commit_need = low && !held ? commit_deficit : 0;
    uint64_t pressure_need = over > commit_need ? over : commit_need;
    uint64_t want = pressure_need > cap_need ? pressure_need : cap_need;
    uint64_t pending = vk_mem_reclaim_pending();
    // Detached instances can still be held by captured commands/publications before reaching backend deferral.
    // Include those bytes once, without counting the backend's deferred charge again.
    uint64_t captured_pending = material_ledger.pending_bytes - material_ledger.backend_accounted_bytes;
    pending += captured_pending;
    // Completed descriptor generations can still own detached instances. Ask the next worker-free replay
    // boundary to invalidate those dormant sets; taking the pool lock here would invert pool -> texture order.
    if (want && captured_pending) vk_exec_texture_publications_request_reclaim();
    // Pending allocation destruction is not free memory. Allow the collector to finish before deciding another
    // ordinary batch from a fresh sample. Critical pressure can make progress toward the remaining byte deficit.
    if (pending && !commit_critical) {
        reclaim_stats.pending++;
        want = 0;
    } else if (pending) {
        // Unlinked entries already reduced rel_bytes, so only physical-pressure demand receives pending credit.
        uint64_t remaining = pressure_need > pending ? pressure_need - pending : 0;
        want = remaining > cap_need ? remaining : cap_need;
    }
    if (want) {
        int why = over ? DROP_VRAM : commit_need ? DROP_COMMIT : DROP_CAP;
        uint64_t *count = why == DROP_VRAM ? &n_pressure_drops : why == DROP_COMMIT ? &n_commit_drops : &n_cap_drops;
        uint64_t freed = content_reclaim(want, 0);
        if (freed < want) freed += reclaim_released(want - freed, count, why, 0);
        // Live eviction cannot satisfy a retained-entry cap. It can satisfy only the outstanding measured pressure,
        // sharing the released batch's credit rather than starting an independent fixed-size eviction round.
        if (commit_evict_on < 0) commit_evict_on = rt_knob("TEX_COMMIT_EVICT", "1") == 1;
        uint64_t live_need = over > (commit_evict_on ? commit_need : 0) ? over : (commit_evict_on ? commit_need : 0);
        if (pending) live_need = live_need > pending ? live_need - pending : 0;
        if (tex_evict && freed < live_need) {
            n_commit_past += (uint64_t)(!over && commit_need != 0);
            freed += content_reclaim(live_need - freed, 1);
        }
        if (tex_evict && freed < live_need) {
            freed += evict_idle(live_need - freed, used, budget, over ? DROP_IDLE_VRAM : DROP_IDLE_COMMIT, 0);
            if (freed < live_need) evict_disused(live_need - freed, 0);
        }
        reclaim_stats.scheduled += freed;
    }
    reclaim_stats.ns += kern_now_ns() - started;
}

unsigned vk_texture_reclaim_heap(uint32_t domain, uint64_t bytes) {
    if (!plat_rmutex_trylock(&tex_lock)) return RC_BUDGET_RECLAIM_BUSY;
    uint64_t selected = 0;
    if (vram_pressure > 0 && tex_evict > 0) {
        selected = content_reclaim_in(bytes, 0, domain);
        if (selected < bytes) selected += reclaim_released(bytes - selected, &n_pressure_drops, DROP_VRAM, domain);
        if (selected < bytes) selected += content_reclaim_in(bytes - selected, 1, domain);
        if (selected < bytes) {
            RcBudgetSnapshot budget;
            resource_core_budget_snapshot(&budget);
            uint64_t total = budget.sample.total.amount[domain], free = budget.sample.free.amount[domain];
            selected += evict_idle(bytes - selected, total > free ? total - free : 0, total, DROP_IDLE_VRAM, domain);
        }
        if (selected < bytes) selected += evict_disused(bytes - selected, domain);
        reclaim_stats.scheduled += selected;
    }
    plat_rmutex_unlock(&tex_lock);
    return selected ? RC_BUDGET_RECLAIM_PENDING : RC_BUDGET_RECLAIM_NONE;
}

// ---------------------------------------------------------------- per-frame texture work (vk.h VK_TS_*)
// Sums for the frame being made, by the render and replay threads (atomics: both may add at once). vk_texstat_frame,
// called at each present (perf.c ft_frame), takes them; a frame whose texture work (creation, upload and upload flush)
// reaches NX2NAVI_TEXUP_LOG_MS gets a "texup:" line, so an area change's hitch shows where its time went (default 0:
// no lines; 16 is a useful value).
static volatile int64_t ts_ns[VK_TS_N], ts_n[VK_TS_N], ts_bytes[VK_TS_N];
static int ts_log_ms = -1;

static int ts_thread(void) {
    uint32_t tid = plat_thread_id();
    return tid == prof_render_tid || tid == prof_replay_tid;
}

void vk_texstat_time(int kind, uint64_t t0) {
    if (!t0 || !ts_thread()) return;
    plat_add64(&ts_ns[kind], (int64_t)(kern_now_ns() - t0));
    plat_inc64(&ts_n[kind]);
}

void vk_texstat_add(int kind, uint64_t n, uint64_t bytes) {
    if (!ts_thread()) return;
    plat_add64(&ts_n[kind], (int64_t)n);
    plat_add64(&ts_bytes[kind], (int64_t)bytes);
}

void vk_texstat_frame(uint64_t frame, uint64_t d) {
    if (ts_log_ms < 0) {
        ts_log_ms = cfg_int("NX2NAVI_TEXUP_LOG_MS");
        if (ts_log_ms < 0) ts_log_ms = 0;
    }
    int64_t ns[VK_TS_N], n[VK_TS_N], b[VK_TS_N];
    for (int k = 0; k < VK_TS_N; k++)
        ns[k] = plat_xchg64(&ts_ns[k], 0), n[k] = plat_xchg64(&ts_n[k], 0), b[k] = plat_xchg64(&ts_bytes[k], 0);
    double work = (ns[VK_TS_CREATE] + ns[VK_TS_UPLOAD] + ns[VK_TS_FLUSH]) / 1e6;
    static int32_t n_lines;
    if (!ts_log_ms || work < ts_log_ms || ++n_lines > 400) return;
    rt_log("texup: frame %llu: %.1f ms frame, texture work %.1f ms; created %lld in %.1f ms; uploads %lld (%.1f MiB) in "
           "%.1f ms: staging %.1f ms (%lld new buffers, %.1f MiB), storage copy %.1f ms, ASTC record %.1f ms (%lld "
           "scratch buffers made in %.1f ms); upload flush %lld in %.1f ms; new device memory of 32 MiB or more %lld "
           "(%.0f MiB)",
           (unsigned long long)frame, d / 1e6, work, (long long)n[VK_TS_CREATE], ns[VK_TS_CREATE] / 1e6,
           (long long)n[VK_TS_UPLOAD], b[VK_TS_UPLOAD] / 1048576.0, ns[VK_TS_UPLOAD] / 1e6, ns[VK_TS_STAGE] / 1e6,
           (long long)n[VK_TS_STG_NEW], b[VK_TS_STG_NEW] / 1048576.0, ns[VK_TS_COPY] / 1e6, ns[VK_TS_ASTC] / 1e6,
           (long long)n[VK_TS_SCRATCH], ns[VK_TS_SCRATCH] / 1e6, (long long)n[VK_TS_FLUSH], ns[VK_TS_FLUSH] / 1e6,
           (long long)n[VK_TS_DEVMEM], b[VK_TS_DEVMEM] / 1048576.0);
}

// ---------------------------------------------------------------- uploads
static uint32_t texel_alpha_one(int format, uint32_t *elem) {
    switch (format) {
    case 0x19: *elem = 1; return 0xFF;
    case 0x1A: *elem = 1; return 0x7F;
    case 0x1B: case 0x1C: *elem = 1; return 1;
    case 0x1D: *elem = 2; return 0x3C00;
    case 0x1E: *elem = 2; return 0xFFFF;
    case 0x1F: *elem = 2; return 0x7FFF;
    case 0x20: case 0x21: *elem = 2; return 1;
    case 0x22: *elem = 4; return 0x3F800000;
    default: *elem = 4; return 1;   // 0x23, 0x24
    }
}

// 3-component texels to 4 (n texels).
static void expand_rgb(int format, const uint8_t *src, uint8_t *dst, size_t n) {
    uint32_t e, one = texel_alpha_one(format, &e);
    for (size_t i = 0; i < n; i++, src += 3 * e, dst += 4 * e) {
        memcpy(dst, src, 3 * e);
        memcpy(dst + 3 * e, &one, e);
    }
}

static void shrink_rgb(int format, const uint8_t *src, uint8_t *dst, size_t n) {
    uint32_t e;
    texel_alpha_one(format, &e);
    for (size_t i = 0; i < n; i++, src += 4 * e, dst += 3 * e) memcpy(dst, src, 3 * e);
}

// NX2NAVI_ASTC=check: the compute decoder's texels of n regions (gpu: the regions one after the other) against
// astc_decode_ldr of the same raw blocks (raw: the staging bytes the regions point into).
static void astc_check(const Tex *e, const uint8_t *raw, const VkAstcRegion *ar, int n, const uint8_t *gpu) {
    static volatile int32_t n_bad;
    static uint64_t n_tex, n_texels, n_diff_tex;
    uint32_t bw = e->f.astc_bw, bh = e->f.astc_bh;
    uint64_t diff = 0, first = UINT64_MAX;
    uint32_t want = 0, got = 0;
    int first_k = 0;
    for (int k = 0; k < n; k++) {
        const VkAstcRegion *r = &ar[k];
        size_t sb = (size_t)((r->w + bw - 1) / bw) * ((r->h + bh - 1) / bh) * 16, st = (size_t)r->w * r->h * 4;
        uint8_t *cpu = malloc(st);
        for (uint32_t z = 0; z < r->slices; z++, gpu += st) {
            astc_decode_ldr(raw + r->src + z * sb, r->w, r->h, bw, bh, e->f.astc_srgb, cpu);
            if (!memcmp(cpu, gpu, st)) continue;
            for (size_t i = 0; i < st / 4; i++)
                if (memcmp(cpu + 4 * i, gpu + 4 * i, 4)) {
                    if (first == UINT64_MAX) {
                        first = i, first_k = k;
                        memcpy(&want, cpu + 4 * i, 4), memcpy(&got, gpu + 4 * i, 4);
                    }
                    diff++;
                }
        }
        free(cpu);
        n_texels += (uint64_t)r->w * r->h * r->slices;
    }
    n_tex++;
    if (diff) {
        n_diff_tex++;
        log_limited(&n_bad, "ASTC check: texture %#llx fmt %#x %ux%u: %llu texels differ, first region %d texel %llu "
                    "cpu %08x gpu %08x", (unsigned long long)e->pub.addr, e->t.d.format, bw, bh,
                    (unsigned long long)diff, first_k, (unsigned long long)first, want, got);
    }
    if (n_tex == 1 || !(n_tex & 63) || diff)
        rt_log("vk: ASTC check: %llu textures, %llu texels compared, %llu textures differ", (unsigned long long)n_tex,
               (unsigned long long)n_texels, (unsigned long long)n_diff_tex);
}

// Staging bytes of one part of a texture upload decoded or copied on the CPU (see upload). With NX2NAVI_ASTC=cpu a
// large ASTC array decodes to RGBA8 in one go: a staging buffer of 676682336 bytes failed (-2) on an Intel UHD with
// 8 GB of shared memory and the game closed before the title screen.
#define UPLOAD_PART (32ull << 20)   // fits the staging pool (vk_staging takes up to half of its 64 MiB block)

// A texture of at most CHASH_MAX bytes keeps a hash of its storage as it was uploaded. A write to its pages then
// re-uploads it only when its own bytes changed: Ocarina's frames rewrite hundreds of small textures' pages (shared
// with data the CPU writes, or written with the same bytes), about 420 re-uploads a frame of 1.5 KiB each, and one
// costs a staging buffer, a copy and a barrier, several microseconds, where hashing 1.5 KiB takes a fraction of one.
// A CPU write during the hash sets the pages' write bits again, so the next check sees it.
enum { CHASH_MAX = 64 << 10 };
static uint64_t content_hash(const void *p, uint64_t n) {
    const uint8_t *b = p;
    uint64_t h = 0x9e3779b97f4a7c15ull ^ n, i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, b + i, 8);
        h = (h ^ w) * 0xbf58476d1ce4e5b9ull;
        h ^= h >> 29;
    }
    for (; i < n; i++) h = (h ^ b[i]) * 0x94d049bb133111ebull;
    return h ^ (h >> 31);
}

// ASTC for the GPU decoder without the CPU deswizzle: the storage goes into staging as the game laid it out, in one
// copy, and the decoder reads each block from its block-linear place (VkAstcRegion.bl, astc_decode.comp bl_block).
// The CPU deswizzle moved every 16 bytes through the GOB arithmetic and was most of an ASTC upload's CPU time when an
// area loads. Fills ar (n = levels * layers, level-major as upload's regions) and returns 1 when every level and layer
// qualifies: block-linear, starting 16-byte aligned, its layout inside the storage. NX2NAVI_ASTC_GPU_DESWIZZLE=0 keeps
// the CPU deswizzle. levels counts the image's levels: level lv of the image is the game's level lv + skip (texture
// detail), which is where its blocks lie and what its size is.
static int astc_bl_regions(const Tex *e, uint32_t levels, uint32_t layers, int bw, int bh, VkAstcRegion *ar) {
    static int on = -1;
    if (on < 0) {
        on = cfg_bool("NX2NAVI_ASTC_GPU_DESWIZZLE");
        if (!on) rt_log("vk: ASTC blocks deswizzled on the CPU (NX2NAVI_ASTC_GPU_DESWIZZLE=0)");
    }
    const nvn_texdesc *d = &e->t.d;
    if (!on || nvn_tex_is_linear(d) || d->samples > 1 || d->target == NVN_TEXTURE_TARGET_2D_MULTISAMPLE ||
        d->target == NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY || d->target == NVN_TEXTURE_TARGET_BUFFER) return 0;
    uint32_t k = 0, sk = e->pub.skip;
    if (layers > e->t.L.layers || levels + sk > umax(d->levels, 1)) return 0;
    for (uint32_t lv = 0; lv < levels; lv++) {
        unsigned th, td;
        uint64_t first = nvn_tex_level_geometry(d, &e->t.L, lv + sk, &th, &td);
        uint32_t slices = d->target == NVN_TEXTURE_TARGET_3D ? mip(d->depth, lv + sk) : 1;
        if (th > 5 || td > 5) return 0;
        VkAstcRegion region = {.w = mip(d->width, lv + sk), .h = mip(d->height, lv + sk), .slices = slices,
                               .level = lv, .bl = 1, .th = (uint8_t)th, .td = (uint8_t)td};
        VkDeviceSize bytes = vk_astc_region_bytes(&region, (uint32_t)bw, (uint32_t)bh);
        for (uint32_t ly = 0; ly < layers; ly++) {
            region.src = first + (uint64_t)ly * e->t.L.layer_size;
            region.layer = ly;
            if ((region.src & 15) || region.src > e->t.L.size || bytes > e->t.L.size - region.src) return 0;
            ar[k++] = region;
        }
    }
    return 1;
}

// NX2NAVI_ASTC_ARENA=1 (the default): the raw ASTC blocks for the GPU decoder stage in a
// range of the staging arena (vk_staging_at) like the other formats, not in a VkBuffer of their own. vk_astc_record
// reads its source only through a buffer copy at each region's src, so the range's offset is added to the regions. A
// buffer per texture cost a vmaCreateBuffer and, after the batch, a vmaDestroyBuffer each; an area load uploads
// thousands. The check mode keeps its own buffer (astc_check reads the blocks at the regions' src offsets). 0: a buffer
// per texture. With the kept scratch, a Kakariko walk at 1440p (2026-11-11) went from 342 device memory allocations
// and 6 frames over 50 ms to 233 and 3.
static int astc_arena(void) {
    static int on = -1;
    if (on < 0) {
        on = cfg_bool("NX2NAVI_ASTC_ARENA");
        rt_log("vk: ASTC blocks for the GPU decoder stage in %s (NX2NAVI_ASTC_ARENA=%d)",
               on ? "the staging arena" : "a buffer per texture", on);
    }
    return on;
}

// Copies the whole storage into the image (every level and layer the image has). An image made without its top levels
// (texture detail, VkTexImage.skip) has the game's level lv + skip at its level lv: the loops below run over the image's
// levels and read the storage at the game's.
// Speculative retries of an upload whose decode had no memory are spaced by half a second of frames. A demanded
// use immediately retries preparation instead of accepting the speculative refusal as unavailable contents.
#define UP_RETRY_FRAMES 30
static uint64_t n_up_retry;
uint64_t vk_texture_upload_retries(void) { return __atomic_load_n(&n_up_retry, __ATOMIC_RELAXED); }

// 1 while an unuploaded texture's speculative refresh waits (e->up_retry; 0 for one never tried).
static int up_wait(const Tex *e) {
    return pool_ctx && e->up_retry && __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) < e->up_retry;
}

// ASTC as BC1: e gets an image of the other format, made with the same parameters, in place of its own: BC1 (bc 2) for
// the opaque content of its first upload, BC3 (bc 1) for content with alpha about to go into its BC1 image. The old
// image and its views go once the GPU is past the submission being recorded, as a destroyed texture's do (destroy_tex),
// so commands recorded with it keep it; the new one starts as a new image (init_image) in the upload batch, which runs
// before the part being recorded (in cb, the batch upload has open, or its own), and the slots that resolve to e look
// it up again (tex_gen_bump). 0 when no image could be made; e keeps its own.
static int astc_reformat(Tex *e, VkCommandBuffer cb, int bc) {
    static volatile int32_t n_failed;
    VkCtx *c = vk_ctx();
    const ImgKey *k = &e->ik;
    int s = e->f.astc_srgb;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = k->flags,
                            .imageType = (VkImageType)k->type,
                            .format = bc == 2 ? (s ? VK_FORMAT_BC1_RGB_SRGB_BLOCK : VK_FORMAT_BC1_RGB_UNORM_BLOCK)
                                              : (s ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK),
                            .extent = {k->w, k->h, k->d}, .mipLevels = k->levels, .arrayLayers = k->layers,
                            .samples = (VkSampleCountFlagBits)k->samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = k->usage, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    ImgKey nk;
    img_key_of(&ci, &nk);
    VmaAllocation a = NULL;
    int required = bc == 1 && !pool_ctx; // narrowing keeps valid BC3 contents; widening must preserve alpha
    VkImage img = suballoc_image_try(c, &ci, &a, SUBALLOC_MAX, 0, required);
    if (!img && vma_image_mode(c, &ci, &nk, &img, &a, required, "ASTC alpha", NULL) != VK_SUCCESS) {
        log_limited(&n_failed, "ASTC texture %#llx (%ux%u): no %s image could be made", (unsigned long long)e->pub.addr,
                    e->t.d.width, e->t.d.height, bc == 2 ? "BC1" : "BC3");
        return 0;
    }
    content_image_forget(e);
    if (e->material) content_release(e, 0);
    else {
        vk_exec_image_gone(e->pub.image);
        vk_defer_image(e->pub.image, e->alloc);
    }
    vk_exec_image_gone(img);   // views cached under the handle of a destroyed image (create_tex)
    int relink = e->ru_on;
    if (relink) ru_unlink(e);
    if (e->released) rel_bytes -= e->bytes;
    if (e->retiring) retiring_bytes -= e->bytes;
    VmaAllocationInfo own;
    vmaGetAllocationInfo(c->vma, a, &own);
    e->bytes = own.size;
    if (e->released) rel_bytes += e->bytes;
    if (e->retiring) retiring_bytes += e->bytes;
    image_owner_replaced(e, img);
    e->pub.image = img, e->alloc = a, e->reused = 0;
    e->pub.format = e->f.vk = ci.format;
    e->f.astc_bc = (uint8_t)bc;
    e->ik = nk;
    if (relink) ru_link(e);
    if (cb) {
        init_image(e, cb);
    } else {
        init_image(e, vk_upload_begin());
        vk_upload_end();
    }
    tex_gen_bump(e->key.addr);
    if (bc == 2) n_bc1_made++, n_bc1_made_bytes += e->bytes;
    else n_bc1_widened++;
    return 1;
}

// The upload's copy of size bytes of ASTC storage into staging, with the opaque check of its blocks: 1 when every block
// is opaque and *decoded stays within ASTC_OPAQUE_DECODES. A large texture's copy and check run on the ASTC decode
// workers (tex_astc_mt.c astc_blocks_opaque_mt), a small one's here.
static uint64_t n_bc1_up_checks, n_bc1_up_bytes;
static int astc_copy_opaque(const Tex *e, uint8_t *dst, const uint8_t *src, uint64_t size, uint32_t *decoded) {
    uint64_t nb = size / 16;
    int ok = astc_blocks_opaque_mt(src, nb, e->f.astc_bw, e->f.astc_bh, e->f.astc_srgb != 0, ASTC_OPAQUE_DECODES,
                                   decoded, dst);
    if (size % 16) memcpy(dst + 16 * nb, src + 16 * nb, size % 16);
    n_bc1_up_checks++, n_bc1_up_bytes += size;
    return ok;
}

// The range index contains GPU-authored CPU-addressable images. A page certificate describes guest writes only;
// it cannot certify a source whose authoritative contents still reside in another image.
// One bounded map of the original padded mip/layer ranges, independent of the resulting Vulkan representation.
// Unsupported layouts retain the complete-upload path instead of inventing partial coverage.
static int source_spans_init(Tex *e) {
    // Physical/virtual pool aliases need backing-incarnation normalization before joining this CPU-source lifecycle.
    if (e->t.pool_flags & (NVN_MEMORY_POOL_FLAGS_PHYSICAL | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) return 0;
    if (e->material_writable) return 0;
    if (e->source_spans) return e->source_count != 0;
    const tex_t *t = &e->t;
    const nvn_texdesc *d = &t->d;
    if (!e->pub.mirrored || e->pub.gpu_owned || e->material_writable || e->bound_to || e->sfill || e->pub.skip ||
        e->pub.type != VK_IMAGE_TYPE_2D || e->pub.samples != 1 || !e->pub.levels || !e->pub.layers ||
        e->pub.layers > TEXTURE_SOURCE_MAX_SPANS / e->pub.levels || nvn_gpu_only(e->pub.addr) ||
        !t->L.size || !t->L.layer_size || (t->pool_flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL)) return 0;
    uint32_t count = e->pub.levels * e->pub.layers;
    TextureSourceSpan spans[TEXTURE_SOURCE_MAX_SPANS];
    if (nvn_tex_is_linear(d)) {
        if (count != 1) return 0;
        spans[0] = (TextureSourceSpan){0, t->L.size};
    } else {
        if (e->pub.levels != umax(d->levels, 1) || e->pub.layers != t->L.layers) return 0;
        for (uint32_t lv = 0; lv < e->pub.levels; lv++) {
            unsigned th, td;
            uint64_t first = nvn_tex_level_geometry(d, &t->L, lv, &th, &td);
            uint64_t end = lv + 1 < e->pub.levels ? nvn_tex_level_geometry(d, &t->L, lv + 1, &th, &td) : t->L.layer_size;
            if (end <= first || end > t->L.layer_size) return 0;
            for (uint32_t ly = 0; ly < e->pub.layers; ly++) {
                if (ly && t->L.layer_size > UINT64_MAX / ly) return 0;
                uint64_t base = (uint64_t)ly * t->L.layer_size;
                if (base > t->L.size || end > t->L.size - base) return 0;
                spans[lv * e->pub.layers + ly] = (TextureSourceSpan){base + first, end - first};
            }
        }
    }
    if (!texture_source_spans_valid(t->L.size, spans, count)) return 0;
    e->source_spans = malloc(count * sizeof *spans);
    if (!e->source_spans) return 0;
    memcpy(e->source_spans, spans, count * sizeof *spans);
    e->source_count = count;
    return 1;
}

static void source_mapping_free(TextureSourceMapping *source) {
    if (!source) return;
    RcRegistry *r=rc_registry_runtime();
    for (uint32_t i=0;source->access && i<source->count;i++)
        if (source->access[i].owner.id) rc_registry_source_access_release(r,&source->access[i]);
    mem_backing_release(&source->lease);
    free(source->sample_intervals);
    free(source->sample_spans);
    free(source->access);
    free(source->observed);
    free(source->next);
    free(source->copied);
    free(source);
}

static void source_registration_release(Tex *e) {
    texture_registration_source_clear(e);
    source_mapping_free(e->source_mapping);
    e->source_mapping=NULL;
    e->source_vector_read=(RcRegistryReadObservation){0};
    e->source_canonical=0;
    e->source_compatibility_generation = 0;
    if (e->source_access.owner.id)
        rc_registry_source_access_release(rc_registry_runtime(), &e->source_access);
    e->source_access = (RcRegistrySourceAccess){0};
    e->material_version = (RcRegistryReadVersion){0};
    e->source_stamp = (TextureSourceStamp){0};
    e->source_authority_stamp = (TextureSourceStamp){0};
    e->source_authority = (TextureSourceAuthority){0};
    e->binding_proof = e->pool_binding_proof = (TextureBindingProof){0};
    e->compatibility_receipt = (RcRegistryBindingReceipt){0};
    e->compatibility_position = (RcRegistryPosition){0};
    e->checked = 0;
    e->checked_authority = 0;
    e->source_retry_domains = e->source_retry_submit = 0;
    e->source_retry_source = 0;
}

// The legacy preparation receipt covers a complete raw guest range, independently of the layout restrictions
// on immutable material preparation. A lease alone grants neither readable CPU contents nor a content version.
static RcRegistryResult source_compatibility_acquire(Tex *e) {
    if (e->released || nvn_gpu_only(e->pub.addr) ||
        (e->t.pool_flags & (NVN_MEMORY_POOL_FLAGS_PHYSICAL | NVN_MEMORY_POOL_FLAGS_VIRTUAL)))
        return RC_REGISTRY_UNSUPPORTED;
    return rc_registry_source_access_acquire(rc_registry_runtime(), e->t.serial,
        (RcSourceRange){RC_GUEST_COMPATIBILITY_BACKING, e->pub.addr, e->t.L.size}, &e->source_access);
}

typedef struct {
    TextureSourceSpan *spans;
    uint64_t size;
    uint32_t count, capacity;
    RcRegistryResult failed;
} TextureSampleFootprint;

static void source_footprint_append(void *arg, uint64_t offset, uint64_t size) {
    TextureSampleFootprint *f = arg;
    if (f->failed) return;
    if (offset > f->size || !size || size > f->size - offset) { f->failed = RC_REGISTRY_INVALID; return; }
    if (f->count) {
        TextureSourceSpan *prior = &f->spans[f->count - 1];
        uint64_t end = prior->offset + prior->size;
        if (offset < end) { f->failed = RC_REGISTRY_INVALID; return; }
        if (offset == end) { prior->size += size; return; }
    }
    if (f->count == f->capacity) {
        if (f->count == RC_REGISTRY_SOURCE_SPAN_LIMIT) { f->failed = RC_REGISTRY_UNSUPPORTED; return; }
        uint32_t capacity = f->capacity ? f->capacity * 2 : 16;
        TextureSourceSpan *spans = realloc(f->spans, (size_t)capacity * sizeof *spans);
        if (!spans) { f->failed = RC_REGISTRY_CAPACITY; return; }
        f->spans = spans;
        f->capacity = capacity;
    }
    f->spans[f->count++] = (TextureSourceSpan){offset, size};
}

static RcRegistryResult source_sample_footprint(const Tex *e, TextureSourceMapping *source) {
    // The ASTC decode/BC opacity cases can inspect the padded guest allocation. Those recipes keep their
    // complete-source proof and copy, with native ASTC sharing that conservative contract.
    VkFormat format = e->f.ideal;
    if (e->f.astc_bw || (format >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && format <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) ||
        (format >= VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK && format <= VK_FORMAT_ASTC_12x12_SFLOAT_BLOCK)) return RC_REGISTRY_OK;
    TextureSampleFootprint f = {.size = e->t.L.size};
    for (uint32_t ly = 0; ly < e->pub.layers && !f.failed; ly++)
        for (uint32_t lv = 0; lv < e->pub.levels && !f.failed; lv++)
            if (nvn_texels_slice_ranges(&e->t.d, lv, ly, 0, source_footprint_append, &f))
                f.failed = RC_REGISTRY_UNSUPPORTED;
    if (f.failed || !f.count || (f.count == 1 && f.spans[0].size == f.size)) {
        free(f.spans);
        // Unsupported geometry can use the complete canonical source contract. A validated footprint whose
        // metadata cannot be retained must report capacity instead of certifying an incomplete source.
        return f.failed == RC_REGISTRY_UNSUPPORTED ? RC_REGISTRY_OK : f.failed;
    }
    source->sample_spans = f.spans;
    source->sample_count = f.count;
    return RC_REGISTRY_OK;
}

static RcRegistryResult source_mapping_access(Tex *e, TextureSourceMapping *source) {
    uint32_t count = 0;
    const RcInterval *all = mem_backing_intervals(source->lease, &count);
    if (!count) return RC_REGISTRY_STALE;
    source->access = calloc(count, sizeof *source->access);
    source->observed = calloc(count, sizeof *source->observed);
    source->next = calloc(count, sizeof *source->next);
    source->copied = calloc(count, sizeof *source->copied);
    if (!source->access || !source->observed || !source->next || !source->copied) return RC_REGISTRY_CAPACITY;
    RcRegistry *registry = rc_registry_runtime();
    RcRegistryResult result = RC_REGISTRY_OK;
    if (!source->sample_count) {
        source->intervals = all;
        source->count = count;
        for (uint32_t i = 0; i < count && result == RC_REGISTRY_OK; i++)
            result = rc_registry_source_access_acquire_associated(registry, e->t.serial, all[i].range,
                                                                   e->pub.addr, &source->access[i]);
        return result;
    }
    source->sample_intervals = calloc(count, sizeof *source->sample_intervals);
    RcSourceRange *slices = malloc((size_t)source->sample_count * sizeof *slices);
    if (!source->sample_intervals || !slices) { free(slices); return RC_REGISTRY_CAPACITY; }
    source->intervals = source->sample_intervals;
    uint64_t cursor = 0;
    uint32_t start = 0;
    for (uint32_t i = 0; i < count && result == RC_REGISTRY_OK; i++) {
        const RcInterval *map = &all[i];
        uint64_t lo = map->address - e->pub.addr;
        if (map->address < e->pub.addr || lo != cursor || lo > e->t.L.size ||
            map->range.size > e->t.L.size - lo || !rc_range_valid(map->range)) {
            result = RC_REGISTRY_STALE;
            break;
        }
        uint64_t hi = lo + map->range.size;
        cursor = hi;
        uint32_t used = 0;
        for (uint32_t j = start; j < source->sample_count; j++) {
            TextureSourceSpan span = source->sample_spans[j];
            uint64_t end = span.offset + span.size;
            if (end <= lo) { start = j + 1; continue; }
            if (span.offset >= hi) break;
            uint64_t clipped_lo = span.offset > lo ? span.offset : lo;
            uint64_t clipped_end = end < hi ? end : hi;
            slices[used++] = (RcSourceRange){map->range.backing, map->range.offset + (clipped_lo - lo),
                                            clipped_end - clipped_lo};
        }
        if (!used) continue;
        uint32_t at = source->count++;
        source->sample_intervals[at] = *map;
        result = rc_registry_source_access_acquire_shaped(registry, e->t.serial, map->range, e->pub.addr,
                                                           slices, used, &source->access[at]);
    }
    free(slices);
    if (result != RC_REGISTRY_OK) return result;
    return source->count && cursor == e->t.L.size ? RC_REGISTRY_OK : RC_REGISTRY_STALE;
}

typedef struct {
    const Tex *entry;
    RcRegistryPosition read;
    const char *step;
    RcInterval retained, opened;
    RcRegistryHandle retained_source;
    VkMemCanonicalSourceQualification native;
    uint64_t start_generation, retained_generation, passed_generation, final_generation;
    uint32_t retained_count, opened_count, pins;
    int retained_current, captured, qualification;
} SampleMappingRefusal;

static _Thread_local SampleMappingRefusal sample_mapping_refusal;

static RcRegistryResult source_mapping_qualify(const MemBackingCapture *lease, uint64_t addr, uint64_t bytes,
                                               SampleMappingRefusal *note) {
    if (!note) return vk_mem_canonical_source_qualify(lease, addr, bytes);
    note->qualification = vk_mem_canonical_source_qualify_report(lease, addr, bytes, &note->native);
    return note->qualification;
}

static RcRegistryResult source_mapping_open(Tex *e, SampleMappingRefusal *note) {
    if (note) note->step = "open-allocation";
    TextureSourceMapping *source=calloc(1,sizeof *source);
    if (!source) return RC_REGISTRY_CAPACITY;
    RcBackingResult captured=mem_backing_capture(e->pub.addr,e->t.L.size,&source->lease);
    if (note) {
        note->step = "open-host-capture";
        note->captured = captured;
        const RcInterval *parts = mem_backing_intervals(source->lease, &note->opened_count);
        if (note->opened_count) note->opened = parts[0];
    }
    RcRegistryResult result = captured == RC_BACKING_ABSENT ? RC_REGISTRY_UNSUPPORTED : RC_REGISTRY_STALE;
    if (captured==RC_BACKING_OK) {
        uint64_t generation = vk_mem_gen();
        if (note) note->step = "open-provider";
        result = source_mapping_qualify(source->lease, e->pub.addr, e->t.L.size, note);
        if (note) note->passed_generation = generation, note->final_generation = vk_mem_gen();
        if (result != RC_REGISTRY_OK) {
            resource_bridge.canonical_excluded += result == RC_REGISTRY_UNSUPPORTED;
            source_mapping_free(source);
            return result;
        }
        source->native_generation = generation;
        if (!e->source_canonical) {
            source_registration_release(e);
            e->source_canonical = 1;
            resource_bridge.canonical_eligible++;
        }
        if (note) note->step = "open-footprint";
        result = source_sample_footprint(e, source);
        if (result == RC_REGISTRY_OK) {
            if (note) note->step = "open-registry-access";
            result = source_mapping_access(e, source);
        }
    } else if (captured==RC_BACKING_CAPACITY) result=RC_REGISTRY_CAPACITY;
    if (result==RC_REGISTRY_OK) {
        e->source_mapping=source;
        return RC_REGISTRY_OK;
    }
    source_mapping_free(source);
    return result;
}

static int source_mapping_domain_current_report(const Tex *e, SampleMappingRefusal *note) {
    TextureSourceMapping *mapped = e->source_mapping;
    if (!mapped) return 0;
    uint64_t generation = vk_mem_gen();
    if (mapped->native_generation == generation) return 1;
    if (note) note->step = "retained-provider";
    if (source_mapping_qualify(mapped->lease, e->pub.addr, e->t.L.size, note) != RC_REGISTRY_OK) return 0;
    if (note) note->passed_generation = generation, note->final_generation = vk_mem_gen();
    // The actual host lease and winning provider matched. Cache only the earlier clock so any
    // intervening publication still requires revalidation at a later use.
    mapped->native_generation = generation;
    return 1;
}

static int source_mapping_domain_current(const Tex *e) {
    return source_mapping_domain_current_report(e, NULL);
}

static int source_mapping_due(const Tex *e) {
    return !e->source_canonical && e->source_compatibility_generation != vk_mem_gen() && content_image_eligible(e);
}

static RcRegistryResult source_registration_acquire(Tex *e) {
    SampleMappingRefusal *note = sample_mapping_refusal.entry == e ? &sample_mapping_refusal : NULL;
    if (!e->source_canonical) {
        if (source_mapping_due(e)) {
            uint64_t generation = vk_mem_gen();
            RcRegistryResult selected = source_mapping_open(e, note);
            if (selected != RC_REGISTRY_UNSUPPORTED) return selected;
            const uint64_t after = vk_mem_gen();
            if (after != generation) {
                if (note) note->step = "compatibility-generation", note->passed_generation = generation,
                    note->final_generation = after;
                return RC_REGISTRY_STALE;
            }
            e->source_compatibility_generation = generation;
        }
        if (note) note->step = "compatibility-access";
        return source_compatibility_acquire(e);
    }
    if (e->source_mapping) {
        const int current = mem_backing_current(e->source_mapping->lease);
        if (note) note->retained_current = current, note->step = "retained-host";
        if (current) return source_mapping_domain_current_report(e, note) ? RC_REGISTRY_OK : RC_REGISTRY_STALE;
        if (e->source_mapping_pins) {
            if (note) note->step = "retained-stale-pinned";
            return RC_REGISTRY_STALE;
        }
        source_registration_release(e);
        e->source_canonical=1;
    }
    return source_mapping_open(e, note);
}

static int source_private_sample(const Tex *e) {
    // The sample's private upload can preserve bytes from before this operation. A mutable or bound image
    // needs its own ordered native feedback proof, even if its initial source mapping was canonical.
    return e->pub.mirrored && !e->pub.gpu_owned && !e->pub.gone && !e->gpu_dirty &&
           !e->bound_to && !e->sfill && !e->material_writable;
}

static int source_effects_read_allowed(const Tex *e) {
    if (!e->source_canonical) return vk_exec_effects_read_allowed(e->pub.addr,e->t.L.size);
    const TextureSourceMapping *source=e->source_mapping;
    if (!source_mapping_domain_current(e)) return 0;
    int private_sample = source_private_sample(e);
    uint32_t span = 0;
    for (uint32_t i = 0; i < source->count; ++i) {
        const RcInterval part = source->intervals[i];
        if (vk_exec_effects_read_allowed_range(part.range, private_sample)) continue;
        // A private upload with a proved sample footprint does not read the surrounding padding.
        // Mutable images and representations that inspect the complete source keep the full guard.
        if (!private_sample || !source->sample_count) return 0;
        const uint64_t begin = part.address - e->pub.addr, limit = begin + part.range.size;
        for (; span < source->sample_count; ++span) {
            const TextureSourceSpan sample = source->sample_spans[span];
            const uint64_t end = sample.offset + sample.size;
            if (end <= begin) continue;
            if (sample.offset >= limit) break;
            const uint64_t lo = sample.offset > begin ? sample.offset : begin;
            const uint64_t hi = end < limit ? end : limit;
            const RcSourceRange bytes = {part.range.backing, part.range.offset + (lo - begin), hi - lo};
            if (!vk_exec_effects_read_allowed_range(bytes, private_sample)) return 0;
            if (end > limit) break;
        }
    }
    return 1;
}

static int source_snapshot_hold(Tex *e) {
    TextureSourceMapping *mapped=e->source_mapping;
    if (!mapped) return !e->source_canonical && mem_read_hold(e->key.addr,e->t.L.size);
    if (!source_mapping_domain_current(e)) return 0;
    memcpy(mapped->copied,mapped->observed,(size_t)mapped->count*sizeof *mapped->copied);
    if (!mem_backing_read_hold(mapped->lease)) return 0;
    e->source_mapping_pins++;
    return 1;
}

static void source_snapshot_copy(const Tex *e, uint8_t *copy, size_t size) {
    const TextureSourceMapping *mapped = e->source_mapping;
    if (!mapped || !mapped->sample_count) {
        memcpy(copy, e->t.mem, size);
        return;
    }
    memset(copy, 0, size);
    for (uint32_t i = 0; i < mapped->sample_count; i++) {
        TextureSourceSpan span = mapped->sample_spans[i];
        memcpy(copy + span.offset, e->t.mem + span.offset, (size_t)span.size);
    }
}

static int source_snapshot_current(Tex *e,const TextureSourceAuthority *proof) {
    TextureSourceMapping *mapped=e->source_mapping;
    RcRegistryPosition position=vk_exec_resource_position();
    RcRegistry *r=rc_registry_runtime();
    if (!mapped) return !e->source_canonical && texture_authority_current(r,proof,position);
    if (!e->source_mapping_pins) return 0; // Compatibility capture cannot certify a newly selected native mapping.
    e->source_mapping_pins--;
    return mem_backing_current(mapped->lease) && source_mapping_domain_current(e) &&
        rc_registry_source_proofs_current(r,mapped->copied,mapped->count,position);
}

static int source_stamp_equal(const TextureSourceStamp *a, const TextureSourceStamp *b) {
    return a->mapping == b->mapping && a->protection == b->protection &&
           a->lineage == b->lineage && a->generation == b->generation;
}

static void source_note_refusal(Tex *e, int stage, RcRegistryResult result) {
    if (e->source_refusal) return;
    e->source_refusal = (uint8_t)stage;
    e->source_refusal_result = (uint8_t)result;
    e->source_refusal_position = vk_exec_resource_position();
}

static int source_observe_prior(Tex *e, const TextureSourceStamp *prior, TextureSourceObservation *out,
                                const TextureSourceAuthority *capture) {
    resource_bridge.observed++;
    *out = (TextureSourceObservation){0};
    e->source_blocked = 0;
    e->source_refusal = SOURCE_REFUSAL_NONE;
    e->source_refusal_result = RC_REGISTRY_OK;
    RcRegistry *r = rc_registry_runtime();
    TextureSourceAuthority prior_authority = {0};
    int prior_observed = prior && source_stamp_equal(prior,&e->source_authority_stamp);
    // A host stamp is a write-watch cutoff, not the identity of the registry observation. During copy
    // verification the fresh authority belongs to the captured bytes even if older material has the same stamp.
    int prior_committed = !capture && prior && source_stamp_equal(prior,&e->source_stamp);
    if (capture) prior_authority = *capture;
    else if (prior_committed) prior_authority = rc_registry_source_access_content(source_access_anchor(e));
    else if (prior_observed) prior_authority = e->source_authority;
    e->source_authority = (TextureSourceAuthority){0};
    e->source_authority_stamp = (TextureSourceStamp){0};
    if (e->released || !source_spans_init(e)) {
        texture_source_all_dirty(out, e->source_count);
        return TEX_SOURCE_UNKNOWN;
    }
    SampleMappingRefusal *mapping_note = NULL;
    if (rt_knob("GRAPHICS_PREP_TRACE", "0") && rc_registry_position_valid(vk_exec_resource_position())) {
        mapping_note = &sample_mapping_refusal;
        *mapping_note = (SampleMappingRefusal){.entry = e, .read = vk_exec_resource_position(),
            .start_generation = vk_mem_gen(), .retained_current = -1, .captured = -1, .qualification = -1,
            .pins = e->source_mapping_pins};
        const TextureSourceMapping *retained = e->source_mapping;
        if (retained) {
            const RcInterval *parts = mem_backing_intervals(retained->lease, &mapping_note->retained_count);
            if (mapping_note->retained_count) mapping_note->retained = parts[0];
            if (retained->count) mapping_note->retained_source = retained->access[0].owner.handle;
            mapping_note->retained_generation = retained->native_generation;
        }
    }
    RcRegistryResult acquired = source_registration_acquire(e);
    if (mapping_note && acquired != RC_REGISTRY_STALE) mapping_note->entry = NULL;
    if (acquired==RC_REGISTRY_OK && !source_effects_read_allowed(e)) {
        source_note_refusal(e, SOURCE_REFUSAL_EFFECTS, RC_REGISTRY_BLOCKED);
        e->source_blocked = 1;
        resource_bridge.blocked++;
        resource_bridge.canonical_blocked += e->source_canonical;
        texture_source_all_dirty(out, e->source_count);
        return TEX_SOURCE_UNKNOWN;
    }
    TextureSourceAuthority authority = {0};
    TextureSourceMapping *mapped=e->source_mapping;
    uint64_t scope=submit_epoch?submit_epoch:1;
    RcRegistryPosition position=vk_exec_resource_position();
    RcRegistryResult observed = acquired;
    if (acquired==RC_REGISTRY_OK) {
        if (mapped) {
            observed=rc_registry_source_access_observe_extents(r,mapped->access,mapped->count,scope,position,mapped->next);
            authority=mapped->next[0];
        } else observed=rc_registry_source_access_observe(r,&e->source_access,scope,position,&authority);
    }
    if (acquired != RC_REGISTRY_OK || observed != RC_REGISTRY_OK) {
        source_note_refusal(e, acquired != RC_REGISTRY_OK ? SOURCE_REFUSAL_ACQUIRE : SOURCE_REFUSAL_AUTHORITY, observed);
        if (acquired == RC_REGISTRY_CAPACITY) resource_bridge.source_capacity++;
        else if (acquired == RC_REGISTRY_STALE) resource_bridge.source_stale++;
        else if (acquired != RC_REGISTRY_OK) resource_bridge.source_other++;
        else if (observed == RC_REGISTRY_BLOCKED) resource_bridge.observe_authority++;
        else if (observed == RC_REGISTRY_STALE) resource_bridge.observe_stale++;
        else resource_bridge.observe_other++;
        e->source_blocked = 1;
        resource_bridge.blocked++;
        resource_bridge.canonical_blocked += e->source_canonical;
        texture_source_all_dirty(out, e->source_count);
        return TEX_SOURCE_UNKNOWN;
    }
    // A new clean observation cannot bless an older CPU certificate after a GPU writer has intervened. Some
    // direct GPU stores never set Windows CPU write-watch bits; their registry revision is the only dirty evidence.
    if (prior && !texture_authority_same(&prior_authority, &authority)) prior = NULL;
    for (uint32_t i=1;mapped && prior && i<mapped->count;i++) {
        TextureSourceAuthority previous = capture ? mapped->copied[i] :
            prior_committed ? rc_registry_source_access_content(&mapped->access[i]) : mapped->observed[i];
        if (!texture_authority_same(&previous, &mapped->next[i])) prior = NULL;
    }
    int state = vk_mem_observe_subresources(e->pub.addr, e->t.L.size, prior, submit_epoch,
                                            e->source_spans, e->source_count, out);
    int current=mapped?mem_backing_current(mapped->lease) && source_mapping_domain_current(e) &&
        rc_registry_source_proofs_current(r,mapped->next,mapped->count,position):texture_authority_current(r,&authority,position);
    if (!current) {
        source_note_refusal(e, SOURCE_REFUSAL_RACE, RC_REGISTRY_STALE);
        resource_bridge.raced++;
        e->source_blocked = 1;
        resource_bridge.blocked++;
        resource_bridge.canonical_blocked += e->source_canonical;
        *out = (TextureSourceObservation){0};
        texture_source_all_dirty(out, e->source_count);
        return TEX_SOURCE_UNKNOWN;
    }
    // The registry covers registrations and all reported writers. Memory observation is still required for guest
    // stores that do not call a notification hook. Neither proof alone certifies current contents.
    if (mapped) {
        TextureSourceAuthority *previous=mapped->observed;
        mapped->observed=mapped->next;mapped->next=previous;
    }
    e->source_authority = authority;
    e->source_authority_stamp = out->stamp;
    if (!texture_source_stamp_valid(&out->stamp)) {
        e->source_tracking_failure = out->tracking_failure;
        source_note_refusal(e, SOURCE_REFUSAL_WATCH, RC_REGISTRY_UNSUPPORTED);
    }
    return state;
}

static int source_observe(Tex *e, const TextureSourceStamp *prior, TextureSourceObservation *out) {
    return source_observe_prior(e, prior, out, NULL);
}

static int source_snapshot_verify(Tex *e, const TextureSourceStamp *before, const TextureSourceAuthority *proof) {
    enum { HOST_DIRTY = 1, SOURCE_MOVED = 2, MAPPING_CHANGED = 4, PROTECTION_CHANGED = 8,
           LINEAGE_CHANGED = 16, PROVIDER_CHANGED = 32 };
    TextureSourceObservation after;
    int state = source_observe_prior(e, before, &after, proof);
    // Release the pinned backing regardless of the post-copy outcome. The old proof must still cover
    // every actual source extent at this read; a new observation cannot certify bytes after a real write.
    int current = source_snapshot_current(e, proof);
    unsigned mismatch = 0;
    if (state != TEX_SOURCE_CLEAN) mismatch |= HOST_DIRTY;
    if (!current) mismatch |= SOURCE_MOVED;
    // The host serials may advance for other addresses. Retain the pre-copy cutoff after checking the
    // actual source range, including protection changes that would prevent publication under that cutoff.
    if (!mem_mapping_range_unchanged(e->pub.addr, e->t.L.size, before->mapping)) mismatch |= MAPPING_CHANGED;
    if (!mem_protection_range_unchanged(e->pub.addr, e->t.L.size, before->protection)) mismatch |= PROTECTION_CHANGED;
    if (after.stamp.lineage != before->lineage) mismatch |= LINEAGE_CHANGED;
    if (!content_image_eligible(e)) mismatch |= PROVIDER_CHANGED;
    e->source_snapshot_mismatch = (uint8_t)mismatch;
    return !mismatch;
}

static int source_permission_at(Tex *e, RcRegistryPosition position, RcRegistryReadObservation *out) {
    if (e->source_canonical) {
        TextureSourceMapping *mapped=e->source_mapping;
        if (!mapped || !mem_backing_current(mapped->lease) ||
            rc_registry_source_access_read_extents(rc_registry_runtime(),mapped->access,mapped->count,submit_epoch,
                                                 position,&e->source_vector_read)!=RC_REGISTRY_OK) return 0;
        if (out) *out=e->source_vector_read;
        return 1;
    }
    return rc_registry_source_access_read(rc_registry_runtime(), &e->source_access, submit_epoch,
                                          position, out) == RC_REGISTRY_OK;
}
static int source_permission_current(Tex *e) {
    if (e->source_canonical) {
        RcRegistryPosition position=vk_exec_resource_position();
        if (rc_registry_position_valid(position)) return source_permission_at(e,position,NULL);
        TextureSourceMapping *mapped=e->source_mapping;
        return mapped && mem_backing_current(mapped->lease) &&
            rc_registry_source_access_current_extents(rc_registry_runtime(),mapped->access,mapped->count,submit_epoch,position);
    }
    return rc_registry_source_access_current(rc_registry_runtime(), &e->source_access, submit_epoch,
                                             vk_exec_resource_position());
}

static const Tex *texture_source_entry_locked(int id) {
    if (id < 0 || id >= ntslots || !tslots[id].used) return NULL;
    const TexSlot *slot = &tslots[id];
    const Tex *current = texture_registration_source(slot);
    if (current) return current;
    const Tex *e = slot->cgen == agen[sinfo[id] & 0xffff] ? slot->ce : NULL;
    if (!e || e->t.serial != slot->t.serial) {
        TexKey key;
        make_key(&slot->t, &key);
        e = nvn_hm_get(&by_key, &key);
        if (!e || e->t.serial != slot->t.serial) return NULL;
    }
    return e->source_canonical ? e : NULL;
}

static void texture_source_report_locked(int logical) {
    const Tex *e = texture_source_entry_locked(vk_texture_pool_slot_locked(vk_exec_texture_pool(), logical));
    if (!e) return;
    static const char *const stages[] = {"unclassified", "mapping acquisition", "operation effects", "registry authority",
        "host write tracking", "observation race", "snapshot capacity", "snapshot mapping", "snapshot changed",
        "snapshot commit", "no snapshot", "required restoration", "binding permission", "upload unavailable"};
    const TextureSourceMapping *mapping = e->source_mapping;
    RcRegistryPosition position = vk_exec_resource_position();
    rt_log("vk: refused canonical source stage %s result %u; guest %#llx+%#llx object %llu "
           "format %#x target %d %ux%u levels %u layers %u stride %u; backing intervals %u "
           "recording %llu/%llu; uploaded %u retry %llu held image %#llx",
           stages[e->source_refusal], e->source_refusal_result, (unsigned long long)e->pub.addr,
           (unsigned long long)e->t.L.size, (unsigned long long)e->t.serial, e->t.d.format, e->t.d.target,
           e->t.d.width, e->t.d.height, e->pub.levels, e->pub.layers,
           nvn_tex_is_linear(&e->t.d) ? nvn_tex_linear_stride(&e->t.d) : 0,
           mapping ? mapping->count : 0, (unsigned long long)position.scene, (unsigned long long)position.ordinal,
           e->uploaded, (unsigned long long)e->up_retry, (unsigned long long)e->pub.image);
    if (e->source_refusal == SOURCE_REFUSAL_SNAPSHOT_CHANGED)
        rt_log("vk: snapshot verification mismatch bits %#x (host/authority/mapping/protection/lineage/provider)",
               e->source_snapshot_mismatch);
    if (!mapping) return;
    RcRegistryPosition query = e->source_refusal == SOURCE_REFUSAL_EFFECTS ? (RcRegistryPosition){0} : position;
    for (uint32_t i = 0; i < mapping->count; i++) {
        const RcInterval *interval = &mapping->intervals[i];
        RcRegistryReadBlocker blocker;
        if (!rc_registry_diagnose_read_blocker(rc_registry_runtime(), interval->range, query, &blocker)) continue;
        const RcRegistryDiagnosticSample *s = &blocker.sample;
        rt_log("vk: refused source current blocker %s command guard %u origin %p at %llu/%llu, mapping %llu "
               "guest %#llx backing %llu:%#llx+%#llx, writer %llu/%u range %llu:%#llx+%#llx producer %llu/%llu "
               "submit %llu image %#llx guest %#llx mapping %llu flags %#x",
               rc_registry_diagnostic_name(blocker.reason), blocker.guard_reason, (void *)blocker.writer_origin,
               (unsigned long long)blocker.origin_position.scene, (unsigned long long)blocker.origin_position.ordinal,
               (unsigned long long)interval->mapping, (unsigned long long)interval->address,
               (unsigned long long)interval->range.backing, (unsigned long long)interval->range.offset,
               (unsigned long long)interval->range.size, (unsigned long long)s->writer.id, s->writer.index,
               (unsigned long long)s->range.backing, (unsigned long long)s->range.offset, (unsigned long long)s->range.size,
               (unsigned long long)s->position.scene, (unsigned long long)s->position.ordinal,
               (unsigned long long)s->submission, (unsigned long long)s->writer_image,
               (unsigned long long)blocker.writer_address, (unsigned long long)blocker.writer_mapping, s->flags);
        if (blocker.guard_reason == RC_REGISTRY_GUARD_GPA_PROJECTION)
            vk_gpa_report_write_blocker(s->writer, interval->range);
        return;
    }
    rt_log("vk: refused source has no current overlapping registry blocker");
}

static void source_commit(Tex *e, const TextureSourceStamp *stamp, int same_contents) {
    TextureSourceStamp saved = *stamp;
    stamp = &saved;
    TextureSourceAuthority authority = e->source_authority;
    TextureSourceMapping *mapped=e->source_mapping;
    const TextureSourceAuthority *proofs=mapped?mapped->observed:&authority;
    int paired = source_stamp_equal(stamp, &e->source_authority_stamp);
    if (e->source_copy && source_stamp_equal(stamp, &e->source_copy_stamp)) {
        authority = e->source_copy_authority;
        if (mapped) proofs=mapped->copied;
        paired = 1;
    }
    int retained = same_contents && texture_source_stamp_valid(&e->source_stamp);
    e->source_stamp = (TextureSourceStamp){0};
    if (!texture_source_stamp_valid(stamp) || !paired ||
        !mem_mapping_range_unchanged(e->pub.addr, e->t.L.size, stamp->mapping) ||
        !mem_protection_range_unchanged(e->pub.addr, e->t.L.size, stamp->protection)) return;
    // Native cutoff validation precedes the service commit. That commit owns the distinction between unchanged
    // copied bytes and current read permission; retaining a cutoff alone never authorizes another consumer.
    int changed;
    if (e->source_canonical && (!mapped || !mem_backing_current(mapped->lease))) return;
    RcRegistryResult committed=mapped?rc_registry_source_access_commit_extents(rc_registry_runtime(),mapped->access,
        proofs,mapped->count,retained,&changed):rc_registry_source_access_commit(rc_registry_runtime(),&e->source_access,
        &authority,retained,&changed);
    if (committed!=RC_REGISTRY_OK) return;
    e->source_stamp = *stamp;
    if (changed) e->material_version = (RcRegistryReadVersion){0};
    e->binding_proof = e->pool_binding_proof = (TextureBindingProof){0};
    e->wgen = stamp->generation;
}

#include "vk_texture_content.h"
#include "vk_texture_uses.h"

static void storage_host_init_drop(Tex *entry) {
    texture_use_part_release(entry->host_storage_init_part);
    entry->host_storage_init_part = NULL;
}

static void storage_host_init_capture(Tex *entry, RcRegistryPosition position) {
    if (!rc_registry_position_valid(position)) return;
    TextureUseBatch *part = texture_use_active(position.scene, 1);
    if (part) entry->host_storage_init_part = texture_use_part_retain(part);
}
#include "vk_texture_pool_names.h"
#include "vk_texture_registrations.h"

static int source_upload_retain_current(Tex *e) {
    // Restoration borrowed the exact previously selected material. Its source is deliberately historical.
    if (e->source_borrowed) return 1;
    TextureSourceMapping *mapped = e->source_mapping;
    RcRegistryPosition position = vk_exec_resource_position();
    return mapped && !rc_registry_position_compare(e->source_copy_authority.ordered.position, position) &&
        mem_backing_current(mapped->lease) && source_mapping_domain_current(e) &&
        rc_registry_source_proofs_current(rc_registry_runtime(), mapped->copied, mapped->count, position);
}

static int source_upload_prepare(Tex *e, const TextureSourceObservation *observed, TextureSourceObservation *observation) {
    // Creation can stage a convenience capture before the consuming operation. A current upload needs a
    // capture at its own authorized position; an older private payload cannot certify today's bytes.
    if (e->source_canonical && e->source_copy && !source_upload_retain_current(e))
        content_source_discard(e);
    int retry_capture = 0;
    if (observed && e->source_canonical && !e->source_copy && e->source_refusal) {
        retry_capture = e->source_refusal_result == RC_REGISTRY_STALE &&
            (e->source_refusal == SOURCE_REFUSAL_SNAPSHOT_MAPPING ||
             e->source_refusal == SOURCE_REFUSAL_SNAPSHOT_CHANGED ||
             e->source_refusal == SOURCE_REFUSAL_SNAPSHOT_COMMIT ||
             e->source_refusal == SOURCE_REFUSAL_RACE);
        // This operation already attempted canonical preparation. Keep a real writer, policy or capacity
        // refusal attached to it rather than replacing the evidence with an unpaired late observation.
        if (!retry_capture) { e->source_blocked = 1; return 0; }
    }
    if (observed) *observation = *observed;
    else if (!e->source_copy) source_observe(e, NULL, observation);
    // Optional preparation may have advanced the scratch observation without retaining a source capture.
    // Re-observe before this upload reads any bytes; a later observation must never certify an earlier copy.
    if (!e->source_copy && observed &&
        (retry_capture || !source_stamp_equal(&observation->stamp, &e->source_authority_stamp)))
        source_observe(e, NULL, observation);
    // A newly available or revalidated source gets one required capture attempt at the same read position.
    // Only its owned bytes can cross the upload boundary.
    if (e->source_canonical && !e->source_copy && !e->source_blocked &&
        texture_source_stamp_valid(&observation->stamp)) {
        if (vk_exec_turn_due()) { tex_deferred = 1; return 0; }
        if (content_early_prepare(e) || tex_deferred) return 0;
    }
    if (e->source_canonical && !e->source_copy) {
        source_note_refusal(e, SOURCE_REFUSAL_SNAPSHOT_MISSING, RC_REGISTRY_UNSUPPORTED);
        e->source_blocked=1;
        return 0;
    }
    return 1;
}

static void upload(Tex *e, const VkDirtyPages *dirty, int tracked, const TextureSourceObservation *observed) {
    if (e->material && vk_exec_turn_due()) { tex_deferred = 1; return; }
    TextureSourceObservation observation = {0};
    if (!source_upload_prepare(e, observed, &observation)) return;
    int snapshot = e->source_copy != NULL;
    TextureSourceStamp cutoff = snapshot ? e->source_copy_stamp : observation.stamp;
    uint8_t material_digest[32];
    int material_ready = snapshot && e->source_digest_valid;
    if (material_ready) memcpy(material_digest, e->source_digest, sizeof material_digest);
    // Earlier draws keep the old immutable version, even if this is its only current logical association.
    if (!content_write_begin(e, !snapshot)) return;
    content_image_forget(e);
    static volatile int32_t n_bad, n_undecoded, n_split;
    int source_complete = 1;
    int no_mem = 0;   // a part's ASTC decode had no memory: the texture is uploaded again later
    tex_t source = e->source_recipe ? *e->source_recipe : e->t;
    if (snapshot) source.mem = e->source_copy;
    const tex_t *t = &source;
    const nvn_texdesc *d = &t->d;
    uint64_t prior_map = e->upload_mapping, prior_protection = e->upload_protection;
    uint64_t mapping = 0, protection = 0;
    e->upload_mapping = 0;
    int bw, bh, bpb = nvn_fmt_bpb(d->format, &bw, &bh);
    if (!bpb || !t->mem) { content_source_discard(e); return; }
    // A stale slot (the bindless pools look every slot up): no upload; a later write to mapped storage uploads it
    // (make_fresh_snap).
    if (!snapshot && !mem_readable(e->pub.addr, e->t.L.size)) {
        static volatile int32_t n_unmapped;
        log_limited(&n_unmapped, "texture %#llx (%llu bytes): storage not mapped; not uploaded",
                    (unsigned long long)e->pub.addr, (unsigned long long)e->t.L.size);
        e->uploaded = 1;
        return;
    }
    e->chash_ok = e->t.L.size <= CHASH_MAX;   // the hash of what this upload copies (make_fresh_snap compares it)
    if (e->chash_ok) {
        // read with the storage held mapped, as the copies below: the game unmaps a texture's memory on its own thread
        if (snapshot || mem_read_hold(e->pub.addr, e->t.L.size)) {
            e->chash = content_hash(t->mem, t->L.size);
            if (!snapshot) mem_read_release();
        } else {
            e->chash_ok = 0;
        }
    }
    static __thread char ctx[160];   // what this thread copies, for a crash report
    snprintf(ctx, sizeof ctx, "texture upload %#llx (%llu bytes, fmt %#x %ux%u)", (unsigned long long)e->pub.addr,
             (unsigned long long)e->t.L.size, d->format, d->width, d->height);
    uint64_t p0 = perf_begin(), u0 = kern_now_ns();
    int linear = nvn_tex_is_linear(d), is3d = d->target == NVN_TEXTURE_TARGET_3D, one_d = e->pub.type == VK_IMAGE_TYPE_1D;
    uint32_t levels = linear ? 1 : e->pub.levels, layers = linear ? 1 : e->pub.layers;
    int astc = e->f.astc_bw != 0, rgb = e->f.expand_rgb;
    int agpu = astc && vk_astc_gpu(), acheck = agpu && vk_astc_mode() == VK_ASTC_CHECK;   // raw blocks to the GPU
    uint32_t n = levels * layers, k = 0, sk = linear ? 0 : e->pub.skip;
    VkAstcRegion *ar = agpu ? calloc(n, sizeof *ar) : NULL;
    if (agpu && !ar) rt_fatal("vk: out of memory for ASTC upload regions");
    int gdsw = agpu && !acheck && !one_d && astc_bl_regions(e, levels, layers, bw, bh, ar);
    VkBufferImageCopy *rg = gdsw ? NULL : calloc(n, sizeof *rg);
    if (!gdsw && !rg) rt_fatal("vk: out of memory for texture upload regions");
    VkDeviceSize total = 0, decoded = 0;
    uint64_t src_bytes = 0;   // the storage bytes the image's levels take (all of the storage unless levels are left out)
    for (uint32_t lv = 0; !gdsw && lv < levels; lv++)
        for (uint32_t ly = 0; ly < layers; ly++) {
            uint32_t w = mip(d->width, lv + sk), h = one_d ? 1 : mip(d->height, lv + sk), sl = is3d ? mip(d->depth, lv + sk) : 1;
            uint64_t texels = (uint64_t)w * h * sl, raw = (uint64_t)(w + bw - 1) / bw * bpb * ((h + bh - 1) / bh) * sl;
            uint64_t out = agpu ? raw : astc ? texels * 4 : rgb ? texels * (uint64_t)bpb / 3 * 4 : raw;
            rg[k++] = (VkBufferImageCopy){.bufferOffset = total, .imageSubresource = {e->pub.aspect, lv, ly, 1},
                                          .imageExtent = {w, h, sl}};
            total += (out + 15) & ~15ull;
            decoded += texels * 4;
            src_bytes += raw;
        }
    if (!sk) src_bytes = t->L.size;
    VkBuffer sb, rbuf = VK_NULL_HANDLE;
    VmaAllocation ralloc = NULL;
    uint8_t *rmap = NULL, *raw_copy = NULL;
    int checked = 0, parts = 1;
    // ASTC as BC1: a BC1 image takes opaque content only, and a BC3 one that may turn BC1 (bc1_try) does at its
    // first upload when the content is opaque (astc_reformat). The blocks the GPU decoder takes as they lie (gdsw) are
    // checked as they are copied; the others are checked here first. Without memory for a BC3 image the upload waits as
    // one without memory for its decode does (no_mem); without memory for a BC1 one the texture stays BC3.
    int bc1 = e->f.astc_bc == 2, try1 = e->bc1_try && e->f.astc_bc == 1 && !e->n_up, opq = 1;
    uint32_t bc1_dec = 0;
    e->bc1_try = 0;
    if ((bc1 || try1) && !gdsw) {
        opq = astc_opaque(t, e->pub.addr, &e->f, snapshot);
        if (bc1 && !opq && !astc_reformat(e, VK_NULL_HANDLE, 1)) {
            e->uploaded = 0;
            e->up_retry = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) + UP_RETRY_FRAMES;
            __atomic_add_fetch(&n_up_retry, 1, __ATOMIC_RELAXED);
            free(ar), free(rg);
            content_source_discard(e);
            return;
        }
        if (try1 && opq) astc_reformat(e, VK_NULL_HANDLE, 2);
        bc1 = try1 = 0;
    }
    int check = bc1 || try1;
    uint32_t all_regions = n;
    uint64_t full_bytes = src_bytes;
    int can_retain = tracked && gdsw && !bc1 && n > 1 && t->L.size > CHASH_MAX &&
                     e->pub.mirrored && !e->sfill && !e->released && !e->retiring && !e->pub.gpu_owned;
    int partial = 0;
    // The caller proved which subresources changed before invalidating the previous certificate for this write.
    int select = e->uploaded && !snapshot && observed && texture_source_stamp_valid(&observation.stamp) &&
                 e->source_count == all_regions && !check && !bc1 && !acheck && !sk;
    if (select) {
        uint32_t keep = 0;
        uint64_t included = 0, packed = 0;
        for (k = 0; k < all_regions; k++) {
            if (!texture_source_span_dirty(&observation, k)) continue;
            included += e->source_spans[k].size;
            if (gdsw) ar[keep] = ar[k];
            else {
                VkDeviceSize bytes = (k + 1 < all_regions ? rg[k + 1].bufferOffset : total) - rg[k].bufferOffset;
                rg[keep] = rg[k];
                rg[keep].bufferOffset = packed;
                packed += bytes;
            }
            keep++;
        }
        if (keep && keep < all_regions) {
            n = keep;
            partial = 1;
            src_bytes = included;
            if (!gdsw) total = packed;
            prior_map = observation.stamp.mapping;
            prior_protection = observation.stamp.protection;
        }
    }
    if (!snapshot && !partial && can_retain && !check && dirty && dirty->hi > dirty->lo && prior_map) {
        uint32_t keep = 0;
        uint64_t included = 0, packed = 0;
        for (k = 0; k < n; k++) {
            uint64_t start = e->pub.addr + ar[k].src;
            VkDeviceSize bytes = vk_astc_region_bytes(&ar[k], bw, bh);
            packed += bytes;
            if (start < dirty->hi && dirty->lo < start + bytes) {
                included += bytes;
                keep++;
            }
        }
        // Packing individual mips can include tile padding. Use it only when
        // it leaves both transfer work and decoder work out of this upload.
        if (sk) full_bytes = packed;
        if (keep && keep < n && included < full_bytes) {
            keep = 0;
            for (k = 0; k < n; k++) {
                uint64_t start = e->pub.addr + ar[k].src;
                if (start >= dirty->hi || dirty->lo >= start + vk_astc_region_bytes(&ar[k], bw, bh)) continue;
                ar[keep++] = ar[k];
            }
            n = keep;
            partial = 1;
        }
    }
    // A CPU decode or copy stages at most UPLOAD_PART bytes per staging buffer (a larger region alone), recording
    // one copy per buffer. Each completed part may checkpoint the upload batch; queue order preserves its barriers.
    // The GPU decoder takes the raw blocks of every region from one buffer.
    for (uint32_t k0 = 0, k1; k0 < n; k0 = k1) {
        VkDeviceSize base = gdsw ? 0 : rg[k0].bufferOffset;
        k1 = agpu ? n : k0 + 1;
        while (k1 < n && (k1 + 1 < n ? rg[k1 + 1].bufferOffset : total) - base <= UPLOAD_PART) k1++;
        VkDeviceSize size = gdsw ? t->L.size : (k1 < n ? rg[k1].bufferOffset : total) - base;
        // Without its top levels, only the levels the image has: each region's blocks as they lie in the storage, one
        // after the other (the top level is three quarters of the bytes, and an array keeps each layer's levels
        // together, so the kept levels are no single range).
        if (gdsw && (sk || partial)) {
            size = 0;
            for (k = 0; k < n; k++) size += vk_astc_region_bytes(&ar[k], (uint32_t)bw, (uint32_t)bh);
            src_bytes = size;
        }
        if (k0) parts++;
        VkCommandBuffer cb = vk_upload_begin();
        // The part stages in a range of the staging arena (vk_staging_at, its offset added to the regions below), or in
        // a buffer of its own at offset 0 when larger than an arena range; the GPU decoder takes one with
        // NX2NAVI_ASTC_ARENA=0 or in the check mode (astc_arena).
        VkDeviceSize soff = 0;
        uint64_t s0 = kern_now_ns();
        uint8_t *stg = agpu && (acheck || !astc_arena()) ? vk_staging(size, &sb, NULL) : vk_staging_at(size, &sb, &soff);
        vk_texstat_time(VK_TS_STAGE, s0);
        uint64_t c0 = kern_now_ns();   // the storage copies and decodes of this part (VK_TS_COPY)
        if (acheck) rmap = vk_staging(decoded, &rbuf, &ralloc);
        // The part's copies out of the storage, with it held mapped (mem_read_hold): the game releases a texture's
        // memory on its own thread, and a decommit in the middle of a copy faulted (tex_bl_copy). Only the copies run
        // held, so a waiting unmap and the guest's memory calls behind it never wait for the staging block or a decode.
        // Storage released since the check above uploads as zeros, as the game no longer has that texture.
        uint8_t **tmps = gdsw ? NULL : calloc(k1 - k0, sizeof *tmps);
        int lease = !snapshot && mem_read_hold(e->pub.addr, e->t.L.size);
        int held = snapshot || lease;
        if (held && can_retain) {
            mapping = mem_mapping_serial();
            protection = mem_protection_serial();
        }
        if (partial && (!held || !mem_mapping_range_unchanged(e->pub.addr, t->L.size, prior_map) ||
                        !mem_protection_range_unchanged(e->pub.addr, t->L.size, prior_protection))) {
            if (lease) mem_read_release();
            vk_upload_end();
            free(ar);
            free(rg);
            upload(e, NULL, tracked, NULL);
            return;
        }
        if (held) plat_crash_context(ctx);
        else {
            static volatile int32_t n_gone;
            log_limited(&n_gone, "texture %#llx (%llu bytes): storage released during the upload; uploaded as zeros",
                        (unsigned long long)e->pub.addr, (unsigned long long)e->t.L.size);
            // the image holds zeros, not the bytes hashed above: the same bytes mapped back there upload again
            e->chash_ok = 0;
            source_complete = 0;
        }
        if (gdsw && !sk && !partial) {
            if (held && check) opq = astc_copy_opaque(e, stg, t->mem, size, &bc1_dec);
            else if (held) memcpy(stg, t->mem, size);
            else memset(stg, 0, size);
        } else if (gdsw) {
            VkDeviceSize at = 0;
            for (k = 0; k < n; k++) {   // astc_bl_regions checked that each lies inside the storage
                VkDeviceSize nb = vk_astc_region_bytes(&ar[k], (uint32_t)bw, (uint32_t)bh);
                if (held && check) opq &= astc_copy_opaque(e, stg + at, t->mem + ar[k].src, nb, &bc1_dec);
                else if (held) memcpy(stg + at, t->mem + ar[k].src, nb);
                else memset(stg + at, 0, nb);
                ar[k].src = at, at += nb;
            }
        }
        for (k = k0; k < k1 && !gdsw; k++) {
            uint32_t lv = rg[k].imageSubresource.mipLevel, ly = rg[k].imageSubresource.baseArrayLayer;
            uint32_t w = rg[k].imageExtent.width, h = rg[k].imageExtent.height, sl = rg[k].imageExtent.depth;
            uint32_t rb = (w + bw - 1) / bw * (uint32_t)bpb, rows = (h + bh - 1) / bh;
            size_t raw = (size_t)rb * rows * sl;
            rg[k].bufferOffset -= base;
            uint8_t *dst = stg + rg[k].bufferOffset, *tmp = (astc && !agpu) || rgb ? malloc(raw) : NULL;
            tmps[k - k0] = tmp;
            if (!held) {
                memset(tmp ? tmp : dst, 0, raw);
            } else if (nvn_deswizzle(d, lv + sk, ly, t->mem, tmp ? tmp : dst, rb)) {
                log_limited(&n_bad, "texture %#llx fmt %#x target %d: level %u layer %u has no CPU layout; uploaded as zeros",
                            (unsigned long long)e->pub.addr, d->format, d->target, lv + sk, ly);
                memset(tmp ? tmp : dst, 0, raw);
                source_complete = 0;
            }
        }
        if (held) {
            plat_crash_context(NULL);
            if (lease) mem_read_release();   // the part's reads of the storage are done
        }
        for (k = k0; k < k1 && !gdsw; k++) {   // the decodes, from the copies (gdsw: ar already names the blocks)
            uint32_t lv = rg[k].imageSubresource.mipLevel, ly = rg[k].imageSubresource.baseArrayLayer;
            uint32_t w = rg[k].imageExtent.width, h = rg[k].imageExtent.height, sl = rg[k].imageExtent.depth;
            uint32_t rb = (w + bw - 1) / bw * (uint32_t)bpb, rows = (h + bh - 1) / bh;
            uint8_t *dst = stg + rg[k].bufferOffset, *tmp = tmps[k - k0];
            if (agpu) {
                ar[k] = (VkAstcRegion){.src = rg[k].bufferOffset, .w = w, .h = h, .slices = sl, .level = lv, .layer = ly};
            } else if (astc) {
                uint64_t a0 = perf_begin();
                for (uint32_t z = 0; z < sl; z++)
                    astc_decode_ldr_mt(tmp + (size_t)z * rb * rows, w, h, e->f.astc_bw, e->f.astc_bh, e->f.astc_srgb,
                                       dst + (size_t)z * w * h * 4);
                perf_end(PERF_ASTC, a0);
                rg[k].bufferRowLength = w, rg[k].bufferImageHeight = h;
            } else if (rgb) {
                expand_rgb(d->format, tmp, dst, (size_t)w * h * sl);
                rg[k].bufferRowLength = w, rg[k].bufferImageHeight = h;
            } else {
                rg[k].bufferRowLength = rb / (uint32_t)bpb * (uint32_t)bw, rg[k].bufferImageHeight = rows * (uint32_t)bh;
            }
            free(tmp);
        }
        free(tmps);
        vk_texstat_time(VK_TS_COPY, c0);
        if (acheck) {
            raw_copy = malloc(size);
            memcpy(raw_copy, stg, size);
        }
        barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        if (agpu) {
            for (k = 0; k < n; k++) ar[k].src += soff;   // a range of the arena (astc_arena); 0 in a buffer of its own
            uint64_t a0 = perf_begin();
            // content with alpha for a BC1 image: a BC3 one first, or no decode for now (-1); opaque content at a BC3
            // image's first upload: a BC1 one (it stays BC3 when none can be made)
            int widen_failed = 0;
            if (bc1 && !opq) widen_failed = !astc_reformat(e, cb, 1);
            else if (try1 && opq) astc_reformat(e, cb, 2);
            // Identity was computed from the owned source snapshot before allocation. Upload consumes those same
            // bytes; no second guest read or late donor-to-destination image copy is needed.
            checked = widen_failed ? -1
                    : vk_astc_record(cb, sb, size, ar, (int)n, e->f.astc_bw, e->f.astc_bh, e->f.astc_srgb, e->f.astc_bc,
                                     e->pub.image, e->pub.aspect, rbuf);
            if (checked <= 0) material_ready = 0;
            perf_end(PERF_ASTC, a0);
            vk_texstat_time(VK_TS_ASTC, a0);
            if (checked <= 0) {
                log_limited(&n_undecoded, "ASTC texture %#llx (fmt %#x %ux%u) not decoded on the GPU: left as it was%s",
                            (unsigned long long)e->pub.addr, d->format, d->width, d->height,
                            checked < 0 ? " and tried again later (no memory for the decode)" : "");
                e->chash_ok = 0;   // the image does not hold the bytes hashed above: the next write uploads, equal or not
                no_mem = 1;
            }
        } else {
            for (k = k0; k < k1; k++) rg[k].bufferOffset += soff;
            vkCmdCopyBufferToImage(cb, sb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, k1 - k0, rg + k0);
            checked = 1;
        }
        barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
        vk_upload_end();
    }
    if (parts > 1)
        log_limited(&n_split, "texture %#llx fmt %#x %ux%u, %u levels, %u layers: %.1f MiB staged in %d parts",
                    (unsigned long long)e->pub.addr, d->format, d->width, d->height, levels, layers, total / 1048576.0,
                    parts);
    if (acheck) {   // waits for the GPU
        vk_upload_flush(1);
        if (checked > 0) {
            vmaInvalidateAllocation(vk_ctx()->vma, ralloc, 0, VK_WHOLE_SIZE);
            astc_check(e, raw_copy, ar, (int)n, rmap);
        }
        resource_core_vma_destroy_buffer(vk_ctx()->vma, rbuf, ralloc);
    }
    free(raw_copy);
    free(ar);
    free(rg);
    if (checked > 0 && can_retain && protection && e->f.astc_bc != 2) {
        e->upload_mapping = mapping;
        e->upload_protection = protection;
    }
    if (partial && checked > 0) {
        ru_partial++;
        ru_regions_saved += all_regions - n;
        ru_staging_saved += full_bytes - src_bytes;
    }
    uint64_t dt = kern_now_ns() - u0;
    if (e->uploaded) {
        n_reuploads++, perf_count(PERF_CNT_TEX_REUP);
        n_split_refill += e->sfill != 0;
        ru_n++, ru_bytes += src_bytes, ru_ns += dt;
        if (e->wt_n) {
            ru_wt_n++, ru_wt_bytes += src_bytes, ru_wt_ns += dt;
            if (rt_trace & RT_TRACE_PERF)
                rt_log("perf: frame %llu: re-upload after %u WriteTexels: texture %#llx fmt %#x %ux%u, %.1f KiB, %.3f ms",
                       (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), e->wt_n,
                       (unsigned long long)e->pub.addr, d->format, d->width, d->height, src_bytes / 1024.0, dt / 1e6);
        }
    } else {
        n_uploads++, perf_count(PERF_CNT_TEX_UP);
    }
    flight_ev(e, e->uploaded ? FLIGHT_TEX_REUP : FLIGHT_TEX_UP, e->wt_n, (uint32_t)(dt / 1000));
    e->wt_n = 0;
    e->uploaded = 1;
    e->n_up++;

    // The decode had no memory (vk_astc_record: its scratch buffer failed while the video memory was used up), so the
    // image does not hold this content: a new image holds nothing, an older one what it held before. Counted as
    // uploaded, it stayed that way until the game next wrote the storage, which for most textures is never. It counts
    // as not uploaded instead, and make_fresh and make_fresh_snap upload it again UP_RETRY_FRAMES frames on, when
    // the evictions under memory pressure have had time to make room; again and again until one succeeds.
    if (no_mem) {
        e->uploaded = 0;
        e->up_retry = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) + UP_RETRY_FRAMES;
        __atomic_add_fetch(&n_up_retry, 1, __ATOMIC_RELAXED);
    } else {
        e->up_retry = 0;
    }
    if (e->uploaded && !no_mem && source_complete) {
        source_commit(e, &cutoff, 0);
        if (material_ready) content_image_publish(e, material_digest, t->L.size);
    }
    content_source_discard(e);
    perf_end(PERF_TEX, p0);
    vk_texstat_time(VK_TS_UPLOAD, u0);
    vk_texstat_add(VK_TS_UPLOAD, 0, src_bytes);
}

static void content_upload_reconstructed(Tex *e) {
    upload(e, NULL, 0, NULL);
}

static uint32_t content_recovery_domains(const Tex *e) {
    uint32_t domains = (1u << RC_BUDGET_RAM) | (1u << RC_BUDGET_COMMIT);
    const VkMemoryRequirements *requirements = nvn_hm_get(&img_reqs, &e->ik);
    const VkPhysicalDeviceMemoryProperties *memory = &vk_ctx()->mem_props;
    for (uint32_t i = 0; i < memory->memoryTypeCount; i++)
        if (!requirements || (requirements->memoryTypeBits & (1u << i))) {
            uint32_t heap = memory->memoryTypes[i].heapIndex;
            if (heap < RC_BUDGET_GPU_HEAPS) domains |= 1u << (RC_BUDGET_GPU_FIRST + heap);
        }
    return domains;
}

typedef struct {
    VkBufferImageCopy *regions;
    uint8_t *scratch;
    TextureMaterial *material;
    MaterialSource *provider;
    RcBudgetTicket ticket;
    RcAdmissionVector retry_peak;
    uint32_t count;
    VkDeviceSize bytes;
    size_t workspace;
} TextureRecoveryCopy;

// The first prepared upload consumes one ordinary CPU-copy span. Other recipes keep their current drawable
// image until the corresponding conversion and segmented staging producers have an admitted transaction.
static int recovery_copy_layout(const Tex *e, TextureRecoveryCopy *copy) {
    const nvn_texdesc *d = &e->t.d;
    int bw, bh;
    int bpb = nvn_fmt_bpb(d->format, &bw, &bh);
    if (!bpb || e->f.astc_bw || e->pub.skip || e->pub.type != VK_IMAGE_TYPE_2D) return 0;
    uint32_t levels = e->pub.levels, layers = e->pub.layers;
    if (nvn_tex_is_linear(d)) levels = layers = 1;
    if (!levels || !layers || layers > UINT32_MAX / levels) return 0;
    copy->count = levels * layers;
    VkDeviceSize end = 0;
    size_t scratch = 0;
    uint32_t k = 0;
    for (uint32_t lv = 0; lv < levels; lv++) {
        uint32_t w = mip(d->width, lv), h = mip(d->height, lv);
        uint64_t columns = ((uint64_t)w + bw - 1) / bw, rows = ((uint64_t)h + bh - 1) / bh;
        uint64_t row_bytes = columns * bpb;
        if (!row_bytes || rows > UPLOAD_PART / row_bytes) return 0;
        uint64_t raw = row_bytes * rows;
        uint64_t output = e->f.expand_rgb ? raw / 3 * 4 : raw;
        if (output > UPLOAD_PART - end) return 0;
        if (e->f.expand_rgb && raw > scratch) scratch = (size_t)raw;
        for (uint32_t ly = 0; ly < layers; ly++) {
            if (output > UPLOAD_PART - end) return 0;
            if (copy->regions) copy->regions[k] = (VkBufferImageCopy){.bufferOffset = end,
                .bufferRowLength = (uint32_t)(columns * bw), .bufferImageHeight = (uint32_t)(rows * bh),
                .imageSubresource = {e->pub.aspect, lv, ly, 1}, .imageExtent = {w, h, 1}};
            end += (output + 15) & ~15ull;
            k++;
        }
    }
    if (!end || end > UPLOAD_PART || copy->count > (SIZE_MAX - scratch) / sizeof *copy->regions) return 0;
    copy->bytes = end;
    copy->workspace = copy->count * sizeof *copy->regions + scratch;
    return 1;
}

static int recovery_copy_fill(const Tex *e, const TextureRecoveryCopy *copy, uint8_t *stage) {
    int bw, bh;
    const nvn_texdesc *d = &e->t.d;
    int bpb = nvn_fmt_bpb(d->format, &bw, &bh);
    for (uint32_t i = 0; i < copy->count; i++) {
        const VkBufferImageCopy *r = &copy->regions[i];
        uint32_t row = r->bufferRowLength / (uint32_t)bw * (uint32_t)bpb;
        uint8_t *dest = stage + r->bufferOffset;
        if (nvn_deswizzle(d, r->imageSubresource.mipLevel, r->imageSubresource.baseArrayLayer,
                          e->source_copy, e->f.expand_rgb ? copy->scratch : dest, row)) return 0;
        if (e->f.expand_rgb) expand_rgb(d->format, copy->scratch, dest, (size_t)r->imageExtent.width * r->imageExtent.height);
    }
    return 1;
}

static int content_recover_prepare(Tex *e, TextureRecoveryCopy *copy, VkPreparedStaging *stage,
                                   VkImage *image, VmaAllocation *allocation) {
    const ImgKey *k = &e->ik;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = k->flags,
        .imageType = (VkImageType)k->type, .format = (VkFormat)k->format, .extent = {k->w, k->h, k->d},
        .mipLevels = k->levels, .arrayLayers = k->layers, .samples = (VkSampleCountFlagBits)k->samples,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = k->usage, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VmaAllocationCreateInfo placement;
    RcAdmissionVector peak, staging;
    if (resource_core_vma_image_peak(&request, &ci, &ai, &placement, &peak) != VK_SUCCESS ||
        vk_staging_prepare_plan(copy->bytes, stage, &staging) != VK_SUCCESS) return 0;
    RcAdmissionVector work = {{0}};
    work.amount[RC_BUDGET_RAM] = work.amount[RC_BUDGET_COMMIT] = copy->workspace + sizeof *copy->provider +
        sizeof(TextureMaterial) + sizeof(TextureMaterialInstance);
    for (uint32_t d = 0; d < RC_ADMISSION_MAX_DOMAINS; d++) {
        if (staging.amount[d] > UINT64_MAX - peak.amount[d]) return 0;
        peak.amount[d] += staging.amount[d];
        if (work.amount[d] > UINT64_MAX - peak.amount[d]) return 0;
        peak.amount[d] += work.amount[d];
    }
    copy->retry_peak = peak;
    // A refused optional promotion discards its temporary source. A later promotion must cover that new capture too.
    for (uint32_t d = RC_BUDGET_RAM; d <= RC_BUDGET_COMMIT; d++) {
        if (e->source_copy_size > UINT64_MAX - copy->retry_peak.amount[d]) return 0;
        copy->retry_peak.amount[d] += e->source_copy_size;
    }
    if (resource_core_budget_reserve(RC_BUDGET_TEXTURE, 0, &peak, &copy->ticket) != RC_ADMISSION_OK) return 0;
    request.peak_ticket = &copy->ticket;
    VkCtx *c = vk_ctx();
    copy->regions = malloc(copy->workspace);
    copy->provider = malloc(sizeof *copy->provider);
    copy->material = malloc(sizeof *copy->material);
    if (!copy->regions || !copy->provider || !copy->material) return 0;
    copy->scratch = (uint8_t *)(copy->regions + copy->count);
    return recovery_copy_layout(e, copy) && vk_staging_prepare_allocate(stage, &copy->ticket, 0) == VK_SUCCESS &&
        recovery_copy_fill(e, copy, stage->map) &&
        resource_core_vma_create_image(&request, c->vma, &ci, &placement, image, allocation, NULL, NULL) == VK_SUCCESS;
}

static void content_recover_finish(TextureRecoveryCopy *copy, VkPreparedStaging *stage) {
    free(copy->regions);
    free(copy->provider);
    vk_staging_prepare_cancel(stage);
    if (copy->ticket.token.ledger && resource_core_budget_cancel(&copy->ticket) != RC_ADMISSION_OK)
        rt_fatal("vk: material recovery lost its preparation reservation");
}

static VkImageCreateInfo write_target_image_info(const VkTextureWriteTarget *);
static VkResult write_target_create(VkTextureWriteTarget *, const VkImageCreateInfo *, const VmaAllocationCreateInfo *,
                                    const RcVmaRequest *, RcAdmissionStatus *);
static void write_target_release_allocation(VkTextureWriteTarget *);
static VkTextureRestore *write_target_seed(const VkTextureWriteTarget *);
static void write_target_seed_recorded(VkTextureWriteTarget *);
static VkImage write_target_allocation(const VkTextureWriteTarget *);

struct VkTextureRestore {
    TextureMaterial *material;
    MaterialSource *source;
    TextureMaterialUse use;
    VkTextureWriteTarget *write_target;
    VkTexImage picture;
    TextureRecoveryCopy copy;
    VkPreparedStaging stage;
    VkImage image;
    VmaAllocation allocation;
    VkDeviceSize staging_bytes, seed_offset;
    RcAdmissionVector cached_stage_peak, cached_stage_reuse;
    int staging_missing, cached_stage_can_reuse;
    uint64_t sample_registration;
    int sample_native;
    RcRegistryPosition sample_read;
    TextureSourceStamp sample_stamp;
    int sample_logical;
};
static uint64_t ordered_restorations;

int vk_texture_restore_probe_evict(const tex_t *t) {
    lock();
    TexKey key;
    make_key(t, &key);
    Tex *e = nvn_hm_get(&by_key, &key);
    int evicted = e && e->t.serial == t->serial && e->source_canonical && e->material && e->material->provider &&
        content_residency_reclaimable(e->material, 1) && content_detach_residency(e->material);
    unlock();
    return evicted;
}

uint64_t vk_texture_restore_probe_count(void) {
    lock();
    uint64_t count = ordered_restorations;
    unlock();
    return count;
}

static Tex restore_recipe(const MaterialSource *source, const ImgKey *key) {
    return (Tex){.t = source->recipe, .pub = source->representation, .f = source->format, .ik = *key,
                 .source_copy = source->bytes};
}

static int restore_plan_locked(Tex *e, uint64_t serial, TextureRecoveryCopy *copy, TextureSourceStamp *stamp) {
    TextureMaterial *m = e ? e->material : NULL;
    MaterialSource *p = m ? m->provider : NULL;
    if (!p || !m->ready || m->retired || m->resident.image || !rc_input_exact(&m->input) || e->pub.image ||
        e->released || e->t.serial != serial || !e->source_canonical || !content_image_eligible(e)) return 0;
    Tex recipe = restore_recipe(p, &m->key);
    TextureSourceObservation observation;
    *copy = (TextureRecoveryCopy){0};
    if (!recovery_copy_layout(&recipe, copy) || source_observe(e, &e->source_stamp, &observation) != TEX_SOURCE_CLEAN)
        return 0;
    *stamp = observation.stamp;
    return 1;
}

static VkTextureRestore *restore_take_plan_locked(Tex *e, const TextureRecoveryCopy *copy, const TextureSourceStamp *stamp) {
    TextureMaterial *m = e->material;
    MaterialSource *p = m->provider;
    VkTextureRestore *restore = calloc(1, sizeof *restore);
    if (!restore || p->restore_refs == UINT32_MAX) rt_fatal("vk: texture restoration receipt capacity exhausted");
    texture_material_acquire(m, 0);
    p->restore_refs++;
    restore->source = p;
    restore->material = m;
    restore->copy = *copy;
    restore->picture = p->representation;
    restore->picture.addr = (uintptr_t)e->t.mem;
    restore->sample_stamp = *stamp;
    return restore;
}

static VkTextureRestore *restore_capture_locked(Tex *e, uint64_t serial) {
    TextureRecoveryCopy copy;
    TextureSourceStamp stamp;
    return restore_plan_locked(e, serial, &copy, &stamp) ? restore_take_plan_locked(e, &copy, &stamp) : NULL;
}

VkTextureRestore *vk_texture_restore_capture(const tex_t *t, VkTexImage *shape) {
    if (!t || !t->mem) return NULL;
    lock();
    TexKey key;
    make_key(t, &key);
    VkTextureRestore *restore = restore_capture_locked(nvn_hm_get(&by_key, &key), t->serial);
    if (restore) *shape = restore->picture;
    unlock();
    return restore;
}

void vk_texture_restore_pair_write_target(VkTextureRestore *restore, VkTextureWriteTarget *target) {
    if (restore->write_target || !vk_texture_write_target_needs_allocation(target))
        rt_fatal("vk: paired texture restore requires a fresh private destination");
    restore->write_target = target;
}

static int restore_peak_add(RcAdmissionVector *total, const RcAdmissionVector *add) {
    for (uint32_t i = 0; i < RC_ADMISSION_MAX_DOMAINS; ++i) {
        if (add->amount[i] > UINT64_MAX - total->amount[i]) return 0;
        total->amount[i] += add->amount[i];
    }
    return 1;
}

static VkResult restore_copy_workspace(VkTextureRestore *restore) {
    TextureRecoveryCopy *copy = &restore->copy;
    copy->regions = malloc(copy->workspace);
    if (!copy->regions) return VK_ERROR_OUT_OF_HOST_MEMORY;
    copy->scratch = (uint8_t *)(copy->regions + copy->count);
    Tex recipe = restore_recipe(restore->source, &restore->material->key);
    return recovery_copy_layout(&recipe, copy) ? VK_SUCCESS : VK_ERROR_FORMAT_NOT_SUPPORTED;
}

static int restore_fill_stage(const VkTextureRestore *restore, uint8_t *map) {
    Tex recipe = restore_recipe(restore->source, &restore->material->key);
    return recovery_copy_fill(&recipe, &restore->copy, map);
}

static void restore_attempt_cancel(VkTextureRestore *restore) {
    if (restore->image) resource_core_vma_destroy_image(vk_ctx()->vma, restore->image, restore->allocation);
    restore->image = VK_NULL_HANDLE;
    restore->allocation = NULL;
    free(restore->copy.regions);
    restore->copy.regions = NULL;
    restore->copy.scratch = NULL;
    vk_staging_prepare_cancel(&restore->stage);
    if (restore->copy.ticket.token.ledger && resource_core_budget_cancel(&restore->copy.ticket) != RC_ADMISSION_OK)
        rt_fatal("vk: exact texture restore lost its capacity reservation");
}

VkResult vk_texture_restore_prepare(VkTextureRestore *restore, RcVmaDependency *dependency) {
    *dependency = (RcVmaDependency){0};
    restore->staging_missing = 0;
    lock();
    int resident = restore->material->resident.image != VK_NULL_HANDLE;
    if (resident && !restore->use.instance && texture_material_use_begin(restore->material, &restore->use) != RC_LIFETIME_OK)
        rt_fatal("vk: exact texture restore could not retain another producer's native image");
    unlock();
    VkTextureWriteTarget *target = restore->write_target;
    VkTextureRestore *seed = target ? write_target_seed(target) : NULL;
    int needs_source = !restore->use.instance;
    if (!needs_source && !seed) return target ? vk_texture_write_target_allocate(target, dependency) : VK_SUCCESS;
    const ImgKey *key = &restore->material->key;
    VkImageCreateInfo image_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = key->flags,
        .imageType = (VkImageType)key->type, .format = (VkFormat)key->format, .extent = {key->w,key->h,key->d},
        .mipLevels = key->levels, .arrayLayers = key->layers, .samples = (VkSampleCountFlagBits)key->samples,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = key->usage, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = 1, .dependency = dependency};
    VmaAllocationCreateInfo settings = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE}, placement;
    RcAdmissionVector image_peak = {{0}}, stage_peak;
    VkResult result;
    if (needs_source) {
        result = resource_core_vma_image_peak(&request, &image_info, &settings, &placement, &image_peak);
        if (result != VK_SUCCESS) return result;
    }
    VkImageCreateInfo target_info;
    VmaAllocationCreateInfo target_placement;
    if (target) {
        target_info = write_target_image_info(target);
        RcVmaRequest companion = request;
        RcVmaDependency target_dependency;
        if (needs_source) companion.dependency = &target_dependency;
        RcAdmissionVector target_peak;
        result = resource_core_vma_image_peak(&companion, &target_info, &settings, &target_placement, &target_peak);
        if (result != VK_SUCCESS) return result;
        if (!restore_peak_add(&image_peak, &target_peak)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        if (needs_source)
            dependency->can_reuse = dependency->can_reuse && target_dependency.can_reuse &&
                                    restore_peak_add(&dependency->reuse, &target_dependency.reuse);
    }
    resource_core_budget_readiness(1, &dependency->before);
    TextureRecoveryCopy *copy = &restore->copy;
    // Each recipe has aligned copy offsets. Pack both retained payloads in one staging acquisition.
    restore->seed_offset = needs_source ? copy->bytes : 0;
    restore->staging_bytes = restore->seed_offset + (seed ? seed->copy.bytes : 0);
    result = vk_staging_prepare_plan(restore->staging_bytes, &restore->stage, &stage_peak);
    if (result != VK_SUCCESS) return result == VK_NOT_READY ? VK_ERROR_INITIALIZATION_FAILED : result;
    restore->staging_missing = !restore->stage.buffer;

    RcAdmissionVector work = {{0}};
    if (needs_source) work.amount[RC_BUDGET_RAM] = copy->workspace + sizeof(TextureMaterialInstance);
    if (seed) work.amount[RC_BUDGET_RAM] += seed->copy.workspace;
    work.amount[RC_BUDGET_COMMIT] = work.amount[RC_BUDGET_RAM];
    restore->cached_stage_reuse = dependency->reuse;
    restore->cached_stage_can_reuse = dependency->can_reuse && restore_peak_add(&restore->cached_stage_reuse, &work);
    dependency->reuse = restore->cached_stage_reuse;
    dependency->can_reuse = restore->cached_stage_can_reuse && restore_peak_add(&dependency->reuse, &stage_peak);
    restore->cached_stage_peak = image_peak;
    if (!restore_peak_add(&restore->cached_stage_peak, &work)) {
        result = VK_ERROR_OUT_OF_HOST_MEMORY;
        goto failed;
    }
    dependency->peak = restore->cached_stage_peak;
    if (!restore_peak_add(&dependency->peak, &stage_peak)) {
        result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        goto failed;
    }
    dependency->selected = 1;
    int reuse_only = 0;
    RcAdmissionStatus admitted = resource_core_budget_reserve(RC_BUDGET_TEXTURE, 1, &dependency->peak, &copy->ticket);
    if (admitted == RC_ADMISSION_REFUSED && dependency->can_reuse) {
        admitted = resource_core_budget_reserve(RC_BUDGET_TEXTURE, 1, &dependency->reuse, &copy->ticket);
        if (admitted == RC_ADMISSION_OK) {
            reuse_only = 1;
            if (needs_source) placement.flags |= VMA_ALLOCATION_CREATE_NEVER_ALLOCATE_BIT;
            if (target) target_placement.flags |= VMA_ALLOCATION_CREATE_NEVER_ALLOCATE_BIT;
        } else dependency->reuse_unattempted = 1;
    }
    if (admitted != RC_ADMISSION_OK) {
        result = admitted == RC_ADMISSION_REFUSED || admitted == RC_ADMISSION_NO_RECORDS ?
            VK_NOT_READY : VK_ERROR_INITIALIZATION_FAILED;
        goto failed;
    }
    if (needs_source && (result = restore_copy_workspace(restore)) != VK_SUCCESS) goto failed;
    if (seed && (result = restore_copy_workspace(seed)) != VK_SUCCESS) goto failed;
    // Try the default-pool images before making staging. A failed image must not mistake rollback of a
    // staging allocation made by this same attempt for a newer compatible native giveback.
    RcVmaDependency native = {0};
    RcAdmissionStatus allocation_status = RC_ADMISSION_OK;
    request.peak_ticket = &copy->ticket;
    request.dependency = &native;
    if (needs_source)
        result = resource_core_vma_create_image(&request, vk_ctx()->vma, &image_info, &placement,
                                                &restore->image, &restore->allocation, NULL, target ? &allocation_status : NULL);
    else result = VK_SUCCESS;
    if (target && result == VK_SUCCESS)
        result = write_target_create(target, &target_info, &target_placement, &request, &allocation_status);
    if (result != VK_SUCCESS && native.selected) {
        dependency->owner_full = native.owner_full;
        dependency->memory_type = native.memory_type;
        dependency->released = native.released;
        if (target) {
            if (native.owner_full) {
                dependency->owner_full = needs_source ? 2 : 1;
                restore->staging_missing = 0;
            }
        } else {
            dependency->reuse = native.reuse;
            dependency->can_reuse = native.can_reuse && restore_peak_add(&dependency->reuse, &work) &&
                restore_peak_add(&dependency->reuse, &stage_peak);
        }
    }
    if (result != VK_SUCCESS) {
        // The full incremental peak is still unavailable. A non-growing miss proves no compatible slot
        // was available for this request; a genuinely new compatible release or growth grant can retry it.
        if (target && allocation_status == RC_ADMISSION_NO_RECORDS && !native.owner_full) {
            // The ledger could not partition the compound ticket. Canceling it alone is not evidence to retry.
            dependency->selected = 0;
            result = VK_ERROR_TOO_MANY_OBJECTS;
        } else if (reuse_only && result == VK_ERROR_OUT_OF_DEVICE_MEMORY) result = VK_NOT_READY;
        goto failed;
    }
    result = vk_staging_prepare_allocate(&restore->stage, &copy->ticket, 1);
    if (result != VK_SUCCESS) {
        // Releasing our own image during rollback is not new evidence about the stage that failed.
        dependency->can_reuse = 0;
        goto failed;
    }
    if ((!needs_source || restore_fill_stage(restore, restore->stage.map)) &&
        (!seed || restore_fill_stage(seed, restore->stage.map + restore->seed_offset))) return VK_SUCCESS;
    result = VK_ERROR_FORMAT_NOT_SUPPORTED;
failed:
    if (seed) restore_attempt_cancel(seed);
    if (target) {
        int rolled_back_image = restore->image || write_target_allocation(target);
        write_target_release_allocation(target);
        restore_attempt_cancel(restore);
        if (rolled_back_image && dependency->selected) {
            // Our own failed attempt just returned capacity. Start looking for progress after that return.
            resource_core_vma_dependency_rebase(dependency, 1);
        }
    } else restore_attempt_cancel(restore);
    return result;
}

int vk_texture_restore_spare_ready(void *arg) {
    VkTextureRestore *restore = arg;
    lock();
    int has_residency = restore->material->resident.image != VK_NULL_HANDLE;
    unlock();
    if (has_residency && !restore->use.instance) return 1;
    if (!restore->staging_missing || !vk_staging_prepare_available(restore->staging_bytes)) return 0;
    RcBudgetReadiness now;
    resource_core_budget_readiness(1, &now);
    return resource_core_budget_peak_ready(&restore->cached_stage_peak, &now) ||
           (restore->cached_stage_can_reuse && resource_core_budget_peak_ready(&restore->cached_stage_reuse, &now));
}

uint64_t vk_texture_restore_upload_supplier(const VkTextureRestore *restore, uint64_t after) {
    return restore->staging_missing ? vk_staging_prepare_supplier(restore->staging_bytes, after) : 0;
}

static void restore_record_copy(const VkTextureRestore *restore, VkImage image, VkCommandBuffer command,
                                VkBuffer staging, VkDeviceSize offset) {
    Tex recipe = restore_recipe(restore->source, &restore->material->key);
    recipe.pub.image = image;
    init_image(&recipe, command);
    barrier(command, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    TextureRecoveryCopy copy = restore->copy;
    for (uint32_t i = 0; i < copy.count; i++) copy.regions[i].bufferOffset += offset;
    vkCmdCopyBufferToImage(command, staging, image, VK_IMAGE_LAYOUT_GENERAL, copy.count, copy.regions);
    barrier(command, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
}

const VkTexImage *vk_texture_restore_publish(VkTextureRestore *restore) {
    lock();
    TextureMaterial *m = restore->material;
    VkTextureWriteTarget *target = restore->write_target;
    VkTextureRestore *seed = target ? write_target_seed(target) : NULL;
    int install = !restore->use.instance && !m->resident.image;
    if (install) {
        VmaAllocationInfo allocation;
        vmaGetAllocationInfo(vk_ctx()->vma, restore->allocation, &allocation);
        if (!texture_material_install_residency(m, restore->image, restore->allocation, allocation.size).image) {
            unlock();
            return NULL;
        }
    }
    uint64_t upload = 0;
    if (install || seed) {
        VkCommandBuffer command = vk_upload_begin();
        upload = vk_upload_recording_sequence(command);
        VkBuffer staging = vk_staging_prepare_record(command, &restore->stage);
        if (install) restore_record_copy(restore, restore->image, command, staging, 0);
        if (seed) {
            restore_record_copy(seed, write_target_allocation(target), command, staging, restore->seed_offset);
            write_target_seed_recorded(target);
            restore_attempt_cancel(seed);
        }
        vk_upload_end();
    }
    if (install) {
        texture_material_set_upload(m, upload);
        content_use_image_add(m->resident.instance);
        restore->image = VK_NULL_HANDLE;
        restore->allocation = NULL;
        material_stats.restored++;
        material_stats.restored_bytes += restore->source->size;
        ordered_restorations++;
    }
    if (!restore->use.instance && texture_material_use_begin(m, &restore->use) != RC_LIFETIME_OK)
        rt_fatal("vk: exact texture restore could not retain its native image");
    restore->picture.image = restore->use.instance->value.image;
    texture_material_note_use(m, vk_exec_recording_fence(), submit_epoch);
    unlock();
    restore_attempt_cancel(restore);
    return &restore->picture;
}

void vk_texture_restore_use(const VkTextureRestore *restore) {
    lock();
    TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(), 1);
    if (!batch || !restore->use.instance) rt_fatal("vk: restored texture used outside its recording");
    texture_use_insert(&batch->head, batch->buckets, restore->use.instance, NULL);
    unlock();
}

void vk_texture_restore_cancel(VkTextureRestore *restore) {
    if (!restore) return;
    restore_attempt_cancel(restore);
    lock();
    TextureMaterialInstance *instance = restore->use.instance;
    if (instance) {
        texture_material_require(texture_material_use_cancel(&restore->use));
        content_defer_instance(instance);
    }
    TextureMaterial *m = restore->material;
    assert(restore->source->restore_refs);
    restore->source->restore_refs--;
    int retire = texture_material_release(m, 0);
    if (!m->refs && !m->resident.image && m->cached) content_unpin(m->index_slot - 1, 0);
    else if (retire) content_retire(m);
    unlock();
    free(restore);
}

// Promote only after a private image, staging span and converted bytes exist. Neither a pressure refusal
// nor a conversion failure can take a drawable compatibility image away or enter required upload staging.
static void content_recover(Tex *e, const TextureSourceObservation *observed) {
    (void)observed;
    assert(!e->material && !e->source_copy && e->uploaded);
    TextureRecoveryCopy copy = {0};
    if (!recovery_copy_layout(e, &copy)) { e->source_retry_domains = 0; return; }
    RcBudgetAvailability before;
    resource_core_budget_availability(&before);
    TextureSourceStamp prior_stamp = e->source_stamp;
    uint8_t prior_digest[32];
    memcpy(prior_digest, e->source_digest, sizeof prior_digest);
    uint8_t prior_digest_valid = e->source_digest_valid;
    material_recovery.starts++;
    material_recovery.bytes += e->t.L.size;
    if (content_early_prepare_policy(e, MATERIAL_PREPARE_OPTIONAL)) { e->source_retry_domains = 0; return; }
    if (!e->source_copy) return;
    VkPreparedStaging stage = {0};
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = NULL;
    int planned = content_recover_prepare(e, &copy, &stage, &image, &allocation);
    VmaAllocationInfo own;
    if (planned) vmaGetAllocationInfo(vk_ctx()->vma, allocation, &own);
    if (!planned || !texture_material_init(copy.material, &material_ledger, image, allocation, &e->ik, own.size, 1)) {
        if (image) resource_core_vma_destroy_image(vk_ctx()->vma, image, allocation);
        free(copy.material);
        content_recover_finish(&copy, &stage);
        content_source_discard(e);
        e->source_stamp = prior_stamp;
        memcpy(e->source_digest, prior_digest, sizeof prior_digest);
        e->source_digest_valid = prior_digest_valid;
        if (copy.retry_peak.amount[RC_BUDGET_RAM]) content_recovery_wait_peak(e, &copy.retry_peak, &before);
        else content_recovery_wait(e, content_recovery_domains(e) | (1u << RC_BUDGET_STAGING));
        return;
    }
    VkImage prior_image = e->pub.image;
    VmaAllocation prior_allocation = e->alloc;
    uint64_t prior_bytes = e->bytes;
    uint64_t prior_retry = e->up_retry;
    uint8_t prior_reused = e->reused, prior_reusable = e->reusable;
    e->pub.image = image; e->alloc = allocation; e->bytes = own.size;
    e->uploaded = e->reused = e->reusable = 0;
    e->up_retry = 0;
    VkCommandBuffer cb = vk_upload_begin();
    VkBuffer buffer = vk_staging_prepare_record(cb, &stage);
    init_image(e, cb);
    tex_image_prepare(e, e->t.L.size);
    barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    vkCmdCopyBufferToImage(cb, buffer, image, VK_IMAGE_LAYOUT_GENERAL, copy.count, copy.regions);
    barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
    vk_upload_end();
    e->uploaded = 1;
    source_commit(e, &e->source_copy_stamp, 0);
    if (e->source_digest_valid) {
        uint8_t digest[32];
        memcpy(digest, e->source_digest, sizeof digest);
        content_image_publish_prepared(e, digest, e->t.L.size, &copy.material, &copy.provider);
    }
    content_recover_finish(&copy, &stage);
    content_source_discard(e);
    if (e->uploaded && !e->up_retry && e->material && e->material->provider) {
        e->pub.image = prior_image;
        image_owner_replaced(e, image);
        e->pub.image = image;
        vk_exec_image_gone(prior_image);
        vk_defer_image(prior_image, prior_allocation);
        tex_gen_bump(e->key.addr);
        e->source_retry_domains = 0;
        return;
    }
    assert(copy.material && !e->material);
    if (!texture_material_release(copy.material, 1)) rt_fatal("vk: unpublished material retained an unexpected owner");
    content_retire(copy.material);
    e->pub.image = prior_image; e->alloc = prior_allocation; e->bytes = prior_bytes;
    e->reused = prior_reused; e->reusable = prior_reusable; e->up_retry = prior_retry;
    e->source_stamp = prior_stamp;
    memcpy(e->source_digest, prior_digest, sizeof prior_digest);
    e->source_digest_valid = prior_digest_valid;
    content_recovery_wait_peak(e, &copy.retry_peak, &before);
}

// Residency is optional for a logical material. Current uses establish current source contents before selecting a
// representation; released descriptors reconstruct their exact provider and never read guest storage again.
static int content_require_resident(Tex *e) {
    if (e->pub.image || !e->material) return e->pub.image != VK_NULL_HANDLE;
    TextureMaterial *m = e->material;
    if (e->released) {
        if (m->resident.image) {
            image_owner_replaced(e, m->resident.image);
            e->pub.image = m->resident.image;
            e->uploaded = 1; e->up_retry = 0; e->material_prepared = 1;
            texture_material_note_use(m, vk_exec_recording_fence(), submit_epoch);
            tex_gen_bump(e->key.addr);
            return 1;
        }
        return content_restore(e, m, NULL);
    }
    if (up_wait(e)) { tex_deferred = 1; return 0; }
    if (vk_exec_turn_due()) { tex_deferred = 1; return 0; }
    if (content_early_prepare(e)) return e->pub.image != VK_NULL_HANDLE;
    if (tex_deferred) return 0;
    if (e->source_canonical && !e->source_copy) { e->source_blocked=1; return 0; }
    // A changed current source needs a private representation. Preserve the new candidate's digest across the
    // association detach so upload can publish the captured version after conversion succeeds.
    uint8_t captured = e->source_digest_valid;
    if (!content_write_begin(e, 0)) return 0;
    if (e->source_copy) e->source_digest_valid = captured;
    return e->pub.image != VK_NULL_HANDLE;
}

// Whether e's storage fills no 4 KiB page of its own, so the write tracking can only see writes to pages it shares.
static int fills_no_page(const Tex *e) {
    return ((e->pub.addr + e->t.L.size) & ~0xfffull) <= ((e->pub.addr + 0xfff) & ~0xfffull);
}

// A texture that fills no page keeps a copy of its storage bytes from when a GPU write to it was recorded
// (vk_texture_gpu_written), up to SNAP_MAX bytes; wb_exact (NX2NAVI_WB_EXACT, default on) enables it.
enum { SNAP_MAX = 4096 };
static int wb_exact = -1;
static volatile int32_t n_kept;

// vk_mem_changed over the pages wholly inside e's storage (all of its pages when it fills none): a neighbour that shares
// the first or last page does not count as a write to e. A texture that fills no page shares all of its pages, so
// there a page write counts only when e's own bytes differ from the copy taken at the GPU write. NX2navi's Purah Pad
// camera renders the ID, screen rect and depth of what is under the reticle into 4x4 targets of 512 bytes, two
// slots used in turn, and the CPU reads them a frame later. One slot's rect target shares its page with data the CPU
// writes every frame: without the copy its renders were never written back, the game read a zero rect every other
// frame and the target's name label blinked. NX2NAVI_WB_EXACT=0 restores the page-only decision.
static int storage_rewritten(const Tex *e, uint32_t since, uint32_t *now) {
    uint64_t lo = (e->pub.addr + 0xfff) & ~0xfffull, hi = (e->pub.addr + e->t.L.size) & ~0xfffull;
    if (hi <= lo) lo = e->pub.addr, hi = e->pub.addr + e->t.L.size;
    int ch = vk_mem_changed(lo, hi - lo, since, now);
    if (ch != 1 || !since || !e->snap || memcmp(e->snap, (const void *)(uintptr_t)e->pub.addr, e->t.L.size)) return ch == 1;
    log_limited(&n_kept, "write-back of %#llx kept: fmt %#x %ux%u, %llu bytes; a neighbour wrote its page",
                (unsigned long long)e->pub.addr, e->t.d.format, e->t.d.width, e->t.d.height,
                (unsigned long long)e->t.L.size);
    return 0;
}

// The pages of an uploaded texture show a write (or are not tracked): whether its own bytes are still those it was
// uploaded with (upload, content_hash). WriteTexels since the upload always counts as a change.
static int same_content(const Tex *e) {
    static int on = -1;   // NX2NAVI_TEX_SAME=0: every write to the pages uploads again (diagnosis)
    if (on < 0) { const char *v = cfg_get("NX2NAVI_TEX_SAME"); on = !(v && !strcmp(v, "0")); }
    if (!on || !e->chash_ok || e->wt_n || e->t.L.size > CHASH_MAX) return 0;
    if (!mem_read_hold(e->pub.addr, e->t.L.size)) return 0;   // unmapped since: not the same; the upload deals with it
    uint64_t h = content_hash((const void *)(uintptr_t)e->pub.addr, e->t.L.size);
    mem_read_release();
    if (h != e->chash) return 0;
    ru_same_n++, ru_same_bytes += e->t.L.size;
    return 1;
}

// A mirrored texture is uploaded on first use and again when its storage pages carry a newer write generation. So is
// one split fill fills (from_storage), while it is not released: the game may be unmapping a released one's storage,
// and nothing keeps a slot from resolving to it as the stale rule does for a CPU-written one (slot_resolve).
static int make_fresh_source(Tex *e) {
    if (!source_spans_init(e)) return 0;
    if (!e->uploaded && up_wait(e)) return 1;
    TextureSourceObservation observed;
    int changed = source_observe(e, e->uploaded ? &e->source_stamp : NULL, &observed);
    // UNKNOWN can mean untracked CPU bytes; foreign/pending GPU authority is a different route. Keep it out of
    // this CPU-owned lifecycle and let the existing ordered mixed-resource renderer resolve it. No immutable
    // material/source certificate may be published from that compatibility preparation.
    if (e->source_blocked) return e->source_canonical;
    n_checks++;
    e->last_ch = changed;
    if (e->uploaded && changed == TEX_SOURCE_CLEAN) {
        source_commit(e, &observed.stamp, 1);
        if (e->material) content_version(e, e->material);
        else if (!e->source_canonical && content_recovery_due(e) && content_image_eligible(e) && !vk_exec_turn_due())
            content_recover(e, &observed);
        return 1;
    }
    // An image replacement belongs at this operation's stream position, after earlier workers captured theirs.
    if (vk_exec_turn_due() && (e->material || content_image_eligible(e))) {
        tex_deferred = 1;
        return 1;
    }
    if (!e->source_copy && content_early_prepare(e)) return 1;
    upload(e, NULL, changed >= 0, &observed);
    return 1;
}

// Keep the outcome of actual compatibility preparation across consumers, bounded by its next producer. This
// receipt cannot publish a material version: earlier mixed authority still belongs to the compatibility renderer.
typedef struct {
    RcRegistryBindingObservation observation;
    uint64_t mapping, protection;
    int valid;
} CompatibilityPreparation;
static void compatibility_invalidate(Tex *e) {
    e->compatibility_receipt = (RcRegistryBindingReceipt){0};
    e->compatibility_position = (RcRegistryPosition){0};
}
static CompatibilityPreparation compatibility_begin(Tex *e) {
    CompatibilityPreparation p = {0};
    compatibility_path.begins++;
    RcRegistryPosition position = vk_exec_resource_position();
    if (!rc_registry_position_valid(position)) { compatibility_path.begin_position++; return p; }
    if (e->t.pool_flags & (NVN_MEMORY_POOL_FLAGS_PHYSICAL | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) {
        compatibility_path.begin_alias_pool++; return p;
    }
    if (e->released || nvn_gpu_only(e->pub.addr) || !e->t.serial ||
        !rc_range_valid((RcSourceRange){1, e->pub.addr, e->t.L.size})) {
        compatibility_path.begin_no_source++; return p;
    }
    if (!vk_exec_effects_read_allowed(e->pub.addr, e->t.L.size)) { compatibility_path.begin_feedback++; return p; }
    int had_lease = e->source_access.owner.id != 0;
    if (source_compatibility_acquire(e) != RC_REGISTRY_OK) { compatibility_path.begin_registration++; return p; }
    compatibility_path.acquired += !had_lease;
    p.mapping = mem_mapping_serial();
    p.protection = mem_protection_serial();
    if (!p.mapping || !p.protection) { compatibility_path.begin_serial++; return p; }
    if (e->image_authority.id && e->pub.image) {
        compatibility_path.image_begins++;
        p.valid = rc_registry_binding_begin_image(rc_registry_runtime(), e->source_access.owner.handle,
            submit_epoch, position, (RcRegistryImageBinding){(uint64_t)(uintptr_t)e->pub.image,
                e->image_authority}, &p.observation) == RC_REGISTRY_OK;
        compatibility_path.image_ready += p.valid;
    } else {
        p.valid = rc_registry_binding_begin(rc_registry_runtime(), e->source_access.owner.handle,
            submit_epoch, position, &p.observation) == RC_REGISTRY_OK;
    }
    if (p.valid) compatibility_path.begin_ready++;
    else compatibility_path.begin_registry++;
    return p;
}
static void compatibility_commit(Tex *e, const CompatibilityPreparation *p) {
    compatibility_path.commits++;
    if (tex_deferred || !e->uploaded || e->up_retry || !e->pub.image) { compatibility_path.commit_unready++; return; }
    e->compatibility_position = vk_exec_resource_position();
    if (!p->valid) { compatibility_path.commit_unbracketed++; return; }
    const RcRegistryImageBinding *image = &p->observation.image_binding;
    if (image->image && (image->image != (uint64_t)(uintptr_t)e->pub.image ||
        image->hold.id != e->image_authority.id || image->hold.index != e->image_authority.index)) {
        // Freshness preparation may replace the physical image. Its result cannot borrow the old image's proof.
        compatibility_path.image_commit_changed++; return;
    }
    if (!mem_mapping_range_unchanged(e->pub.addr, e->t.L.size, p->mapping)) {
        compatibility_path.commit_mapping++; return;
    }
    if (!mem_protection_range_unchanged(e->pub.addr, e->t.L.size, p->protection)) {
        compatibility_path.commit_protection++; return;
    }
    RcRegistryBindingReceipt receipt;
    if (rc_registry_binding_commit(rc_registry_runtime(), &p->observation, &receipt) != RC_REGISTRY_OK) {
        compatibility_path.commit_registry++; return;
    }
    e->compatibility_receipt = receipt;
    e->compatibility_image = e->pub.image;
    e->compatibility_mapping = p->mapping;
    e->compatibility_protection = p->protection;
    e->compatibility_wgen = e->wgen;
    e->compatibility_writes = e->wt_n;
    compatibility_path.commit_ready++;
}

static void make_fresh(Tex *e) {
    if (e->material && !e->pub.image && !content_require_resident(e)) return;
    if (!from_storage(e) || e->pub.gpu_owned || (e->sfill && e->released)) return;
    e->compatibility_position = (RcRegistryPosition){0};
    e->compatibility_receipt = (RcRegistryBindingReceipt){0};
    if (make_fresh_source(e)) {
        compatibility_path.source_handled++;
        compatibility_path.source_unordered += !rc_registry_position_valid(rc_registry_source_access_content(source_access_anchor(e)).ordered.position);
        if (!tex_deferred && e->uploaded && !e->up_retry) e->compatibility_position = vk_exec_resource_position();
        return;
    }
    if (!e->uploaded && up_wait(e)) return;
    CompatibilityPreparation prepared = compatibility_begin(e);
    uint32_t now;
    int ch = vk_mem_changed(e->pub.addr, e->t.L.size, e->uploaded ? e->wgen : 0, &now);
    e->last_ch = ch;
    if (!e->uploaded || (ch && !same_content(e))) upload(e, NULL, ch >= 0, NULL);
    if (!tex_deferred && e->uploaded && !e->up_retry) {
        e->wgen = now;
        compatibility_commit(e, &prepared);
    }
}

// Draw lookups reuse this submission's memory observation. Late guest writes remain visible to the next one.
static void make_fresh_snap(Tex *e) {
    if (e->material && !e->pub.image && !content_require_resident(e)) return;
    if (!from_storage(e) || e->pub.gpu_owned || (e->sfill && e->released)) return;
    e->compatibility_position = (RcRegistryPosition){0};
    e->compatibility_receipt = (RcRegistryBindingReceipt){0};
    if (make_fresh_source(e)) {
        compatibility_path.source_handled++;
        compatibility_path.source_unordered += !rc_registry_position_valid(rc_registry_source_access_content(source_access_anchor(e)).ordered.position);
        if (!tex_deferred && e->uploaded && !e->up_retry) e->compatibility_position = vk_exec_resource_position();
        return;
    }
    if (!e->uploaded && up_wait(e)) return;
    CompatibilityPreparation prepared = compatibility_begin(e);
    uint32_t now;
    n_checks++;
    VkDirtyPages dirty = {0};
    VkDirtyPages *range = e->upload_mapping && e->uploaded && !e->wt_n ? &dirty : NULL;
    int ch = vk_mem_changed_snap(e->pub.addr, e->t.L.size, e->uploaded ? e->wgen : 0, submit_epoch, &now, range);
    e->last_ch = ch;
    if (!e->uploaded || (ch && !same_content(e))) upload(e, range, ch >= 0, NULL);
    if (!tex_deferred && e->uploaded && !e->up_retry) {
        e->wgen = now;
        compatibility_commit(e, &prepared);
    }
}

// ---------------------------------------------------------------- aliases (NX2NAVI_TEX_ALIAS)
// Bytes per block and block size of the image's VkFormat (ASTC decodes to RGBA8, RGB expands to RGBA); 0 when the
// VkFormat substitutes another one of unknown size.
static int img_block(const Tex *e, int *bw, int *bh) {
    if (e->f.astc_bc) { *bw = *bh = 4; return e->f.astc_bc == 2 ? 8 : 16; }   // BC1 or BC3
    if (e->f.astc_bw) { *bw = *bh = 1; return 4; }
    int b = nvn_fmt_bpb(e->t.d.format, bw, bh);
    if (e->f.expand_rgb) { *bw = *bh = 1; return b / 3 * 4; }
    return e->f.vk == e->f.ideal ? b : 0;
}

// The new entry e can take src's content texel for texel: colour, one sample, the same image type and storage layout,
// and image formats of one block size (0 with a reason in *why when not). Block-compressed images need the same shape;
// uncompressed ones take the region both cover (alias_copy). Ocarina moves render targets whose size follows an effect
// on screen, so a descriptor made over a live target's memory is often a few texels larger or smaller than it. The game
// reads the bytes there as its content (the same memory on the console); started empty instead, the scene went black
// for a frame about once a second while the camera turned, from 0.6.1 on (issue #253).
static int alias_compatible(const Tex *e, const Tex *src, const char **why) {
    const VkTexImage *p = &e->pub, *q = &src->pub;
    if (e->f.depth || e->f.stencil || src->f.depth || src->f.stencil || p->samples > 1 || q->samples > 1)
        return *why = "depth, stencil or multisample", 0;
    if (p->type != q->type) return *why = "another image type", 0;
    if (p->skip || q->skip) return *why = "made without its top levels (texture detail)", 0;   // level i is not level i
    if (nvn_tex_is_linear(&e->t.d) != nvn_tex_is_linear(&src->t.d)) return *why = "linear and block-linear", 0;
    int ew, eh, sw, sh, eb = img_block(e, &ew, &eh), sb = img_block(src, &sw, &sh);
    if (!eb || eb != sb || ew != sw || eh != sh) return *why = "another block size", 0;
    if (ew == 1 && eh == 1) return 1;
    if (p->width != q->width || p->height != q->height || p->depth != q->depth || e->t.L.size != src->t.L.size)
        return *why = "compressed, another shape", 0;
    return 1;
}

// src holds content the storage bytes do not: the GPU wrote it and, for a mirrored texture, it was not written back
// and the CPU has not rewritten the storage since (the new entry's upload then reads the newer bytes).
static int alias_has_gpu_content(const Tex *src) {
    if (!src->pub.gpu_owned) return 0;
    if (!src->pub.mirrored) return 1;
    uint32_t now;
    return src->gpu_dirty && !storage_rewritten(src, src->gpu_gen, &now);
}

// Maxwell reads the same bytes through both descriptors: src's content goes into the new image e at the replay's
// current position, before any later command of the submission uses e. Through a buffer, since bound images share
// their memory and image copies may not overlap; e leaves UNDEFINED between the two halves, so its first transition
// cannot clobber src's bytes before they are read. 0 when no replay is recording (e is then not initialised yet).
static int alias_copy(Tex *e, const Tex *src) {
    texture_registration_source_clear(e);
    e->material_writable = 1;
    if (!content_write_begin(e, 0)) return 0;
    content_image_forget(e);
    int reopen;
    VkCommandBuffer cb = vk_exec_inline_begin(&reopen);
    if (!cb) return 0;
    int bw, bh, bpb = img_block(e, &bw, &bh);
    uint32_t levels = e->pub.levels < src->pub.levels ? e->pub.levels : src->pub.levels;
    uint32_t layers = e->pub.layers < src->pub.layers ? e->pub.layers : src->pub.layers, n = levels * layers, k = 0;
    // the region both images cover (alias_compatible: the same shape for block-compressed ones); the rest of a larger
    // new image starts as init_image would leave it
    int partial = src->pub.width < e->pub.width || src->pub.height < e->pub.height || src->pub.depth < e->pub.depth ||
                  levels < e->pub.levels || layers < e->pub.layers;
    VkBufferImageCopy *rg = calloc(n, sizeof *rg);
    if (!rg) rt_fatal("vk: out of memory for an alias copy");
    VkDeviceSize total = 0;
    for (uint32_t lv = 0; lv < levels; lv++)
        for (uint32_t ly = 0; ly < layers; ly++, k++) {
            uint32_t w = umin(mip(e->pub.width, lv), mip(src->pub.width, lv));
            uint32_t h = umin(mip(e->pub.height, lv), mip(src->pub.height, lv));
            uint32_t z = umin(mip(e->pub.depth, lv), mip(src->pub.depth, lv));
            rg[k] = (VkBufferImageCopy){.bufferOffset = total, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, ly, 1},
                                        .imageExtent = {w, h, z}};
            total += ((VkDeviceSize)(w + bw - 1) / bw * ((h + bh - 1) / bh) * z * bpb + 15) & ~15ull;
        }
    VkBuffer buf = vk_exec_inline_buffer(total);
    if (!buf) {
        free(rg);
        vk_exec_inline_end(reopen);
        return 0;
    }
    barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    vkCmdCopyImageToBuffer(cb, src->pub.image, VK_IMAGE_LAYOUT_GENERAL, buf, n, rg);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
    VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .image = e->pub.image,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb,
                           .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
    vkCmdPipelineBarrier2(cb, &di);
    if (partial && vk_fix_zero() && !e->bound_to && !e->pub.mirrored && !format_compressed(e->f.vk)) {
        VkClearColorValue zero = {0};
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdClearColorImage(cb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
        barrier(cb, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT);
    }
    vkCmdCopyBufferToImage(cb, buf, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, n, rg);
    barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
    vk_exec_inline_end(reopen);
    free(rg);
    return 1;
}

// Descriptors whose image creation failed (VRAM exhausted, an unsupported format): not tried again for 2 s, so a
// draw that names one every frame does not repeat a failing allocation on every use. Texture lock held.
#define FAILED_HOLD 32
static struct {
    TexKey k;
    uint64_t until_ns;
} failed_hold[FAILED_HOLD];
static unsigned failed_next;

static int create_held(const TexKey *k) {
    uint64_t now = plat_now_ns();
    for (int i = 0; i < FAILED_HOLD; i++)
        if (failed_hold[i].until_ns > now && !memcmp(&failed_hold[i].k, k, sizeof *k)) return 1;
    return 0;
}

static void create_failed(const TexKey *k) {
    unsigned i = failed_next++ % FAILED_HOLD;
    failed_hold[i].k = *k, failed_hold[i].until_ns = plat_now_ns() + 2000000000ull;
}

// NX2NAVI_TRACE=perf: a line for each event of the two kinds that can leave a descriptor showing an image without
// content, up to START_LINES per address and kind (said_at).
//  - over: e, which the CPU writes, was made over the live entry `over` and is filled from its storage. `over` stays
//    as it is, and a slot that names its descriptor goes on showing it, whatever it holds.
//  - gone: e, which the CPU does not write, was made at an address the CPU can see, and the released CPU-written entry
//    there was destroyed (gone: its description, gone_rel: the frame of its release). Nothing uploads e; a slot of e's
//    descriptor that showed the destroyed entry's image (slot_resolve follows it while it is live) shows e's from now on.
// flag: e was taken back (over); how e started (gone): 0 empty, 1 with a copy of another entry's content, 2 with a
// copy of the destroyed entry's, 3 filled from its storage (the last two: split fill).
static uint64_t n_cpu_empty[3];   // since the last perf line: entries the CPU does not write, at an address it can see,
                                  // that started without content: on their own, over a released entry, over a live one
#define START_LINES 8
#define START_LINES_ALL 20000
static void start_line(const Tex *e, const Tex *over, const char *gone, uint64_t gone_rel, int flag) {
    static SaidAt said[2];
    static uint32_t total[2];
    int kind = over ? 0 : 1;
    if (total[kind] >= START_LINES_ALL || !said_at(&said[kind], e->key.addr, START_LINES)) return;
    total[kind]++;
    char d[224], o[224], og[320];
    desc_text(d, sizeof d, e);
    if (over) {
        const char *why = mirror_refused(&over->t);
        desc_text(o, sizeof o, over);
        origin_text(og, sizeof og, over);
        rt_log("perf: frame %llu: texture %#llx filled from storage over a live entry%s: new [%s]; live [%s], %s%s%s, %s",
               (unsigned long long)frames_now(), (unsigned long long)e->key.addr, flag ? " (taken back)" : "", d, o,
               why ? "not CPU-written: " : "CPU-written", why ? why : "", no_content(over) ? ", no content" : "", og);
    } else {
        static const char *const how[4] = {"started empty", "got another entry's content", "got the destroyed entry's content",
                                           "was filled from its storage"};
        rt_log("perf: frame %llu: texture %#llx, not CPU-written (%s), %s after the released CPU-written entry at its "
               "address was destroyed: new [%s]; destroyed [%s], released at frame %llu",
               (unsigned long long)frames_now(), (unsigned long long)e->key.addr, mirror_refused(&e->t), how[flag & 3], d,
               gone, (unsigned long long)gone_rel);
    }
}

// Split fill from the storage: e, new and through its first transition, gets its storage's bytes in the upload batch
// (make_fresh, as a CPU-written texture's first use) and is marked to follow them or not (Tex.sfill). 0 when e is left
// as it is: storage over SPLIT_FILL_MAX, an image taken from a released entry (see "split fill"), storage not mapped,
// or an upload that had no memory, which make_fresh tries again later.
static int split_fill(Tex *e) {
    if (e->t.L.size > SPLIT_FILL_MAX) return n_split_big++, 0;
    if (e->reused) return n_split_reused++, 0;
    if (!mem_readable(e->pub.addr, e->t.L.size)) return 0;
    uint64_t t0 = kern_now_ns();
    e->sfill = (uint8_t)split_mode;
    make_fresh(e);
    if (!e->uploaded) return 0;
    n_split_fill++, split_total[1]++, n_split_bytes += e->t.L.size, n_split_ns += kern_now_ns() - t0;
    e->had |= HAD_FILL;
    return 1;
}

static int depth_alias_log(void) {   // NX2NAVI_DEPTH_ALIAS_LOG=1: start_at logs each new depth entry over a live texture
    static int on = -1;
    if (on < 0) on = rt_knob("DEPTH_ALIAS_LOG", "0");
    return on;
}

// The start of e's content at its address, for a new entry and for a superseded one taken back (taken_back): another
// descriptor's released entry there is superseded, and a live one holding GPU-written content is the alias source,
// preferring the one that differs only in swizzle (same_but_swizzle). A superseded entry is kept for its own
// descriptor, which takes it back here: Ocarina alternates descriptors at some addresses every frame (a 2560x1440
// target and a 480x270 one in Kokiri Forest), and destroying the released one made both images again each frame. It
// starts over as a new entry would (alias copy or init_image) when a texture at its address holds GPU content written
// since its release (newer), and else keeps its own: the memory still holds what it held then. Ocarina gives its scene
// picture (r11g11b10f) a second descriptor at the same address that nothing draws into (rgb9e5, read raw by the post
// pass), and the picture, taken back about once a second and restarted empty, went black for a frame (issue #253).
// Released mirrored entries are still destroyed: their content is the storage's, uploaded when an entry is made.
// A released entry that holds GPU content gives it to e when no live texture there holds any (rsrc): its memory on
// the console still holds what it drew, and a new descriptor made for that picture after the old one was let go read
// it there (a black frame with FSR 3.1 and its frame generation, two presents long).
static void start_at(Tex *e, const TexKey *k, int taken_back) {
    // Early adoption excludes every existing same-address alias. Its immutable contents are already prepared.
    if (!taken_back && e->material_prepared) return;
    if (e->pub.preserve_pool_bytes) {
        // Ordinary LOAD/sample acquire their ordered source explicitly. A same-address
        // compatibility copy is not authority to initialize this independent image.
        if (!taken_back && tex_alias) init_new(e);
        return;
    }
    if (e->material && !content_write_begin(e, 0)) return;
    if (taken_back || !e->source_copy) content_image_forget(e);
    e->upload_mapping = 0;
    int alias = 0;
    int trace = (rt_trace & RT_TRACE_PERF) != 0;
    int gone = 0, rel_other = 0;   // released entries at the address: CPU-written ones destroyed here, others superseded
    char gone_desc[224] = "";      // trace: the last destroyed one, described while it existed
    uint64_t gone_rel = 0;
    Tex *src = NULL, *rsrc = NULL;
    // split fill: e is to start with its storage's bytes; msrc: the released CPU-written entry whose image holds them
    // (destroyed after the copy), msrc_gpu: it holds what the GPU wrote instead, msrc_gen: the storage's generation
    int fill = !taken_back && tex_alias && split_wants(&e->t, &e->f), msrc_gpu = 0;
    uint32_t msrc_gen = 0;
    Tex *msrc = NULL;
    const char *why = "no live texture with GPU content";   // for the log of an alias left empty
    const Tex *other = NULL;
    int newer = 0;          // taken back: a texture at this address holds GPU content written since e's release
    int live_content = 0;   // a live texture at this address holds GPU content
    for (Tex *p = nvn_hm_get(&by_addr, &k->addr), *nx; p; p = nx) {
        nx = p->next_at;
        if (p == e) continue;
        if (taken_back && p->use_frame >= e->rel_frame && alias_has_gpu_content(p)) newer = 1;
        if (p->released) {
            if (p->pub.mirrored) {
                if (trace) {
                    int n = desc_text(gone_desc, sizeof gone_desc, p);
                    if (n > 0 && n < (int)sizeof gone_desc)
                        snprintf(gone_desc + n, sizeof gone_desc - (size_t)n, ", %s", p->pub.gpu_owned ? "GPU-written"
                                 : p->uploaded ? "uploaded" : "not uploaded");
                    gone_rel = p->rel_frame;
                }
                gone++;
                const char *no;
                uint32_t gen = 0;
                int gpu = alias_has_gpu_content(p);
                if (fill && !msrc && (gpu || (p->uploaded && !p->pub.gpu_owned &&
                                              !vk_mem_changed(p->pub.addr, p->t.L.size, p->wgen, &gen))) &&
                    alias_compatible(e, p, &no)) {
                    msrc = p, msrc_gpu = gpu, msrc_gen = gen;
                    continue;
                }
                drop_tex(p, DROP_REPLACED);
                continue;
            }
            p->superseded = 1, rel_other = 1;
            const char *unused;
            if (tex_alias && alias_has_gpu_content(p) && alias_compatible(e, p, &unused) &&
                (!rsrc || p->use_frame > rsrc->use_frame))
                rsrc = p;
            continue;
        }
        alias = 1;
        other = p;
        if (alias_has_gpu_content(p)) live_content = 1;
        if (!tex_alias || (src && !(same_but_swizzle(&p->key, k) && !same_but_swizzle(&src->key, k)))) continue;
        if (!alias_compatible(e, p, &why)) continue;
        if (!alias_has_gpu_content(p)) { why = "the live texture holds no GPU content"; continue; }
        src = p;
    }
    int from_released = !src && rsrc && !live_content;
    if (from_released) src = rsrc;
    if (alias) perf_count(PERF_CNT_TEX_ALIAS);
    if (alias && (e->f.depth || e->f.stencil) && depth_alias_log()) {
        // each new depth or stencil entry over a live texture, with the frame and whether the two are bound into pool
        // memory (the same allocation: they share bytes), to line up with a dark frame
        static int n_dlog;
        if (n_dlog++ < 20000)
            rt_log("vk: depth alias: frame %llu %#llx %ux%ux%u fmt %#x%s%s over %ux%ux%u fmt %#x%s%s%s: %s",
                   (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), (unsigned long long)k->addr,
                   e->pub.width, e->pub.height, e->pub.layers, e->t.d.format, e->bound_to ? " bound" : " own memory",
                   taken_back ? " (taken back)" : "", other->pub.width, other->pub.height, other->pub.layers,
                   other->t.d.format, other->f.depth ? " depth" : "", other->bound_to ? " bound" : " own memory",
                   e->bound_to && e->bound_to == other->bound_to ? ", same allocation" : "",
                   taken_back && !newer && !e->pub.mirrored ? "kept its own"
                   : e->reused || taken_back ? "cleared at the replay's position (reused)"
                   : depth_init_inline() ? "cleared at the replay's position" : "cleared in the upload batch");
    }
    // This exact placement can still supply unchanged slices after newer aliases. Only a
    // qualified read or LOAD may compose newer overlapping contents into its replacement.
    if (taken_back && e->native_output) return;
    if (taken_back && !newer && !e->pub.mirrored) {   // its image still holds its content
        n_alias_kept++;
        return;
    }
    if (!tex_alias) {   // create_tex initialised a new entry
        if (taken_back) init_new(e);
        return;
    }
    // split fill only where nothing live holds content the storage lacks: that content is what e should show
    if (src || live_content) fill = 0;
    int copied = src && alias_copy(e, src), filled = 0;
    if (fill && msrc && alias_copy(e, msrc)) {   // from the released entry this one replaces
        copied = filled = 1;
        n_split_copy++, split_total[0]++;
        e->og_start = START_COPY_GONE;
        e->had |= HAD_COPY;
        if (!msrc_gpu && e->t.L.size <= SPLIT_FILL_MAX) {   // the storage's bytes as of msrc_gen: followed from there
            e->sfill = (uint8_t)split_mode, e->uploaded = 1, e->wgen = msrc_gen;
            e->chash_ok = 0;
        }
    }
    if (msrc) drop_tex(msrc, DROP_REPLACED);
    if (filled) {   // nothing more: e is not CPU-written
    } else if (copied) {
        n_alias_copied++;
        if (from_released) n_alias_released++;
        e->og_start = from_released ? START_COPY_RELEASED : START_COPY_LIVE;
        e->had |= HAD_COPY;
        if (e->pub.mirrored) {   // the content is src's GPU render, newer than the storage bytes
            vk_mem_changed(e->pub.addr, e->t.L.size, 0, &e->wgen);
            e->uploaded = 1;
            pool_gpu_owned(e);
            e->pub.gpu_owned = 1;
            own_add(e);
        }
        e->chash_ok = 0;
    } else {
        init_new(e);
        if (fill) filled = split_fill(e);
        e->og_start = filled ? START_FILL : alias ? (e->pub.mirrored ? START_UPLOAD_LIVE : START_EMPTY_LIVE)
                    : (gone || rel_other) && !e->pub.mirrored ? START_EMPTY_RELEASED : START_NEW;
        // an entry the CPU does not write, at an address the CPU can see, that starts without content
        if (!filled && !e->pub.mirrored && !nvn_gpu_only(k->addr)) n_cpu_empty[alias ? 2 : gone || rel_other ? 1 : 0]++;
        if (alias) {
            if (e->pub.mirrored) {
                n_alias_upload++;
                if (trace) start_line(e, other, NULL, 0, taken_back);
            } else if (!filled) {
                n_alias_uninit++;
                static int logged;
                // what an empty start over live memory was, to tell a black frame's cause; depth buffers start empty
                // over another target's memory at every area load, harmlessly, and are left out
                int depth = e->f.depth || e->f.stencil || other->f.depth || other->f.stencil;
                if (logged < 24 && other && !depth) {
                    logged++;
                    rt_log("vk: texture %#llx (%ux%u fmt %#x%s) starts empty over a live one (%ux%u fmt %#x): %s; frame %llu",
                           (unsigned long long)k->addr, e->pub.width, e->pub.height, e->t.d.format,
                           taken_back ? ", taken back" : "", other->pub.width, other->pub.height, other->t.d.format,
                           src ? "no replay recording to copy in" : why,
                           (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED));
                }
            }
        }
    }
    if (trace && gone && !e->pub.mirrored && !nvn_gpu_only(k->addr))
        start_line(e, NULL, gone_desc, gone_rel, e->og_start == START_COPY_GONE ? 2 : filled ? 3 : copied);
}

// A replay worker's chunk before its turn (vk_exec.c "replay workers"): a lookup that would make or take back an entry
// returns nothing and sets this; the chunk replays the op again once every earlier chunk is done, so entries are made,
// initialised and taken back in the order of the stream, as the replay would.

static volatile uint64_t n_deferred[3];   // by what the lookup found: no entry, a retired one, a released one
void vk_texture_deferred_stats(uint64_t out[3]) {
    for (int i = 0; i < 3; i++) out[i] = __atomic_exchange_n(&n_deferred[i], 0, __ATOMIC_RELAXED);
}
int vk_texture_deferred(void) { return tex_deferred; }
int vk_texture_deferred_take(void) {
    int d = tex_deferred;
    tex_deferred = 0;
    return d;
}

// A lookup of k that finds e (NULL: no entry) and needs no turn (vk_exec_turn_due): it returns nothing without changing
// anything (the pool refresh asking for a held key or a retired entry, a creation that failed lately: the texture pool
// refresh looks its unresolved slots up at every sync), or it is the submitting thread's past a group (vk_exec_behind)
// and takes back a released entry whose image stayed its own. That keeps its content and is ordered after the
// group's chunks anyway: one of them that looks the entry up later finds it in use, as it would have after taking it
// back itself. A transient render target the frame releases and takes back at every pass that draws it did that after
// nearly every group (Hyrule Field, 2026-11-12).
static int lookup_quiet(const Tex *e, const TexKey *k) {
    if (e && e->retiring) return pool_ctx;
    if (e) return !e->superseded && vk_exec_behind();
    if (holds.n && nvn_hm_get(&holds, k)) return pool_ctx;
    return create_held(k);
}

// Rejoining the live set is independent of the bytes chosen to initialize a writable incarnation.
static void texture_resume_use(Tex *e) {
    compatibility_invalidate(e);
    flight_ev(e, FLIGHT_TEX_TAKEBACK, 0, 0);
    e->samp_frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    uint64_t gap = e->samp_frame - e->rel_frame;
    if (gap > e->back_gap) e->back_gap = gap > UINT32_MAX ? UINT32_MAX : (uint32_t)gap;
    if (e->material) texture_material_set_live(e->material, 1);
    e->released = 0;
    nreleased--;
    rel_unlink(e);
    n_site[2]++;
    tex_gen_flip(e, e->superseded || e->overwritten);
    e->overwritten = 0;
    e->og_backs++;
    e->og_back_frame = e->samp_frame;
}

static void texture_rebind_object(Tex *e, const tex_t *t) {
    if (e->t.serial != t->serial || e->t.L.size != t->L.size) {
        // A cached image can outlive the guest object using this address. Its old source lease cannot keep
        // that association current or certify a payload for the replacement object.
        // Other aliases may retain the old registry lease, so releasing ours need not emit a retirement.
        // The actual source-identity change must invalidate descriptor receipts independently.
        tex_gen_bump(e->key.addr);
        content_source_discard(e);
        source_registration_release(e);
        free(e->source_spans);
        e->source_spans = NULL;
        e->source_count = 0;
    }
    e->t = *t;
}

static Tex *entry_of_mode(const tex_t *t, int private_output, uint32_t *installed_generation) {
    int installed = 0;
    TexKey k;
    make_key(t, &k);
    Tex *e = nvn_hm_get(&by_key, &k);
    if (e && e->pin_owned && e->t.serial != t->serial) {
        if (vk_exec_turn_due()) { tex_deferred = 1; return NULL; }
        drop_tex(e, DROP_REPLACED);
        e = NULL;
    }
    if ((!e || e->retiring || e->released) && vk_exec_turn_due() && !lookup_quiet(e, &k)) {
        __atomic_add_fetch(&n_deferred[!e ? 0 : e->retiring ? 1 : 2], 1, __ATOMIC_RELAXED);
        tex_deferred = 1;
        return NULL;
    }
    if (e && e->retiring) {   // retired by disuse: the pool refresh leaves it out, any other lookup takes it back
        if (pool_ctx) return NULL;
        retire_cancel(e);
    }
    if (!e) {
        if (held_out(&k) || create_held(&k)) return NULL;
        uint64_t c0 = kern_now_ns();   // the entry's creation (VK_TS_CREATE): image, memory, first transition
        if (tex_alias < 0) {
            tex_alias = cfg_bool("NX2NAVI_TEX_ALIAS");
            rt_log("vk: texture aliases: %s", tex_alias ? "a new image takes the live image's content" : "a new image starts empty");
        }
        int capacity_failure;
        if (!(e = create_tex(t, &k, tex_alias && !private_output, private_output, &capacity_failure))) {
            // Speculative refusal must not suppress a later required allocation behind the native-failure hold.
            if (!capacity_failure) create_failed(&k);
            return NULL;
        }
        origin_made(e);
        perf_count(PERF_CNT_TEX_NEW);
        if (!private_output) start_at(e, &k, 0);
        flight_ev(e, FLIGHT_TEX_NEW, e->og_start, 0);
        e->next_at = nvn_hm_get(&by_addr, &k.addr);
        nvn_hm_put(&by_addr, &k.addr, e);
        nvn_hm_put(&by_key, &k, e);
        n_site[1]++;
        tex_gen_bump(k.addr);
        installed = 1;
        vk_texstat_time(VK_TS_CREATE, c0);
        e->samp_frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);   // new: not disused before it is drawn
    }
    if (e->released) {
        // Dormant storage can change within the same submit. A prior receipt cannot bypass its first refresh.
        texture_resume_use(e);
        installed = 1;
        if (e->superseded) {   // its image may still be in use: the first barrier waits for all earlier work
            e->superseded = 0, e->reused = 1;
            n_restarts++;
            start_at(e, &k, 1);
        }
        if (e->pidx) {
            e->checked = 0;
            pool_watch_storage(&pent[e->pidx - 1]);
        }
    }
    texture_rebind_object(e, t);
    touch(e);
    if (installed_generation && installed) *installed_generation = agen[agen_idx(k.addr)];
    return e;
}

static Tex *entry_of(const tex_t *t) {
    return entry_of_mode(t, 0, NULL);
}

// vk_dump: upload bookkeeping of an image vk_texture_get / vk_texture_by_id returned. pages_written: whether its
// storage pages were written since the last check (1, 0, -1 not tracked); the query leaves that check's state alone.
void vk_texture_debug(const VkTexImage *img, uint32_t *uploads, int *last_change, int *pages_written) {
    lock();
    const Tex *e = (const Tex *)img;   // pub is the first member
    uint32_t now;
    *uploads = e->n_up;
    *last_change = e->last_ch;
    *pages_written = e->pub.mirrored && e->uploaded ? vk_mem_changed(e->pub.addr, e->t.L.size, e->wgen, &now) : 0;
    unlock();
}

static int preserve_pool_contents_current(const Tex *e);
static int preserve_pool_contents_handed(const Tex *e);

static Tex *texture_get_locked(const tex_t *t, int present) {
    Tex *e = nvn_texture_pin_attachment(t);
    if (e && !e->pin_detached && !mem_backing_current(e->image_host_backing)) destroy_tex(e);
    if (e && e->pin_detached) {
        touch(e);
        if (!e->pub.image) return NULL;
    } else {
        if (!e) e = entry_of(t);
        else touch(e);
        if (e) make_fresh(e);
        if (tex_deferred || (e && e->source_canonical && !e->pub.gpu_owned &&
            (e->source_blocked || !source_permission_current(e)))) return NULL;
    }
    if (!e || !e->pub.preserve_pool_bytes) return e;
    if (present)
        return e->t.serial == t->serial && preserve_pool_contents_handed(e) ? e : NULL;
    return preserve_pool_contents_current(e) ? e : NULL;
}

const VkTexImage *vk_texture_get(const tex_t *t) {
    if (!t || !t->mem) return NULL;
    lock();
    Tex *e = texture_get_locked(t, 0);
    unlock();
    return e ? &e->pub : NULL;
}

enum { COMPARISON_PROBE_LIMIT = 8 };
static _Thread_local int comparison_probe_capture;
static _Thread_local struct {
    const char *source, *output;
    const RcInterval *written;
    uint32_t written_count;
    uint64_t registration_serial, selected_serial, output_registration, output_requested_serial, output_selected_serial;
    int enabled, current, overlap_input, overlap_output, key_relation;
} comparison_probe;

void vk_texture_probe_comparison_capture(int enabled) {
    comparison_probe_capture = enabled;
}

void vk_texture_probe_comparison_begin(int enabled) {
    comparison_probe = (__typeof__(comparison_probe)){
        .enabled = enabled, .source = "unrecorded", .output = "unrecorded",
        .current = -1, .overlap_input = -1, .overlap_output = -1,
    };
}

static void comparison_probe_intervals(const char *kind, const RcInterval *ranges, uint32_t count) {
    for (uint32_t i = 0; ranges && i < count && i < COMPARISON_PROBE_LIMIT; ++i) {
        const RcInterval item = ranges[i];
        rt_log("vk: comparison mapping %s %u/%u guest=%#llx map=%llu backing=%llu offset=%#llx bytes=%#llx",
            kind, i, count, (unsigned long long)item.address, (unsigned long long)item.mapping,
            (unsigned long long)item.range.backing,(unsigned long long)item.range.offset,(unsigned long long)item.range.size);
    }
}

struct VkTexturePresentSource {
    uint64_t guest_serial;
    TextureUseNode material;
    const tex_t *pin;
    VkMemoryImageHold *raw;
    VkTextureAliasRead *seed;
    uint64_t comparison_serial, comparison_guest, comparison_bytes, comparison_revision;
    TexKey comparison_key;
    uint32_t comparison_count;
    RcInterval comparison_intervals[COMPARISON_PROBE_LIMIT];
};

void vk_texture_probe_comparison_end(int pass, int native, uint64_t registration, int alias,
    const VkTexturePresentSource *source, const RcInterval *input, uint32_t count) {
    if (comparison_probe.enabled && !pass) {
        uint64_t observed_reg = 0, requested = 0;
        int key_relation = comparison_probe.key_relation;
        if (native >= 0 && native < ntslots && tslots[native].used && tslots[native].registration) {
            const TextureRegistration *observed = tslots[native].registration;
            observed_reg = observed->handle.id;
            requested = observed->descriptor.serial;
            if (!key_relation && source && source->comparison_serial) {
                TexKey logical;
                make_key(&observed->descriptor,&logical);
                key_relation = !memcmp(&logical,&source->comparison_key,sizeof logical) ? 1 :
                    same_but_swizzle(&logical,&source->comparison_key) ? 2 : 3;
            }
        }
        rt_log("vk: comparison mapping result source=%s input-vectors=%u output=%s current=%d output-vectors=%u "
            "overlap=%d/%d requested-registration=%llu slot-observed-registration=%llu requested-serial=%llu "
            "key-requested-serial=%llu key-selected-serial=%llu key-relation=%d output-registration=%llu "
            "output-requested-serial=%llu output-selected-serial=%llu",
            alias ? "alias-plan" : comparison_probe.source,count,comparison_probe.output,comparison_probe.current,
            comparison_probe.written_count,comparison_probe.overlap_input,comparison_probe.overlap_output,
            (unsigned long long)registration,(unsigned long long)observed_reg,(unsigned long long)requested,
            (unsigned long long)comparison_probe.registration_serial,(unsigned long long)comparison_probe.selected_serial,key_relation,
            (unsigned long long)comparison_probe.output_registration,(unsigned long long)comparison_probe.output_requested_serial,
            (unsigned long long)comparison_probe.output_selected_serial);
        if (source) {
            rt_log("vk: comparison mapping physical hold=%p raw=%p pin=%p material=%p seed=%p serial=%llu guest=%#llx "
                "bytes=%#llx revision=%llu recorded-vectors=%u",
                (const void *)source,(void *)source->raw,(const void *)source->pin,(void *)source->material.use.instance,
                (void *)source->seed,(unsigned long long)source->comparison_serial,(unsigned long long)source->comparison_guest,
                (unsigned long long)source->comparison_bytes,(unsigned long long)source->comparison_revision,source->comparison_count);
            comparison_probe_intervals("original-hold",source->comparison_intervals,source->comparison_count);
        }
        comparison_probe_intervals("admitted-input",input,count);
        comparison_probe_intervals("output",comparison_probe.written,comparison_probe.written_count);
    }
    comparison_probe.enabled = 0;
}

static int texture_history_sample_locked(int logical, VkTextureSample *out, int *native, int recording) {
    const TextureRegistration *record;
    const TextureUseNode *owner;
    int status = texture_registration_resolve_owner(logical, &record, native, &owner);
    if (status == VK_TEXTURE_REGISTRATION_EXACT) {
        *out = (VkTextureSample){.image = &record->exact, .view = record->exact_view, .has_view = record->has_exact_view,
            .native_slot = -1, .historical = status, .registration = record->handle.id};
        if (recording) texture_use_scene_material_locked(owner->use.instance, &owner->use);
    }
    return status;
}

int vk_texture_history_sample_current_locked(int logical, uint64_t registration, VkImage image) {
    const TextureRegistration *record;
    return texture_registration_resolve(logical, &record, NULL) == VK_TEXTURE_REGISTRATION_EXACT &&
        record->handle.id == registration && record->exact.image == image;
}

static VkTexturePresentSource *texture_history_sample_retain(const TextureUseNode *owner) {
    VkTexturePresentSource *hold = calloc(1, sizeof *hold);
    if (!hold) return NULL;
    if (texture_use_retain_instance(&hold->material, owner->use.instance, &owner->use) == RC_LIFETIME_OK) return hold;
    free(hold);
    return NULL;
}

VkTexturePresentSource *vk_texture_history_sample_retain_locked(int logical, uint64_t registration, VkImage image) {
    const TextureRegistration *record;
    const TextureUseNode *owner;
    if (texture_registration_resolve_owner(logical, &record, NULL, &owner) != VK_TEXTURE_REGISTRATION_EXACT ||
        record->handle.id != registration || record->exact.image != image) return NULL;
    return texture_history_sample_retain(owner);
}

static int present_source_retain(VkTexturePresentSource *source, const VkTexImage *image, const Tex *entry) {
    TextureMaterialInstance *instance = content_use_image_find(image->image);
    if (instance) return texture_use_retain_instance(&source->material, instance, NULL) == RC_LIFETIME_OK;
    if (!entry) {
        for (entry = nvn_hm_get(&by_addr, &image->addr); entry && entry->pub.image != image->image; entry = entry->next_at) {}
    }
    if (!entry || entry->pub.gone || entry->pub.image != image->image || (!entry->alloc && !entry->bound_to)) return 0;
    if (entry->pin_owned) {
        source->pin = nvn_texture_pin_retain_attachment(entry->t.serial, entry);
        if (!source->pin) return 0;
    }
    source->raw = vk_mem_image_hold(image->image);
    if (comparison_probe_capture) {
        source->comparison_key = entry->key;
        source->comparison_serial = entry->t.serial;
        source->comparison_guest = entry->pub.addr;
        source->comparison_bytes = entry->t.L.size;
        source->comparison_revision = entry->content_revision;
        const RcInterval *list = image_backing_intervals(entry,&source->comparison_count);
        for (uint32_t i = 0; list && i < source->comparison_count && i < COMPARISON_PROBE_LIMIT; ++i)
            source->comparison_intervals[i] = list[i];
    }
    return 1;
}

VkTexturePresentSource *vk_texture_present_retain_image(const VkTexImage *selected, VkImage exact) {
    if (!selected || !exact) return NULL;
    lock();
    VkTexturePresentSource *source = NULL;
    if (!selected->gone && selected->image == exact) {
        source = calloc(1, sizeof *source);
        if (!source) rt_fatal("vk: presentation image receipt allocation failed");
        if (!present_source_retain(source, selected, (const Tex *)selected)) {
            free(source);
            source = NULL;
        }
    }
    unlock();
    return source;
}

VkTexturePresentSource *vk_texture_present_retain_held_image(VkMemoryImageHold *hold, VkImage exact) {
    VkMemoryImageHold *owned = vk_mem_image_hold_retain_exact(hold, exact);
    if (!owned) return NULL;
    VkTexturePresentSource *source = calloc(1, sizeof *source);
    if (source) source->raw = owned;
    else vk_mem_image_release(owned);
    return source;
}

VkTexturePresentSource *vk_texture_present_capture(const tex_t *t, VkTexImage *selected) {
    if (!t || !t->mem) return NULL;
    lock();
    Tex *e = texture_get_locked(t, 1);
    if (!e || !e->pub.image || !(e->pub.aspect & VK_IMAGE_ASPECT_COLOR_BIT)) {
        unlock();
        return NULL;
    }
    VkTexturePresentSource *source = calloc(1, sizeof *source);
    if (!source) rt_fatal("vk: present source capture allocation failed");
    VkTexImage picture = e->pub;
    vk_hdr_present_source_locked(&e->pub, &picture);
    if (picture.image != e->pub.image && present_source_retain(source, &picture, NULL)) {
        *selected = picture;
    } else if (present_source_retain(source, &e->pub, e)) {
        *selected = e->pub;
    } else {
        free(source);
        source = NULL;
    }
    if (source && e->t.serial == t->serial) source->guest_serial = t->serial;
    unlock();
    return source;
}

uint64_t vk_texture_present_guest_serial(const VkTexturePresentSource *source) {
    return source ? source->guest_serial : 0;
}

void vk_texture_present_release(VkTexturePresentSource *source) {
    if (!source) return;
    TextureMaterialInstance *instance = source->material.use.instance;
    if (instance) {
        lock();
        texture_use_unlink(&source->material);
        texture_material_require(texture_material_use_cancel(&source->material.use));
        texture_uses.nodes--;
        int reclaim = texture_material_instance_defer_ready(instance);
        content_defer_instance(instance);
        unlock();
        if (reclaim) resource_core_budget_progress();
    } else if (source->seed) {
        vk_texture_alias_read_cancel(source->seed);
    } else {
        vk_mem_image_release(source->raw);
        nvn_texture_pin_release(source->pin);
    }
    free(source);
}

VkTexturePresentSource *vk_texture_transfer_read_capture(const tex_t *t, VkTexImage *selected) {
    if (!t || !t->mem) return NULL;
    lock();
    Tex *pinned = nvn_texture_pin_attachment(t);
    Tex *e = pinned;
    if (!e) {
        TexKey key;
        make_key(t, &key);
        e = nvn_hm_get(&by_key, &key);
        if (e && (e->released || e->retiring || e->superseded || e->overwritten || e->sfill ||
            (e->image_host_backing && !mem_backing_current(e->image_host_backing)))) e = NULL;
    }
    VkTexturePresentSource *source = NULL;
    if (e && e->t.serial == t->serial && e->pub.image && !e->pub.gone && !e->bound_to && !e->image_device_count &&
        (e->pub.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        TextureSourceObservation observation;
        int ready = e->pub.gpu_owned ||
            (e->material && e->material->ready && e->uploaded && !e->up_retry && e->source_canonical &&
             source_observe(e, &e->source_stamp, &observation) == TEX_SOURCE_CLEAN);
        if (ready) {
            source = calloc(1, sizeof *source);
            if (!source) rt_fatal("vk: transfer read source lease allocation failed");
            if (present_source_retain(source, &e->pub, e)) *selected = e->pub;
            else free(source), source = NULL;
        }
    }
    unlock();
    return source;
}

// Explicit transfer only. Select once with the existing ordered texture refresh, then retain the
// actual Vulkan provider atomically with copying its shape. No present-format substitution applies.
VkTexturePresentSource *vk_texture_transfer_read_select(const tex_t *t, VkTexImage *selected) {
    if (!t || !t->mem) return NULL;
    lock();
    Tex *e = texture_get_locked(t, 0);
    VkTexturePresentSource *source = e && e->t.serial == t->serial &&
        (e->pub.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ?
        vk_texture_present_retain_image(&e->pub, e->pub.image) : NULL;
    if (source) *selected = e->pub;
    unlock();
    return source;
}

int vk_texture_transfer_read_current(const VkTexturePresentSource *source, VkImage image) {
    if (!source || !image) return 0;
    lock();
    TextureMaterialInstance *instance = source->material.use.instance;
    const Tex *pinned = source->pin ? nvn_texture_pin_attachment(source->pin) : NULL;
    VkMemoryImageHold *raw = !instance && (!source->pin || (pinned && pinned->pub.image == image)) ?
        vk_mem_image_hold_retain_exact(source->raw, image) : NULL;
    int exact = instance ? instance->value.image == image : raw != NULL;
    vk_mem_image_release(raw);
    unlock();
    return exact;
}

int vk_texture_transfer_read_use(const VkTexturePresentSource *source, VkImage image) {
    if (!source || !image) rt_fatal("vk: missing exact transfer read lease");
    if (source->pin) {
        vk_texture_explicit_read_use(source->pin, image);
        return 1;
    }
    if (source->material.use.instance) {
        if (source->material.use.instance->value.image != image) rt_fatal("vk: transfer changed its exact material source");
        vk_texture_use_images(&image, 1);
        return 1;
    }
    return 0;
}

int vk_texture_record_selected_sample_locked(const VkTexturePresentSource *source, VkImage image) {
    if (!source || !image) return 0;
    TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(), 1);
    if (!batch) return 0;
    TextureMaterialInstance *instance = source->material.use.instance;
    if (instance) {
        if (instance->value.image != image) return 0;
        texture_use_insert(&batch->head, batch->buckets, instance, &source->material.use);
        return 1;
    }
    VkMemoryImageHold *held = vk_mem_image_hold_retain_exact(source->raw, image);
    if (!held) return 0;
    if (source->pin) {
        const Tex *entry = nvn_texture_pin_attachment(source->pin);
        if (!entry || entry->pub.image != image) {
            vk_mem_image_release(held);
            return 0;
        }
        texture_use_pin(entry, source->pin);
    }
    texture_native_use_batch(batch, &(TextureNativeUse){.hold = held, .image = image});
    vk_mem_image_release(held);
    return 1;
}

static void tex_image_prepare(const Tex *e, uint64_t size) {
    uint32_t count;
    const RcInterval *source = image_backing_intervals(e, &count);
    resource_image_prepare_mapped((uint64_t)(uintptr_t)e->pub.image, e->pub.addr, size, source, count);
}

static void image_write_prepare_locked(VkImage image, uint64_t addr, uint64_t size) {
    if (!image || !size) return;
    for (const Tex *e = nvn_hm_get(&by_addr, &addr); e; e = e->next_at) {
        if (e->pub.image == image && e->pub.addr == addr && !e->pub.gone) {
            tex_image_prepare(e, size);
            return;
        }
    }
    // A copied image handle is not permission to obtain the mapping currently at its guest address.
    resource_image_prepare((uint64_t)(uintptr_t)image, addr, size);
}

void vk_texture_image_write_prepare_locked(const VkTexImage *image, uint64_t size) {
    if (image) image_write_prepare_locked(image->image, image->addr, size);
}

void vk_texture_image_write_prepare(VkImage image, uint64_t addr, uint64_t size) {
    if (!image || !size) return;
    lock();
    image_write_prepare_locked(image, addr, size);
    unlock();
}

static const VkTexImage *texture_writable(const VkTexImage *img, int prepare_write) {
    if (!img || img->gone || !img->image) return NULL;
    Tex *e = (Tex *)img;
    if (e->material && vk_exec_turn_due()) { tex_deferred = 1; return NULL; }
    texture_registration_source_clear(e);
    e->material_writable = 1;
    if (!content_write_begin(e, 1)) return NULL;
    if (prepare_write) tex_image_prepare(e, e->t.L.size);
    return &e->pub;
}

// Mutable access is a separate operation from lookup: no writable view can capture an immutable shared image.
const VkTexImage *vk_texture_writable_locked(const VkTexImage *img) {
    return texture_writable(img, 1);
}

static const VkTexImage *get_texture_write_mode(const tex_t *t, int prepare_write, int private_output) {
    if (!t || !t->mem) return NULL;
    lock();
    Tex *e = entry_of_mode(t, private_output, NULL);
    const VkTexImage *result = NULL;
    if (e) {
        make_fresh(e);
        if (!tex_deferred) result = texture_writable(&e->pub, prepare_write);
    }
    unlock();
    return result;
}

static const VkTexImage *get_texture_write(const tex_t *t, int prepare_write) {
    return get_texture_write_mode(t, prepare_write, 0);
}

const VkTexImage *vk_texture_get_write(const tex_t *t) {
    return get_texture_write(t, 1);
}

static Tex *pinned_writable(const tex_t *t) {
    Tex *e = nvn_texture_pin_attachment(t);
    if (!e) return NULL;
    if (!e->pub.image || !e->pub.gpu_owned || e->material)
        rt_fatal("vk: writable binding selected an uncommitted pinned texture");
    if (!e->pin_detached && !mem_backing_current(e->image_host_backing)) destroy_tex(e);
    return e;
}

static void pinned_image_prepare(const Tex *e,VkImage image) {
    uint32_t count;
    const RcInterval *intervals = image_backing_intervals(e, &count);
    resource_image_prepare_pinned((uint64_t)(uintptr_t)image, e->pub.addr, e->t.L.size, intervals, count, e->pin_detached);
}

static void pinned_image_declare(Tex *e,VkImage image,ResourceCommandEffects *effects) {
    if (!e->pin_detached && !mem_backing_current(e->image_host_backing)) destroy_tex(e);
    if (e->pin_detached) {
        // Only ordinary private images get a pin attachment. Their former host backing still retains the
        // history of earlier projected writes, but detached writes affect this native version alone.
        if (e->bound_to || e->image_device_count) rt_fatal("vk: detached pinned texture shares native storage");
        return;
    }
    uint32_t count;
    const RcInterval *intervals = image_backing_intervals(e, &count);
    if (resource_effects_add_pinned_image(effects, (uint64_t)(uintptr_t)image, intervals, count) != RC_REGISTRY_OK)
        rt_fatal("resource effects: could not declare the pinned texture destination");
}

const VkTexImage *vk_texture_get_target(const tex_t *t) {
    lock();
    Tex *e = pinned_writable(t);
    if (e) touch(e);
    unlock();
    // Attachment materialization may initialize or copy preserved contents. The actual draw/clear owns the
    // guest write reservation, which is unnecessary while selecting or loading the attachment.
    return e ? &e->pub : get_texture_write(t, 0);
}

struct VkTextureTargetLoan {
    TexKey key;
    uint64_t serial, size;
    VkTexImage image;
    VkPinnedTextureWrite pinned;
    TextureUseNode material;
    VkMemoryImageHold *raw;
    int materialized;
    int private_backing;
};

// The ordered pass can borrow an already writable ordinary image without calling make_fresh or beginning COW.
// A binding to a writable pool alias still needs the existing compatibility resolver and its pool obligations.
static int target_loan_ready(const Tex *e, uint64_t serial, uint64_t size, int pinned, int materialized) {
    return e && e->t.serial == serial && e->t.L.size == size && e->pub.image && !e->pub.gone &&
        (e->pub.gpu_owned || (materialized && e->material_writable)) &&
        (e->pub.type == VK_IMAGE_TYPE_2D || materialized) && (!e->material || materialized) &&
        (e->alloc || (materialized && e->bound_to)) &&
        ((!e->pub.block_views && !e->bound_to && !e->image_device_count) || materialized) &&
        (pinned || (!e->released && !e->superseded &&
        (!e->image_host_backing || mem_backing_current(e->image_host_backing))));
}

VkTextureTargetLoan *vk_texture_target_loan(const tex_t *t, VkImage expected, int materialized) {
    if (!t || !t->mem) return NULL;
    lock();
    TexKey key;
    make_key(t, &key);
    const Tex *pinned = nvn_texture_pin_attachment(t);
    const Tex *e = pinned ? pinned : nvn_hm_get(&by_key, &key);
    VkTextureTargetLoan *loan = NULL;
    if (target_loan_ready(e, t->serial, t->L.size, pinned != NULL, materialized) &&
        (!expected || e->pub.image == expected)) {
        loan = calloc(1, sizeof *loan);
        if (!loan) rt_fatal("vk: exact render target loan allocation failed");
        loan->key = key;
        loan->serial = t->serial;
        loan->size = t->L.size;
        loan->image = e->pub;
        loan->materialized = materialized;
        loan->private_backing = e->alloc && !e->bound_to && !e->image_device_count;
        if (pinned) {
            const tex_t *pin = nvn_texture_pin_retain_attachment(t->serial, e);
            if (pin != t) rt_fatal("vk: exact render target could not retain the selected pin");
            loan->pinned = (VkPinnedTextureWrite){pin, e->pub.image};
        } else {
            TextureMaterialInstance *instance = content_use_image_find(e->pub.image);
            if (!instance) loan->raw = vk_mem_image_hold(e->pub.image);
            else if (texture_use_retain_instance(&loan->material, instance, NULL) != RC_LIFETIME_OK)
                rt_fatal("vk: exact render target could not retain the selected material instance");
        }
    }
    unlock();
    return loan;
}

const VkTexImage *vk_texture_target_loan_image(const VkTextureTargetLoan *loan) {
    return &loan->image;
}

int vk_texture_target_loan_current(const VkTextureTargetLoan *loan) {
    lock();
    const Tex *e = loan->pinned.pin ? nvn_texture_pin_attachment(loan->pinned.pin) : nvn_hm_get(&by_key, &loan->key);
    int current = target_loan_ready(e, loan->serial, loan->size, loan->pinned.pin != NULL, loan->materialized) &&
        e->pub.image == loan->image.image && e->pub.fb_learned == loan->image.fb_learned;
    unlock();
    return current;
}

static int image_alias_guest_mapping_current(uint64_t address, uint64_t bytes, const RcInterval *expected, uint32_t count);

int vk_texture_target_loan_backing_current(const VkTextureTargetLoan *loan,
    const RcRegistryImageWriteExtent *expected, uint32_t count) {
    if (!loan || !expected || !count) return 0;
    lock();
    const Tex *entry = loan->pinned.pin ? nvn_texture_pin_attachment(loan->pinned.pin) : nvn_hm_get(&by_key, &loan->key);
    uint32_t available = 0;
    const RcInterval *intervals = NULL;
    if (entry && entry->t.serial == loan->serial && entry->pub.image == loan->image.image) {
        intervals = image_backing_intervals(entry, &available);
        if (entry->image_device_count || entry->image_private_mapping_count) {
            if (!image_alias_guest_mapping_current(entry->pub.addr, entry->t.L.size, intervals, available)) available = 0;
        } else if (!entry->image_host_backing || !mem_backing_current(entry->image_host_backing)) available = 0;
    }
    int current = available == count;
    for (uint32_t i = 0; current && i < count; i++) {
        RcInterval a = expected[i].interval, b = intervals[i];
        current = a.address == b.address && a.mapping == b.mapping && rc_range_equal(a.range,b.range);
    }
    unlock();
    return current;
}

int vk_texture_target_loan_private(const VkTextureTargetLoan *loan) {
    return loan->private_backing;
}

VkPinnedTextureWrite vk_texture_target_loan_take_pin(VkTextureTargetLoan *loan) {
    VkPinnedTextureWrite pinned = loan->pinned;
    loan->pinned = (VkPinnedTextureWrite){0};
    return pinned;
}

void vk_texture_target_loan_release(VkTextureTargetLoan *loan) {
    if (!loan) return;
    vk_texture_pinned_write_release(&loan->pinned);
    TextureMaterialInstance *instance = loan->material.use.instance;
    if (instance) {
        lock();
        texture_use_unlink(&loan->material);
        texture_material_require(texture_material_use_cancel(&loan->material.use));
        texture_uses.nodes--;
        int reclaim = texture_material_instance_defer_ready(instance);
        content_defer_instance(instance);
        unlock();
        if (reclaim) resource_core_budget_progress();
    } else vk_mem_image_release(loan->raw);
    free(loan);
}

int vk_texture_alias_region_transfer(const tex_t *t, const view_t *view, const NVNcopyRegion *region) {
    if (!t || !region || !nvn_gpu_only((uintptr_t)t->mem) || !t->L.size ||
        t->L.size > VK_TEXTURE_ALIAS_MAX_BYTES || region->xoffset < 0 || region->yoffset < 0 || region->zoffset ||
        region->width <= 0 || region->height <= 0 || (int64_t)region->xoffset + region->width > t->d.width ||
        (int64_t)region->yoffset + region->height > t->d.height ||
        t->d.target != NVN_TEXTURE_TARGET_2D || region->depth != 1 || t->d.levels != 1 || t->d.samples > 1 ||
        (view && (view->set_format || (view->set_levels && view->base_level) ||
                  (view->set_layers && view->min_layer)))) return 0;
    TexVkFormat format;
    int bw, bh;
    return nvn_fmt_bpb(t->d.format, &bw, &bh) && bw == 1 && bh == 1 && tex_vk_format(t->d.format, &format) &&
        format.vk == format.ideal && !format.expand_rgb && !format.astc_bw && !format.astc_bc && !format.depth && !format.stencil;
}

int vk_texture_alias_volume_transfer(const tex_t *t, const view_t *view) {
    if (!t || !nvn_gpu_only((uintptr_t)t->mem) || !t->L.size || t->L.size > VK_TEXTURE_ALIAS_MAX_BYTES ||
        t->d.target != NVN_TEXTURE_TARGET_3D || nvn_tex_is_linear(&t->d) ||
        t->d.width <= 0 || t->d.height <= 0 || t->d.depth <= 0 || !t->d.levels || t->d.levels >= 32 ||
        t->L.layers != 1 || t->d.samples > 1 ||
        (view && (view->set_layers || view->set_dsmode ||
                  (view->set_target && view->target != NVN_TEXTURE_TARGET_3D) ||
                  (view->set_format && view->format != t->d.format) ||
                  (view->set_levels && view->base_level >= t->d.levels)))) return 0;
    TexVkFormat format;
    int bw, bh;
    return nvn_fmt_bpb(t->d.format, &bw, &bh) && bw == 1 && bh == 1 &&
        tex_vk_format(t->d.format, &format) && format.vk == format.ideal &&
        !format.expand_rgb && !format.astc_bw && !format.astc_bc && !format.depth && !format.stencil;
}

static VkFormat alias_depth_format(int format) {
    switch (format) {
    case NVN_FORMAT_DEPTH16: return VK_FORMAT_D16_UNORM;
    case NVN_FORMAT_DEPTH32F: return VK_FORMAT_D32_SFLOAT;
    default: return VK_FORMAT_UNDEFINED;
    }
}

int vk_texture_alias_depth_attachment_range(const tex_t *t, const view_t *view, VkImageSubresourceRange *range) {
    if (!t || !alias_depth_format(t->d.format) || t->d.samples > 1 || !t->d.levels || t->d.levels >= 32 || !t->L.layers ||
        (t->d.target != NVN_TEXTURE_TARGET_2D && t->d.target != NVN_TEXTURE_TARGET_2D_ARRAY) ||
        !t->L.size || t->L.size > VK_TEXTURE_ALIAS_MAX_BYTES || !nvn_gpu_only((uintptr_t)t->mem)) return 0;
    uint32_t level = view && view->set_levels ? view->base_level : 0;
    uint32_t base = view && view->set_layers ? view->min_layer : 0;
    if (level >= t->d.levels || base >= t->L.layers) return 0;
    uint32_t layers = view && view->set_layers && view->nlayers ? view->nlayers : t->L.layers - base;
    if (layers > t->L.layers - base || (view && ((view->set_format && view->format != t->d.format) ||
        (view->set_target && view->target != t->d.target && (view->target != NVN_TEXTURE_TARGET_2D || layers != 1)) ||
        (view->set_dsmode && view->dsmode != NVN_TEXTURE_DEPTH_STENCIL_MODE_DEPTH)))) return 0;
    *range = (VkImageSubresourceRange){VK_IMAGE_ASPECT_DEPTH_BIT, level, 1, base, layers};
    return 1;
}

int vk_texture_alias_attachment_range(const tex_t *t, const view_t *view, int depth,
                                      VkImageSubresourceRange *range) {
    if (depth) return vk_texture_alias_depth_attachment_range(t, view, range);
    if (!t || !nvn_gpu_only((uintptr_t)t->mem) || !t->L.size || t->L.size > VK_TEXTURE_ALIAS_MAX_BYTES ||
        t->d.samples > 1 || !t->d.levels || t->d.levels >= 32 || !t->L.layers) return 0;
    switch (t->d.target) {
    case NVN_TEXTURE_TARGET_2D: case NVN_TEXTURE_TARGET_2D_ARRAY:
    case NVN_TEXTURE_TARGET_CUBEMAP: case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: break;
    default: return 0;
    }
    TexVkFormat format;
    int bw, bh;
    if (!nvn_fmt_bpb(t->d.format, &bw, &bh) || bw != 1 || bh != 1 || !tex_vk_format(t->d.format, &format) ||
        format.vk != format.ideal || format.expand_rgb || format.astc_bw || format.astc_bc ||
        format.depth || format.stencil) return 0;
    const uint32_t level = view && view->set_levels ? view->base_level : 0;
    const uint32_t base = view && view->set_layers ? view->min_layer : 0;
    if (level >= t->d.levels || base >= t->L.layers) return 0;
    const uint32_t layers = view && view->set_layers && view->nlayers ? view->nlayers : t->L.layers - base;
    if (layers > t->L.layers - base || (view && ((view->set_format && view->format != t->d.format) ||
        (view->set_target && view->target != t->d.target && view->target != NVN_TEXTURE_TARGET_2D_ARRAY &&
            (view->target != NVN_TEXTURE_TARGET_2D || layers != 1)) ||
        (view->set_dsmode && view->dsmode != NVN_TEXTURE_DEPTH_STENCIL_MODE_DEPTH)))) return 0;
    *range = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, level, 1, base, layers};
    return 1;
}

int vk_texture_alias_depth_clear_candidate(const tex_t *t) {
    return t && alias_depth_format(t->d.format) && t->d.target == NVN_TEXTURE_TARGET_2D &&
        t->d.levels == 1 && t->d.samples <= 1 && t->L.size && t->L.size <= VK_TEXTURE_ALIAS_MAX_BYTES &&
        nvn_gpu_only((uintptr_t)t->mem);
}

int vk_texture_alias_depth_transfer(const tex_t *t, const view_t *view, const NVNcopyRegion *box) {
    return vk_texture_alias_depth_clear_candidate(t) && t->L.layers == 1 &&
        vk_texture_attachment_base_view(t, view) && box && box->depth == 1 && !box->zoffset &&
        box->xoffset >= 0 && box->yoffset >= 0 && box->width > 0 && box->height > 0 &&
        (int64_t)box->xoffset + box->width <= t->d.width && (int64_t)box->yoffset + box->height <= t->d.height;
}

int vk_texture_alias_depth_clear_bound(const tex_t *t) {
    TexKey key;
    make_key(t, &key);
    lock();
    const Tex *entry = nvn_texture_pin_attachment(t);
    if (!entry) entry = nvn_hm_get(&by_key, &key);
    int bound = entry && entry->t.serial == t->serial && entry->pub.image && !entry->pub.gone && entry->bound_to;
    unlock();
    return bound;
}

const VkTexImage *vk_texture_get_alias_transfer_write(const tex_t *t) {
    // Transfer writes are independent of the old pixels. Only the actually emitted box contributes to
    // guest contents; a future read that spans other producers must acquire their exact coverage.
    return get_texture_write_mode(t, 1, 1);
}

const VkTexImage *vk_texture_get_transfer_write(const tex_t *t) {
    if (!t) return NULL;
    lock();
    Tex *e = pinned_writable(t);
    if (e) {
        pinned_image_prepare(e, e->pub.image);
        touch(e);
        unlock();
        return &e->pub;
    }
    unlock();
    return vk_texture_get_write(t);
}

// A direct attachment can be resolved once and used by many commands in one pass. The receipt names the actual
// selected texture pin and native image even if its live address projection disappears while recording the pass.
void vk_texture_pinned_write_capture(const tex_t *t, VkImage image, VkPinnedTextureWrite *out) {
    if (!t || !image) return;
    lock();
    Tex *e = pinned_writable(t);
    if (e) {
        if (out->pin || e->pub.image != image) rt_fatal("vk: pinned target differs from the selected native image");
        out->pin = nvn_texture_pin_retain_attachment(t->serial, e);
        if (out->pin != t) rt_fatal("vk: could not retain the selected pinned target");
        out->image = image;
    }
    unlock();
}

void vk_texture_pinned_write_release(VkPinnedTextureWrite *capture) {
    nvn_texture_pin_release(capture->pin);
    *capture = (VkPinnedTextureWrite){0};
}

int vk_texture_pinned_write_matches_locked(const VkPinnedTextureWrite *capture, VkImage image) {
    const Tex *e = nvn_texture_pin_attachment(capture->pin);
    return e && image && capture->image == image && e->pub.image == image && !e->pub.gone;
}

static Tex *pinned_write_entry(const VkPinnedTextureWrite *capture) {
    Tex *e = pinned_writable(capture->pin);
    if (!e || e->pub.image != capture->image)
        rt_fatal("vk: captured pinned texture no longer owns its selected image");
    return e;
}

void vk_texture_pinned_write_use(const VkPinnedTextureWrite *capture) {
    lock();
    texture_use_pin(pinned_write_entry(capture), capture->pin);
    unlock();
}

void vk_texture_pinned_write_prepare(const VkPinnedTextureWrite *capture) {
    lock();
    const Tex *e = pinned_write_entry(capture);
    pinned_image_prepare(e, capture->image);
    unlock();
}

int vk_texture_declare_pin_write(const tex_t *t, ResourceCommandEffects *effects) {
    lock();
    Tex *e = nvn_texture_pin_attachment(t);
    if (e) pinned_image_declare(e, e->pub.image, effects);
    unlock();
    return e != NULL;
}

void vk_texture_explicit_read_use(const tex_t *t,VkImage image) {
    lock();
    const Tex *e = nvn_texture_pin_attachment(t);
    if (e) {
        if (e->pub.image != image) rt_fatal("vk: explicit copy changed its pinned source");
        texture_use_pin(e, t);
    }
    unlock();
}

// Render targets the CPU reads without NVN's invalidate (vk_texture_write_back_small); small_pending: one may be dirty.
// wb_limit: targets up to this size (bytes) always go back when the CPU waits for a fence, NX2NAVI_WB_FENCE_LIMIT, read
// once. A larger one goes back unless the GPU wrote it in each of the last WB_RUN frames (wb_wanted). wb_trace:
// NX2NAVI_TRACE=gfx, read together with it.
enum { WB_SMALL_DEFAULT = 64 << 10, WB_RUN = 16 };
static int small_pending;
static uint64_t wb_limit = WB_SMALL_DEFAULT;
static int wb_trace;
static int wb_cfg_read;

static void wb_cfg_init(void) {
    if (wb_cfg_read) return;
    int v = cfg_int("NX2NAVI_WB_FENCE_LIMIT");
    wb_limit = v < 0 ? 0 : (uint64_t)v;
    wb_trace = (rt_trace & RT_TRACE_GFX) != 0;
    wb_cfg_read = 1;
    if (wb_limit != WB_SMALL_DEFAULT) rt_log("vk: fence write-back limit %llu bytes", (unsigned long long)wb_limit);
}

// Whether the fence write-back takes a dirty target. A target the GPU draws every frame is scratch the CPU does not
// read: in Hyrule Field three 256x256 RGBA8 targets and a 256x256 RG8 one, which cost 2.7 ms a frame to write back.
// NX2navi's 260x260 RG8 grass maps, which its fire spread reads after a fence wait (#132), are drawn once per change, or
// up to 9 frames in a row while a tile loads.
static int wb_wanted(const Tex *e) { return e->t.L.size <= wb_limit || e->run < WB_RUN; }

static void mark_released(Tex *e) {   // tex_lock held; e is not released
    texture_registration_source_clear(e);
    compatibility_invalidate(e);
    e->upload_mapping = 0;
    flight_ev(e, FLIGHT_TEX_RELEASE, 0, 0);
    if (e->material) texture_material_set_live(e->material, 0);
    e->released = 1;
    if (e->pidx) {
        PEnt *p = &pent[e->pidx - 1];
        if (p->dep) fresh_deps_remove(pool_deps, p->dep);
        p->dep = 0;
        p->ok = 0;
    }
    e->rel_epoch = submit_epoch;
    e->rel_frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    nreleased++;
    rel_append(e);
    n_site[3]++;
    tex_gen_flip(e, 0);
}

// e, in the GPU-only address window, is written by the GPU in frame fr: the entries its storage runs over are
// overwritten (section "Moved render targets", above gwin).
static void overwrite_others(const Tex *e, uint64_t fr) {
    uint64_t lo = e->key.addr, hi = lo + e->t.L.size;
    int released = 0;
    for (int i = gwin_lower(lo > gwin_span ? lo - gwin_span : 0); i < ngwin && gwin[i]->key.addr < hi; i++) {
        Tex *q = gwin[i];
        uint64_t qlo = q->key.addr, qhi = qlo + q->t.L.size;
        if (q->overwritten || qlo == lo || qhi <= lo || (lo >= qlo && hi <= qhi)) continue;
        if (fr - q->gw_frame < OVERWRITE_FRAMES) continue;
        q->overwritten = 1, q->ow_frame = fr;
        n_overwritten++;
        if (!q->released) mark_released(q), released = 1;
    }
    if (released) sweep_released();
}

// The writable image has already been prepared. Do not refresh it here: when called after command recording that
// could replace the destination or upload old CPU bytes over the GPU result that the command will produce.
static void gpu_written_prepared(Tex *e) {
    texture_registration_source_clear(e);
    e->native_write = vk_exec_resource_position();
    bound_alias_forget(e);
    if (!++e->content_revision) rt_fatal("vk: texture content revision exhausted");
    resource_image_written((uint64_t)(uintptr_t)e->pub.image, e->pub.addr);
    vk_exec_frame_written(&e->t);
    content_image_forget(e);
    uint64_t now = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    e->gw_frame = now;
    if (e->scan_frame != now + 1 && nvn_gpu_only(e->key.addr)) {   // once per frame and entry
        e->scan_frame = now + 1;
        overwrite_others(e, now);
    }
    pool_gpu_owned(e);
    e->pub.gpu_owned = 1;
    e->chash_ok = 0;   // the image now holds the GPU's content: matching storage bytes no longer mean "unchanged"
    e->upload_mapping = 0;
    if (e->pub.skip) {   // texture detail leaves out what the GPU can write (detail_skip); said if it ever does
        static volatile int32_t n_skip_written;
        log_limited(&n_skip_written, "texture %#llx (fmt %#x %ux%u), made without its top %u levels, was written by "
                    "the GPU: its levels are not the game's", (unsigned long long)e->pub.addr, e->t.d.format,
                    e->t.d.width, e->t.d.height, e->pub.skip);
    }
    uint64_t f = vk_exec_recording_fence();
    if (f > e->wr_fence) e->wr_fence = f;
    if (e->pub.mirrored) {
        e->gpu_dirty = 1;
        storage_rewritten(e, 0, &e->gpu_gen);   // CPU writes up to here are older than this render
        if (wb_exact < 0) wb_exact = cfg_bool("NX2NAVI_WB_EXACT");
        if (wb_exact && !e->snap && e->t.L.size <= SNAP_MAX && fills_no_page(e) && !(e->snap = malloc(SNAP_MAX)))
            rt_fatal("vk: out of memory for a texture's storage copy");
        if (e->snap) {
            if (!e->pin_owned) memcpy(e->snap, (const void *)(uintptr_t)e->pub.addr, e->t.L.size);
            else if (mem_backing_read_hold(e->image_host_backing)) {
                memcpy(e->snap, (const void *)(uintptr_t)e->pub.addr, e->t.L.size);
                mem_read_release();
            } else {
                free(e->snap);
                e->snap = NULL;
            }
        }
        e->gpu_seq = ++gpu_writes;
        e->gpu_fence = vk_exec_recording_fence();
        uint64_t fr = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
        if (fr != e->run_frame || !e->run) {
            e->run = fr == e->run_frame + 1 && e->run ? (uint8_t)(e->run < WB_RUN ? e->run + 1 : WB_RUN) : 1;
            e->run_frame = fr;
        }
        wb_cfg_init();
        if (wb_wanted(e)) __atomic_store_n(&small_pending, 1, __ATOMIC_RELEASE);
    }
    // Nonmirrored CPU-address images also exclude overlapping stale CPU material reuse. Only mirrored dirty
    // images enter the write-back path; all CPU-address GPU owners participate in the authority overlap index.
    own_add(e);
    image_bound_written(e);
}

typedef struct {
    TextureMaterial *previous;
    TextureRecoveryCopy copy;
    VkPreparedStaging staging;
    RcBudgetTicket workspace;
    TextureSourceStamp stamp;
    RcRegistryPosition read;
    uint32_t proof_count;
    TextureSourceAuthority proofs[];
} TextureWriteCpuSeed;

typedef struct {
    RcRegistryPosition read;
    uint64_t pool, registration;
    int logical, native, has_view;
    view_t view;
} TextureWriteStorageSelection;

struct VkTextureWriteTarget {
    Tex *entry;
    const tex_t *pin;
    TextureMaterialUse source_use;
    TextureMaterialResidency source;
    VkTextureRestore *seed;
    TextureWriteCpuSeed *cpu_seed;
    ImgKey key;
    VmaAllocation allocation;
    VkImage image, selected;
    uint64_t bytes, revision;
    uint64_t host_seed_upload;
    int seeded, viewed, bound;
    TextureWriteStorageSelection storage;
};

static int write_target_storage_current_locked(const VkTextureWriteTarget *target);

// An exact retained recipe can seed a private destination. Lossy representations, scaled targets and
// unresolved storage aliases need a different writer contract.
static int write_target_material_candidate(const Tex *e, int allow_cold) {
    if (!e || e->released || !e->material || !e->material->ready ||
        e->material->resident.image != e->pub.image ||
        !e->image_host_backing || e->bound_to || e->pub.type != VK_IMAGE_TYPE_2D ||
        e->pub.aspect != VK_IMAGE_ASPECT_COLOR_BIT || e->pub.samples != 1 || e->pub.scale > 1 ||
        e->f.vk != e->f.ideal || e->f.expand_rgb || e->f.astc_bw || format_compressed(e->f.vk) ||
        !content_image_eligible(e)) return 0;
    return e->pub.image ? e->uploaded : allow_cold && e->material->provider;
}

static Tex *write_target_candidate(const tex_t *t, int allow_cold) {
    Tex *e = nvn_texture_pin_attachment(t);
    if (e) return e->pub.image && e->pub.gpu_owned ? e : NULL;
    TexKey key;
    make_key(t, &key);
    e = nvn_hm_get(&by_key, &key);
    return e && e->t.serial == t->serial && write_target_material_candidate(e, allow_cold) ? e : NULL;
}

static int write_target_shape(const tex_t *t, VkTexImage *out, int allow_cold) {
    if (!t || !t->mem) return 0;
    lock();
    const Tex *e = write_target_candidate(t, allow_cold);
    if (e) *out = e->pub;
    unlock();
    return e != NULL;
}

int vk_texture_write_target_shape(const tex_t *t, VkTexImage *out) {
    return write_target_shape(t, out, 0);
}

int vk_texture_write_target_restore_shape(const tex_t *t, VkTexImage *out) {
    return write_target_shape(t, out, 1);
}

static TextureWriteCpuSeed *write_target_capture_cpu(Tex *e, const TextureSourceObservation *observation) {
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read) || !e->source_canonical || !e->source_mapping || !source_private_sample(e) ||
        e->source_blocked || !texture_source_stamp_valid(&observation->stamp)) return NULL;
    TextureRecoveryCopy copy = {0};
    if (!recovery_copy_layout(e, &copy)) return NULL;
    const TextureSourceMapping *mapping = e->source_mapping;
    const uint32_t count = mapping->count;
    if (!count || (size_t)count > (SIZE_MAX - sizeof(TextureWriteCpuSeed)) / sizeof *mapping->observed) return NULL;
    TextureWriteCpuSeed *seed = calloc(1, sizeof *seed + count * sizeof *seed->proofs);
    if (!seed) return NULL;
    *seed = (TextureWriteCpuSeed){.previous = e->material, .copy = copy, .stamp = observation->stamp,
        .read = read, .proof_count = count};
    memcpy(seed->proofs, mapping->observed, count * sizeof *seed->proofs);
    return seed;
}

static int write_target_capture(const tex_t *t, const VkTexImage *shape, VkTextureWriteTarget **out,
                                int cpu_allowed, Tex *selected) {
    lock();
    Tex *e = selected ? selected : write_target_candidate(t, !shape->image);
    if (!e || e->pub.image != shape->image) { unlock(); return -1; }
    uint32_t count;
    image_backing_intervals(e, &count);
    if (!count) { unlock(); return 0; }
    VkTextureWriteTarget *target = calloc(1, sizeof *target);
    if (!target) rt_fatal("vk: required image write preparation record allocation failed");
    if (!e->pin_owned) {
        int exact = 0;
        if (mem_backing_current(e->image_host_backing)) {
            if (!e->pub.image) {
                target->seed = restore_capture_locked(e, t->serial);
                exact = target->seed != NULL;
            } else {
                TextureSourceObservation observed;
                const int source = source_observe(e, &e->source_stamp, &observed);
                if (source == TEX_SOURCE_CLEAN)
                    exact = texture_material_use_begin(e->material, &target->source_use) == RC_LIFETIME_OK;
                else if (cpu_allowed) {
                    target->cpu_seed = write_target_capture_cpu(e, &observed);
                    exact = target->cpu_seed != NULL;
                }
                if (selected && (!e->source_canonical || !e->source_mapping || !source_mapping_domain_current(e)))
                    exact = 0;
            }
        }
        if (!exact || !nvn_texture_pin_attach(t, e, pin_owner_release)) {
            if (target->source_use.instance)
                texture_material_require(texture_material_use_cancel(&target->source_use));
            vk_texture_restore_cancel(target->seed);
            free(target->cpu_seed);
            free(target);
            unlock();
            return 0;
        }
        e->pin_owned = 1;
        e->pending_write = target;
        if (target->source_use.instance) target->source = target->source_use.instance->value;
        target->key = e->material->key;
    }
    target->entry = e;
    target->selected = shape->image;
    target->pin = nvn_texture_pin_retain_attachment(t->serial, e);
    if (target->pin != t) rt_fatal("vk: image write target lost its exact texture pin");
    target->revision = e->content_revision;
    *out = target;
    unlock();
    return 1;
}

int vk_texture_write_target_capture(const tex_t *t, const VkTexImage *shape, VkTextureWriteTarget **out) {
    return write_target_capture(t, shape, out, 0, NULL);
}

static int write_target_cpu_current(const VkTextureWriteTarget *target) {
    const Tex *e = target->entry;
    const TextureWriteCpuSeed *cpu = target->cpu_seed;
    return e->pending_write == target && e->material == cpu->previous && !e->pin_detached &&
        !rc_registry_position_compare(cpu->read, vk_exec_resource_position()) && mem_backing_current(e->image_host_backing) &&
        mem_mapping_range_unchanged(e->pub.addr, e->t.L.size, cpu->stamp.mapping) &&
        mem_protection_range_unchanged(e->pub.addr, e->t.L.size, cpu->stamp.protection);
}

static int write_target_current_locked(const VkTextureWriteTarget *target) {
    const Tex *e = target->entry;
    if (!e->pin_owned || e->pub.gone || e->content_revision != target->revision) return 0;
    if (target->storage.registration && !write_target_storage_current_locked(target)) return 0;
    if (target->cpu_seed) return write_target_cpu_current(target);
    // The receipt independently holds the COW source even if pressure detaches the current residency.
    const TextureMaterial *prior = target->seed ? target->seed->material :
        target->source_use.instance ? target->source_use.instance->material : NULL;
    if (prior) return e->pending_write == target && e->material == prior;
    return !e->pending_write && e->pub.image == target->selected && !e->material;
}

int vk_texture_write_target_current(const VkTextureWriteTarget *target) {
    lock();
    int current = write_target_current_locked(target);
    unlock();
    return current;
}

static void write_target_cpu_rollback(TextureWriteCpuSeed *seed) {
    if (!seed) return;
    vk_staging_prepare_cancel(&seed->staging);
    if (seed->copy.regions) {
        resource_core_budget_retire(&seed->workspace);
        free(seed->copy.regions);
        resource_core_budget_destroyed(&seed->workspace);
    } else if (seed->workspace.token.ledger) resource_core_budget_cancel(&seed->workspace);
    seed->workspace = (RcBudgetTicket){0};
    seed->copy.regions = NULL;
    seed->copy.scratch = NULL;
}

static VkResult write_target_cpu_peak(TextureWriteCpuSeed *seed, RcAdmissionVector *peak) {
    RcAdmissionVector staging;
    VkResult result = vk_staging_prepare_plan(seed->copy.bytes, &seed->staging, &staging);
    if (result != VK_SUCCESS) return result;
    RcAdmissionVector workspace = {0};
    workspace.amount[RC_BUDGET_RAM] = workspace.amount[RC_BUDGET_COMMIT] = seed->copy.workspace;
    return restore_peak_add(peak, &staging) && restore_peak_add(peak, &workspace) ?
        VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}

static VkResult write_target_cpu_stage(VkTextureWriteTarget *target, RcBudgetTicket *peak) {
    TextureWriteCpuSeed *seed = target->cpu_seed;
    VkResult result = vk_staging_prepare_allocate(&seed->staging, peak, 1);
    if (result != VK_SUCCESS) return result;
    RcAdmissionVector workspace = {0};
    workspace.amount[RC_BUDGET_RAM] = workspace.amount[RC_BUDGET_COMMIT] = seed->copy.workspace;
    if (resource_core_budget_split(peak, &workspace, RC_BUDGET_TEXTURE, &seed->workspace) != RC_ADMISSION_OK)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    seed->copy.regions = malloc(seed->copy.workspace);
    if (!seed->copy.regions) return VK_ERROR_OUT_OF_HOST_MEMORY;
    if (resource_core_budget_materialize(&seed->workspace, &workspace) != RC_ADMISSION_OK) {
        free(seed->copy.regions);
        seed->copy.regions = NULL;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    seed->copy.scratch = (uint8_t *)(seed->copy.regions + seed->copy.count);
    lock();
    Tex *e = target->entry;
    TextureSourceObservation observed;
    int exact = write_target_current_locked(target) && recovery_copy_layout(e, &seed->copy);
    if (exact) {
        source_observe(e, NULL, &observed);
        const TextureSourceMapping *mapping = e->source_mapping;
        exact = !e->source_blocked && source_stamp_equal(&seed->stamp, &observed.stamp) &&
            mapping && mapping->count == seed->proof_count;
        for (uint32_t i = 0; exact && i < seed->proof_count; ++i)
            exact = texture_authority_same(&seed->proofs[i], &mapping->observed[i]);
        exact = exact && source_snapshot_hold(e);
    }
    if (exact) {
        Tex recipe = {.t = e->t, .f = e->f, .source_copy = e->t.mem};
        int copied = recovery_copy_fill(&recipe, &seed->copy, seed->staging.map);
        mem_read_release();
        int verified = source_snapshot_verify(e, &observed.stamp, seed->proofs);
        exact = copied && verified;
    }
    unlock();
    if (!exact) return VK_ERROR_INITIALIZATION_FAILED;
    return vmaFlushAllocation(vk_ctx()->vma, seed->staging.allocation, 0, seed->copy.bytes);
}

static void write_target_cpu_destroy(TextureWriteCpuSeed **source) {
    TextureWriteCpuSeed *seed = *source;
    if (!seed) return;
    write_target_cpu_rollback(seed);
    free(seed);
    *source = NULL;
}

static uint64_t storage_cpu_seeded;
uint64_t vk_texture_probe_storage_cpu_seeds(void) {
    return __atomic_load_n(&storage_cpu_seeded, __ATOMIC_ACQUIRE);
}

static void write_target_cpu_record(VkTextureWriteTarget *target, VkCommandBuffer cb) {
    TextureWriteCpuSeed *seed = target->cpu_seed;
    // Even an open graphics pass can use this immutable pre-effect capture. Only its upload
    // batch sees the native buffer transfer and layout transition.
    const int separate = !vk_upload_recording_sequence(cb);
    if (separate) cb = vk_upload_begin();
    target->host_seed_upload = vk_upload_recording_sequence(cb);
    VkBuffer staging = vk_staging_prepare_record(cb, &seed->staging);
    const Tex *e = target->entry;
    Tex recipe = {.t = e->t, .pub = e->pub, .f = e->f, .ik = target->key};
    recipe.pub.image = target->image;
    init_image(&recipe, cb);
    barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    vkCmdCopyBufferToImage(cb, staging, target->image, VK_IMAGE_LAYOUT_GENERAL, seed->copy.count, seed->copy.regions);
    barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
    target->seeded = 1;
    if (separate) vk_upload_end();
    __atomic_fetch_add(&storage_cpu_seeded, 1, __ATOMIC_RELAXED);
}

int vk_texture_write_target_needs_allocation(const VkTextureWriteTarget *target) {
    return target->seed || target->cpu_seed || target->source_use.instance;
}

static VkTextureRestore *write_target_seed(const VkTextureWriteTarget *target) {
    return target->seed;
}

static void write_target_seed_recorded(VkTextureWriteTarget *target) {
    target->seeded = 1;
}

static VkImage write_target_allocation(const VkTextureWriteTarget *target) {
    return target->image;
}

static VkImageCreateInfo write_target_image_info(const VkTextureWriteTarget *target) {
    const ImgKey *k = &target->key;
    return (VkImageCreateInfo){.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = k->flags,
        .imageType = (VkImageType)k->type, .format = (VkFormat)k->format, .extent = {k->w, k->h, k->d},
        .mipLevels = k->levels, .arrayLayers = k->layers, .samples = (VkSampleCountFlagBits)k->samples,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = k->usage, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
}

static VkResult write_target_create(VkTextureWriteTarget *target, const VkImageCreateInfo *info,
                                    const VmaAllocationCreateInfo *placement, const RcVmaRequest *request,
                                    RcAdmissionStatus *admission) {
    VmaAllocationInfo actual;
    VkResult result = resource_core_vma_create_image(request, vk_ctx()->vma, info, placement,
                                                     &target->image, &target->allocation, &actual, admission);
    if (result == VK_SUCCESS) target->bytes = actual.size;
    return result;
}

static void write_target_release_allocation(VkTextureWriteTarget *target) {
    if (!target->image) return;
    if (target->viewed) {
        lock();
        vk_exec_image_gone(target->image);
        unlock();
    }
    if (target->seeded || target->viewed) vk_defer_image(target->image, target->allocation);
    else resource_core_vma_destroy_image(vk_ctx()->vma, target->image, target->allocation);
    target->image = VK_NULL_HANDLE;
    target->allocation = NULL;
    target->bytes = 0;
}

VkResult vk_texture_write_target_allocate(VkTextureWriteTarget *target, RcVmaDependency *dependency) {
    *dependency = (RcVmaDependency){0};
    if (target->image) return VK_SUCCESS;
    if (target->seed) return VK_ERROR_INITIALIZATION_FAILED; // Its restore owner admits the placement and the seed together.
    if (!target->source_use.instance) return VK_SUCCESS;
    VkImageCreateInfo ci = write_target_image_info(target);
    RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = 1, .dependency = dependency};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkCtx *c = vk_ctx();
    VmaAllocationInfo actual;
    // The ordinary texture provider uses raw VMA suballocation to avoid a driver's preferred dedicated allocation.
    // Take a compatible committed block if available. The shared required admission owns any incremental growth.
    target->image = suballoc_image_try(c, &ci, &target->allocation, SUBALLOC_MAX,
                                      VMA_ALLOCATION_CREATE_NEVER_ALLOCATE_BIT, 1);
    if (target->image) {
        vmaGetAllocationInfo(c->vma, target->allocation, &actual);
        target->bytes = actual.size;
        return VK_SUCCESS;
    }
    return write_target_create(target, &ci, &ai, &request, NULL);
}

static int write_targets_disjoint(const Tex *entry, const Tex *peer) {
    RcSourceRange a = {1, entry->pub.addr, entry->t.L.size};
    RcSourceRange b = {1, peer->pub.addr, peer->t.L.size};
    if (!rc_range_valid(a) || !rc_range_valid(b) || rc_range_overlap(a, b)) return 0;
    uint32_t na, nb;
    const RcInterval *ma = image_backing_intervals(entry, &na);
    const RcInterval *mb = image_backing_intervals(peer, &nb);
    if (!na || !nb) return 0;
    for (uint32_t i = 0; i < na; i++)
        for (uint32_t j = 0; j < nb; j++)
            if (rc_range_overlap(ma[i].range, mb[j].range)) return 0;
    return 1;
}

int vk_texture_write_plan_independent(const VkTextureWritePlan *plan) {
    lock();
    int valid = 1;
    for (uint32_t i = 0; valid && i < plan->count; i++)
        for (uint32_t j = 0; valid && j < i; j++)
            valid = write_targets_disjoint(plan->targets[i]->entry, plan->targets[j]->entry);
    unlock();
    return valid;
}

int vk_texture_write_plan_disjoint_pin(const VkTextureWritePlan *plan, const VkPinnedTextureWrite *other) {
    lock();
    const Tex *peer = nvn_texture_pin_attachment(other->pin);
    int valid = peer && peer->pub.image == other->image && !peer->pub.gone;
    for (uint32_t i = 0; valid && i < plan->count; i++)
        valid = write_targets_disjoint(plan->targets[i]->entry, peer);
    unlock();
    return valid;
}

RcRegistryResult vk_texture_write_compare_input(const VkTextureWriteTarget *target, const VkPinnedTextureWrite *pin,
    const RcInterval *input, uint32_t input_count, RcInterval *overlap) {
    if (overlap) *overlap = (RcInterval){0};
    if (comparison_probe.enabled) {
        comparison_probe.output = !input || !input_count ? "material-input-missing-before-current" : "material-unvalidated";
        if (target) {
            comparison_probe.output_registration = target->storage.registration;
            comparison_probe.output_selected_serial = target->entry->t.serial;
        }
    }
    if ((target != NULL) == (pin != NULL) || !input || !input_count) return RC_REGISTRY_INVALID;
    lock();
    const Tex *entry = NULL;
    if (target && write_target_current_locked(target)) entry = target->entry;
    if (pin && pin->pin && vk_texture_pinned_write_matches_locked(pin, pin->image))
        entry = nvn_texture_pin_attachment(pin->pin);
    uint32_t count = 0;
    const RcInterval *written = NULL;
    if (entry && !entry->bound_to && !entry->image_device_count && entry->image_host_backing &&
        mem_backing_current(entry->image_host_backing)) written = image_backing_intervals(entry, &count);
    RcRegistryResult result = !entry ? RC_REGISTRY_STALE : written && count ? RC_REGISTRY_OK : RC_REGISTRY_UNSUPPORTED;
    if (comparison_probe.enabled) {
        comparison_probe.current = !!entry;
        comparison_probe.written = written;
        comparison_probe.written_count = count;
        comparison_probe.output = !entry ? "material-stale" : !written || !count ? "material-vector-missing" : "material-vector";
    }
    for (uint32_t i = 0; result == RC_REGISTRY_OK && i < count; ++i)
        for (uint32_t j = 0; j < input_count; ++j) {
            if (!rc_range_overlap(written[i].range, input[j].range)) continue;
            if (overlap) *overlap = written[i];
            if (comparison_probe.enabled) {
                comparison_probe.overlap_input = (int)j;
                comparison_probe.overlap_output = (int)i;
            }
            result = RC_REGISTRY_BLOCKED;
            break;
        }
    unlock();
    return result;
}

int vk_texture_write_disjoint_input(const VkTextureWriteTarget *target, const VkPinnedTextureWrite *pin,
                                    const RcInterval *input, uint32_t input_count) {
    return vk_texture_write_compare_input(target, pin, input, input_count, NULL) == RC_REGISTRY_OK;
}

VkResult vk_texture_write_plan_allocate(const VkTextureWritePlan *plan, RcVmaDependency *dependency) {
    *dependency = (RcVmaDependency){0};
    if (!plan->count) return VK_SUCCESS;
    if (plan->count == 1 && !plan->targets[0]->cpu_seed)
        return vk_texture_write_target_allocate(plan->targets[0], dependency);
    if (plan->targets[0]->image) return VK_SUCCESS; // the prior attempt admitted all placements together
    struct {
        VkImageCreateInfo image;
        VmaAllocationCreateInfo placement;
    } placements[plan->count];
    VmaAllocationCreateInfo settings = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    RcVmaDependency native;
    RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = 1, .dependency = &native};
    dependency->can_reuse = 1;
    for (uint32_t i = 0; i < plan->count; i++) {
        placements[i].image = write_target_image_info(plan->targets[i]);
        RcAdmissionVector peak;
        VkResult result = resource_core_vma_image_peak(&request, &placements[i].image, &settings,
                                                        &placements[i].placement, &peak);
        if (result != VK_SUCCESS) return result;
        if (!restore_peak_add(&dependency->peak, &peak)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        if (plan->targets[i]->cpu_seed) {
            result = write_target_cpu_peak(plan->targets[i]->cpu_seed, &dependency->peak);
            if (result != VK_SUCCESS) return result;
            dependency->can_reuse = 0;
        }
        dependency->can_reuse = dependency->can_reuse && native.can_reuse &&
            restore_peak_add(&dependency->reuse, &native.reuse);
        if (!i) {
            dependency->memory_type = native.memory_type;
            dependency->released = native.released;
        }
    }
    dependency->selected = 1;
    resource_core_budget_readiness(1, &dependency->before);
    RcBudgetTicket peak_ticket = {0};
    RcAdmissionStatus status = resource_core_budget_reserve(RC_BUDGET_TEXTURE, 1, &dependency->peak, &peak_ticket);
    int reuse_only = 0;
    if (status == RC_ADMISSION_REFUSED && dependency->can_reuse) {
        int working_set = 0;
        for (uint32_t d = 0; d < RC_ADMISSION_MAX_DOMAINS; d++) working_set |= dependency->reuse.amount[d] != 0;
        status = working_set ? resource_core_budget_reserve(RC_BUDGET_TEXTURE, 1, &dependency->reuse, &peak_ticket)
                             : RC_ADMISSION_OK;
        reuse_only = status == RC_ADMISSION_OK;
        dependency->reuse_unattempted = !reuse_only;
    }
    if (status != RC_ADMISSION_OK)
        return status == RC_ADMISSION_REFUSED || status == RC_ADMISSION_NO_RECORDS ? VK_NOT_READY : VK_ERROR_INITIALIZATION_FAILED;
    request.peak_ticket = peak_ticket.token.ledger ? &peak_ticket : NULL;
    VkResult result = VK_SUCCESS;
    uint32_t created = 0;
    for (; created < plan->count; created++) {
        if (reuse_only) placements[created].placement.flags |= VMA_ALLOCATION_CREATE_NEVER_ALLOCATE_BIT;
        result = write_target_create(plan->targets[created], &placements[created].image, &placements[created].placement,
                                     &request, &status);
        if (result != VK_SUCCESS) break;
    }
    for (uint32_t i = 0; result == VK_SUCCESS && i < plan->count; ++i)
        if (plan->targets[i]->cpu_seed) result = write_target_cpu_stage(plan->targets[i], &peak_ticket);
    if (peak_ticket.token.ledger && resource_core_budget_cancel(&peak_ticket) != RC_ADMISSION_OK)
        rt_fatal("vk: compound storage preparation lost its placement reservation");
    if (result == VK_SUCCESS) return result;
    if (native.selected) {
        dependency->memory_type = native.memory_type;
        dependency->released = native.released;
        dependency->owner_full = native.owner_full ? plan->count : 0;
    }
    for (uint32_t i = 0; i < created; i++) {
        write_target_cpu_rollback(plan->targets[i]->cpu_seed);
        write_target_release_allocation(plan->targets[i]);
    }
    if (created) resource_core_vma_dependency_rebase(dependency, 1);
    if (status == RC_ADMISSION_NO_RECORDS && !dependency->owner_full) return VK_ERROR_TOO_MANY_OBJECTS;
    return reuse_only && result == VK_ERROR_OUT_OF_DEVICE_MEMORY ? VK_NOT_READY : result;
}

VkImage vk_texture_write_target_prepared_image(const VkTextureWriteTarget *target) {
    return target->image;
}

void vk_texture_write_target_viewed(VkTextureWriteTarget *target) {
    target->viewed = 1;
}

void vk_texture_write_target_bound(VkTextureWriteTarget *target) {
    target->bound = 1;
}

int vk_texture_write_target_bound_current(const VkTextureWriteTarget *target) {
    return target->bound && vk_texture_write_target_current(target);
}

void vk_texture_write_target_declare(const VkTextureWriteTarget *target,ResourceCommandEffects *effects) {
    lock();
    Tex *e = target->entry;
    pinned_image_declare(e, target->image ? target->image : e->pub.image, effects);
    unlock();
}

static void write_target_release_source(VkTextureWriteTarget *target) {
    TextureMaterialInstance *instance = target->source_use.instance;
    if (!instance) return;
    texture_material_require(texture_material_use_cancel(&target->source_use));
    content_defer_instance(instance);
}

void vk_texture_write_target_cancel(VkTextureWriteTarget *target) {
    if (!target) return;
    write_target_release_allocation(target);
    lock();
    write_target_release_source(target);
    Tex *e = target->entry;
    if (e->pending_write == target) {
        // Unpublish this tentative attachment. The callback runs after the pin lock is released, with the
        // recursive texture lock still excluding a new owner. Existing physical material holds own their uses.
        e->pending_write = NULL;
        if (!nvn_texture_pin_unattach(target->pin, e)) rt_fatal("vk: canceled image write lost its pin attachment");
    }
    unlock();
    nvn_texture_pin_release(target->pin);
    vk_texture_restore_cancel(target->seed);
    write_target_cpu_destroy(&target->cpu_seed);
    free(target);
}

const VkTexImage *vk_texture_write_target_begin(VkTextureWriteTarget *target, VkCommandBuffer cb) {
    lock();
    Tex *e = target->entry;
    if (!write_target_current_locked(target) || (target->seed && !target->seeded))
        rt_fatal("vk: required image target changed while preparing its captured version");
    if (!e->pin_detached && !mem_backing_current(e->image_host_backing)) destroy_tex(e);
    VkImage destination = target->image ? target->image : e->pub.image;
    pinned_image_prepare(e, destination);
    if (target->cpu_seed) write_target_cpu_record(target, cb);
    if (target->source_use.instance) {
        const ImgKey *k = &target->key;
        VkImageMemoryBarrier2 transition = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = target->image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, k->levels, 0, k->layers}};
        VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                                .pImageMemoryBarriers = &transition};
        vkCmdPipelineBarrier2(cb, &dep);
        barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkImageCopy copies[MATERIAL_LEVELS];
        for (uint32_t lv = 0; lv < k->levels; lv++) {
            VkImageSubresourceLayers sub = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, k->layers};
            copies[lv] = (VkImageCopy){.srcSubresource = sub, .dstSubresource = sub,
                                      .extent = {mip(k->w, lv), mip(k->h, lv), mip(k->d, lv)}};
        }
        vkCmdCopyImage(cb, target->source.image, VK_IMAGE_LAYOUT_GENERAL, target->image, VK_IMAGE_LAYOUT_GENERAL,
                       k->levels, copies);
        barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
        vk_texture_use_images(&target->source.image, 1);
    }
    if (target->source_use.instance || target->seed || target->cpu_seed) {
        const int host_storage_seeded = !e->pin_detached && e->image_host_backing &&
            (target->key.usage & VK_IMAGE_USAGE_STORAGE_BIT) &&
            (target->source_use.instance || (target->cpu_seed && target->host_seed_upload));
        const uint64_t host_storage_upload = target->cpu_seed ? target->host_seed_upload : vk_upload_recording_sequence(cb);
        write_target_release_source(target);
        content_release(e, 0);
        image_owner_replaced(e, target->image);
        e->pub.image = target->image;
        e->alloc = target->allocation;
        e->bytes = target->bytes;
        e->uploaded = 1;
        e->up_retry = 0;
        e->material_prepared = e->reused = 0;
        e->pending_write = NULL;
        if (host_storage_seeded) {
            e->host_storage_init = HOST_STORAGE_COW;
            sample_general_record(e, vk_exec_resource_position(), host_storage_upload);
            if (!host_storage_upload) storage_host_init_capture(e, vk_exec_resource_position());
        }
        if (e->released && !e->pin_detached) rel_bytes += target->bytes;
        if (!e->pin_detached) tex_gen_bump(e->key.addr);
        target->image = VK_NULL_HANDLE; // the pinned texture's native owner now owns it
        material_stats.cow++;
        material_stats.cow_bytes += target->seed || target->cpu_seed ? target->bytes : target->source.bytes;
        write_target_cpu_destroy(&target->cpu_seed);
    }
    target->selected = destination;
    e->material_writable = 1;
    unlock();
    return &e->pub;
}

static void explicit_written(Tex *e) {
    if (!e->pin_detached && !mem_backing_current(e->image_host_backing)) destroy_tex(e);
    if (e->pin_detached) {
        if (!++e->content_revision) rt_fatal("vk: texture content revision exhausted");
        e->pub.gpu_owned = 1;
        e->wr_fence = vk_exec_recording_fence();
        uint64_t image = (uint64_t)(uintptr_t)e->pub.image;
        if (resource_image_pinned_projected(image, e->pub.addr)) {
            resource_image_written(image, e->pub.addr);
            image_hold_mapped(e);
        } else image_holds_end(e); // A later private write cannot preserve an earlier live backing's image receipt.
    } else {
        gpu_written_prepared(e);
        if (!mem_backing_current(e->image_host_backing)) {
            destroy_tex(e);
            image_hold_mapped(e);
        }
    }
}

void vk_texture_pinned_write_recorded(const VkPinnedTextureWrite *capture) {
    lock();
    Tex *e = pinned_write_entry(capture);
    texture_use_pin(e, capture->pin);
    explicit_written(e);
    unlock();
}

static void write_target_recorded(VkTextureWriteTarget *target) {
    texture_use_pin(target->entry, target->pin);
    explicit_written(target->entry);
    target->revision = target->entry->content_revision;
}

void vk_texture_write_target_recorded(VkTextureWriteTarget *target) {
    lock();
    write_target_recorded(target);
    unlock();
}

int vk_texture_write_target_use(const VkTextureWriteTarget *target, VkImage image) {
    lock();
    int current = target->selected == image && !target->image && write_target_current_locked(target);
    if (current) texture_use_pin(target->entry, target->pin);
    unlock();
    return current;
}

static int image_alias_planes_written_locked(Tex *, const VkImageSubresourceRange *);

static void write_target_finish(VkTextureWriteTarget *target, const VkImageSubresourceRange *clear) {
    lock();
    write_target_recorded(target);
    if (clear) image_alias_planes_written_locked(target->entry, clear);
    nvn_texture_pin_release(target->pin);
    unlock();
    vk_texture_restore_cancel(target->seed);
    free(target);
}

void vk_texture_write_target_written(VkTextureWriteTarget *target) {
    write_target_finish(target, NULL);
}

void vk_texture_write_target_clear_written(VkTextureWriteTarget *target, const VkImageSubresourceRange *range) {
    write_target_finish(target, range);
}

void vk_texture_gpu_written(const tex_t *t) {
    if (!t || !t->mem) return;
    lock();
    Tex *e = nvn_texture_pin_attachment(t);
    if (e) {
        if (vk_exec_recording_fence()) texture_use_pin(e, t);
        explicit_written(e);
        unlock();
        return;
    }
    TexKey key;
    make_key(t, &key);
    e = nvn_hm_get(&by_key, &key);
    if (e) {
        gpu_written_prepared(e);
    }
    unlock();
}

enum { IMAGE_ALIAS_MAX_WRITE_FRAGMENTS = 8192 };
static uint64_t alias_native_producers, alias_native_reconstructions, alias_canceled_target_placements;

static uint64_t alias_dormant_target_replacements;

uint64_t vk_texture_alias_probe_dormant_loads(void) {
    return __atomic_load_n(&alias_dormant_target_replacements, __ATOMIC_ACQUIRE);
}

uint64_t vk_texture_alias_probe_load_cancels(void) {
    return __atomic_load_n(&alias_canceled_target_placements, __ATOMIC_ACQUIRE);
}

void vk_texture_alias_probe_counts(uint64_t *producers, uint64_t *assembled) {
    *producers = __atomic_load_n(&alias_native_producers, __ATOMIC_ACQUIRE);
    *assembled = __atomic_load_n(&alias_native_reconstructions, __ATOMIC_ACQUIRE);
}

static int image_alias_layout_for(const VkTexImage *image, const nvn_texdesc *desc, const TexVkFormat *format,
                                  uint64_t guest_bytes, VkTextureAliasLayout *layout) {
    if (!image->image || image->gone || image->skip) return 0;
    // A single depth aspect has the same element format in guest storage and the native transfer plane.
    const VkFormat depth = alias_depth_format(desc->format);
    const int exact_aspect = image->aspect == VK_IMAGE_ASPECT_COLOR_BIT ||
        (image->aspect == VK_IMAGE_ASPECT_DEPTH_BIT && depth != VK_FORMAT_UNDEFINED && depth == image->format);
    return image->scale <= 1 && image->samples == 1 && exact_aspect &&
        format->vk == format->ideal && !format->expand_rgb && !format->astc_bw && !format->astc_bc &&
        !image->block_views && (image->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
        guest_bytes && guest_bytes <= VK_TEXTURE_ALIAS_MAX_BYTES && texture_alias_layout(desc, image, layout);
}

static int image_alias_exact_layout(const Tex *e, VkTextureAliasLayout *layout) {
    return e && image_alias_layout_for(&e->pub, &e->t.d, &e->f, e->t.L.size, layout);
}

static int image_alias_material_layout(const Tex *e, VkTextureAliasLayout *layout) {
    return e && e->alloc && !e->bound_to && image_alias_exact_layout(e, layout);
}

static int storage_volume_shape(const Tex *entry) {
    const VkTexImage *image = &entry->pub;
    const nvn_texdesc *desc = &entry->t.d;
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    int block_width, block_height;
    return image->type == VK_IMAGE_TYPE_3D && image->view_type == VK_IMAGE_VIEW_TYPE_3D &&
        desc->target == NVN_TEXTURE_TARGET_3D && !nvn_tex_is_linear(desc) &&
        desc->width > 0 && desc->height > 0 && desc->depth > 0 && desc->levels > 0 && desc->samples <= 1 &&
        image->width == (uint32_t)desc->width && image->height == (uint32_t)desc->height &&
        image->depth == (uint32_t)desc->depth && image->levels == (uint32_t)desc->levels &&
        image->layers == 1 && entry->t.L.layers == 1 && image->samples == 1 && image->scale <= 1 &&
        image->format == entry->f.vk && image->aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
        !image->skip && !image->block_views && !image->bound &&
        !image->mirrored && !image->fb_learned && (image->usage & usage) == usage &&
        nvn_fmt_bpb(desc->format, &block_width, &block_height) && block_width == 1 && block_height == 1;
}

static int storage_volume_mip(const VkTexImage *image, const VkImageSubresourceRange *range) {
    // A Vulkan 3D subresource has one array layer and all Z slices of the selected mip.
    return range && range->aspectMask == VK_IMAGE_ASPECT_COLOR_BIT && range->baseMipLevel < image->levels &&
        range->levelCount == 1 && !range->baseArrayLayer && range->layerCount == 1;
}

static int image_alias_write_offset_compare(const void *a, const void *b) {
    const uint64_t x = ((const RcSourceRange *)a)->offset, y = ((const RcSourceRange *)b)->offset;
    return (x > y) - (x < y);
}

static int image_alias_project_write(const Tex *e, const RcInterval *mapping, uint32_t maps,
    const RcInterval *covered, uint32_t count, RcRegistryPosition output, int bound) {
    const int possible = !rc_registry_position_valid(output);
    RcSourceRange *ranges = malloc(count * sizeof *ranges);
    RcRegistryNativeImageWrite *writes = calloc(maps, sizeof *writes);
    int projected = 0;
    if (!ranges || !writes) goto done;
    uint32_t groups = 0, total = 0, unwritten = maps;
    for (uint32_t i = 0; i < maps; i++) {
        const RcInterval *owner = &mapping[i];
        uint32_t from = total;
        int ordered = 1;
        for (uint32_t j = 0; j < count; j++) {
            const RcInterval *piece = &covered[j];
            if (piece->address < owner->address || piece->mapping != owner->mapping ||
                piece->range.backing != owner->range.backing) continue;
            const uint64_t offset = piece->address - owner->address;
            if (offset >= owner->range.size || piece->range.size > owner->range.size - offset ||
                piece->range.offset != owner->range.offset + offset) continue;
            if (total == count) goto done;
            if (total > from && ranges[total - 1].offset > piece->range.offset) ordered = 0;
            ranges[total++] = piece->range;
        }
        if (from == total && !possible) {
            if (!bound) writes[--unwritten].owner = (RcRegistryImageWriteExtent){*owner, e->image_mapped_holds[i]};
            continue;
        }
        // Mip traversal can restart inside each array layer's guest storage.
        if (!ordered) qsort(ranges + from, total - from, sizeof *ranges, image_alias_write_offset_compare);
        writes[groups++] = (RcRegistryNativeImageWrite){
            .owner = {*owner, e->image_mapped_holds[i]},
            .written = ranges + from, .written_count = total - from,
        };
    }
    if (total == count && groups && ((!bound && !possible) || groups == maps)) {
        RcRegistry *registry = rc_registry_runtime();
        const uint64_t native = (uint64_t)(uintptr_t)e->pub.image;
        RcRegistryResult result = possible ? rc_registry_native_image_possible(registry, native, writes, groups) :
            bound ? rc_registry_native_image_bound_written(registry, native, writes, groups, output) :
                    rc_registry_native_image_write_fragments(registry, native, writes, groups, output);
        projected = result == RC_REGISTRY_OK;
        if (projected)
            for (uint32_t i = unwritten; i < maps; i++)
                resource_effects_image_unchanged_extent(native, writes[i].owner, output);
    }
done:
    free(writes);
    free(ranges);
    return projected;
}

static void image_alias_note_private_projection(Tex *e, const RcInterval *covered, uint32_t count, int whole) {
    __atomic_fetch_add(&alias_native_producers, 1, __ATOMIC_RELAXED);
    native_texture_output_publish(e);
    if (whole && !e->alias_full_demand) {
        e->alias_full_demand = malloc(count * sizeof *e->alias_full_demand);
        if (e->alias_full_demand) {
            memcpy(e->alias_full_demand, covered, count * sizeof *covered);
            e->alias_full_count = count;
        }
    }
}

static void image_alias_possible_written(Tex *e) {
    const uint32_t maps = e->image_private_mapping_count;
    VkTextureAliasLayout layout;
    if (!maps || maps != e->image_mapped_hold_count ||
        !image_alias_material_layout(e, &layout) || !native_texture_output_reserve(e)) return;
    if (e->alias_full_demand) {
        e->native_output->possible = image_alias_project_write(e, e->image_private_mapping, maps,
            e->alias_full_demand, e->alias_full_count, (RcRegistryPosition){0}, 0);
        return;
    }
    RcInterval *demands = malloc(IMAGE_ALIAS_MAX_WRITE_FRAGMENTS * sizeof *demands);
    uint32_t count = 0;
    if (demands && texture_alias_demand(&e->t.d, &layout, e->image_private_mapping, maps,
            e->pub.addr, e->t.L.size, demands, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &count) &&
        image_alias_project_write(e, e->image_private_mapping, maps, demands, count, (RcRegistryPosition){0}, 0)) {
        e->native_output->possible = 1;
        RcInterval *trim = realloc(demands, count * sizeof *demands);
        e->alias_full_demand = trim ? trim : demands;
        e->alias_full_count = count;
        return;
    }
    free(demands);
}

static int image_alias_note_written(Tex *e, const NVNcopyRegion *box, uint32_t pixel_bytes, RcRegistryPosition output) {
    // Fragment proof attaches only to an independently placed actual VkImage. Its unchanged portions
    // can survive a later write through another optimal tiling.
    VkTextureAliasLayout layout;
    if (!image_alias_material_layout(e, &layout) || !e->image_private_mapping_count ||
        e->image_private_mapping_count != e->image_mapped_hold_count || !native_texture_output_reserve(e)) return 0;
    const uint32_t maps = e->image_private_mapping_count;
    RcInterval *box_coverage = NULL;
    const RcInterval *covered = e->alias_full_demand;
    uint32_t count = e->alias_full_count;
    int whole = !box || (!box->xoffset && !box->yoffset && box->width == e->t.d.width && box->height == e->t.d.height);
    if (box && (!whole || !covered)) {
        box_coverage = malloc(IMAGE_ALIAS_MAX_WRITE_FRAGMENTS * sizeof *box_coverage);
        if (!box_coverage || !texture_alias_demand_box(&e->t.d, box, pixel_bytes, e->image_private_mapping, maps,
                e->pub.addr, e->t.L.size, box_coverage, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &count)) {
            free(box_coverage);
            return 0;
        }
        covered = box_coverage;
    }
    if (!covered || !count) return 0;
    int result = image_alias_project_write(e, e->image_private_mapping, maps, covered, count, output, 0);
    if (result) image_alias_note_private_projection(e, covered, count, whole);
    free(box_coverage);
    return result;
}

static void bound_alias_whole_written(Tex *e, RcRegistryPosition output) {
    const uint32_t count = e->image_device_count;
    if (!count || count != e->image_mapped_hold_count || e->image_device_size != e->t.L.size) return;
    if (!e->alias_full_demand) {
        VkTextureAliasLayout layout;
        if (!image_alias_exact_layout(e, &layout)) return;
        RcInterval *demands = calloc(IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, sizeof *demands);
        uint32_t produced = 0;
        if (!demands || !texture_alias_demand(&e->t.d, &layout, e->image_device_intervals, count,
                e->pub.addr, e->t.L.size, demands, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &produced) || !produced) {
            free(demands);
            return;
        }
        RcInterval *trimmed = realloc(demands, produced * sizeof *demands);
        e->alias_full_demand = trimmed ? trimmed : demands;
        e->alias_full_count = produced;
    }
    if (image_alias_project_write(e, e->image_device_intervals, count, e->alias_full_demand, e->alias_full_count,
                                  output, 1)) {
        e->bound_alias_whole = 1;
        if (nvn_hm_put(&bound_alias_owners, &e->pub.image, e)) rt_fatal("vk: duplicate live bound texture owner");
    }
}

static int image_alias_placement_current(const Tex *);

static int image_alias_whole_range(const VkTexImage *image, const VkImageSubresourceRange *range) {
    return !range->baseMipLevel && range->levelCount == image->levels &&
        !range->baseArrayLayer && range->layerCount == image->layers;
}

static const RcInterval *image_alias_plane_demand(Tex *e, const VkImageSubresourceRange *range, uint32_t *count) {
    const VkImageSubresourceRange *cached = &e->alias_plane_range;
    if (!e->alias_plane_count || cached->aspectMask != range->aspectMask || cached->baseMipLevel != range->baseMipLevel ||
        cached->levelCount != range->levelCount || cached->baseArrayLayer != range->baseArrayLayer ||
        cached->layerCount != range->layerCount) {
        VkTextureAliasLayout layout;
        if (!image_alias_exact_layout(e, &layout) || !texture_alias_clear_planes(*range, &e->pub, &layout)) return NULL;
        RcInterval *demand = malloc(IMAGE_ALIAS_MAX_WRITE_FRAGMENTS * sizeof *demand);
        uint32_t pieces;
        if (!demand || !texture_alias_demand(&e->t.d, &layout, e->image_private_mapping, e->image_private_mapping_count,
                e->pub.addr, e->t.L.size, demand, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &pieces)) {
            free(demand);
            return NULL;
        }
        RcInterval *trim = realloc(demand, pieces * sizeof *demand);
        free(e->alias_plane_demand);
        e->alias_plane_demand = trim ? trim : demand;
        e->alias_plane_count = pieces;
        e->alias_plane_range = *range;
    }
    *count = e->alias_plane_count;
    return e->alias_plane_demand;
}

static ResourceImageTracePlacement texture_trace_placement(const Tex *e) {
    return e->bound_to ? RESOURCE_IMAGE_TRACE_POOL_BOUND : e->alloc ?
        RESOURCE_IMAGE_TRACE_PRIVATE : RESOURCE_IMAGE_TRACE_OTHER_PLACEMENT;
}

static int image_alias_plane_result(const Tex *e, const VkImageSubresourceRange *range,
                                    ResourceImageTraceProjection projection) {
    if (e && resource_effects_image_trace_enabled()) {
        ResourceImageTraceDetails details = {.format = e->pub.format, .projection = projection,
                                             .placement = texture_trace_placement(e)};
        if (range) {
            details.aspect = range->aspectMask;
            details.mip = range->baseMipLevel;
            details.mips = range->levelCount;
            details.layer = range->baseArrayLayer;
            details.layers = range->layerCount;
        }
        resource_effects_image_trace_details(NULL, (uint64_t)(uintptr_t)e->pub.image, details);
    }
    return projection == RESOURCE_IMAGE_TRACE_PLANE_PUBLISHED;
}

static int image_alias_private_planes_written_locked(Tex *e, const VkImageSubresourceRange *range,
                                                      RcRegistryPosition output) {
    const int whole = image_alias_whole_range(&e->pub, range);
    const uint32_t maps = e->image_private_mapping_count;
    if (!maps || maps != e->image_mapped_hold_count || !image_alias_placement_current(e) ||
        !native_texture_output_reserve(e))
        return image_alias_plane_result(e, range, RESOURCE_IMAGE_TRACE_PLANE_PLACEMENT);
    uint32_t count = e->alias_full_count;
    const RcInterval *covered = whole && count ? e->alias_full_demand :
        image_alias_plane_demand(e, range, &count);
    if (!covered) return image_alias_plane_result(e, range, RESOURCE_IMAGE_TRACE_PLANE_DEMAND);
    if (!image_alias_project_write(e, e->image_private_mapping, maps, covered, count, output, 0))
        return image_alias_plane_result(e, range, RESOURCE_IMAGE_TRACE_PLANE_PUBLICATION);
    image_alias_note_private_projection(e, covered, count, whole);
    return image_alias_plane_result(e, range, RESOURCE_IMAGE_TRACE_PLANE_PUBLISHED);
}

static int image_alias_planes_written_locked(Tex *e, const VkImageSubresourceRange *range) {
    if (!e || !range || range->aspectMask != e->pub.aspect ||
        (e->pub.type != VK_IMAGE_TYPE_2D && !(e->bound_to && e->pub.type == VK_IMAGE_TYPE_3D &&
            e->t.d.target == NVN_TEXTURE_TARGET_3D && !nvn_tex_is_linear(&e->t.d) && e->pub.layers == 1)) ||
        !nvn_gpu_only(e->pub.addr))
        return image_alias_plane_result(e, range, RESOURCE_IMAGE_TRACE_PLANE_UNSUPPORTED);
    RcRegistryPosition output = vk_exec_resource_position();
    if (!rc_registry_position_valid(output)) return 0;
    output.ordinal |= 1;
    if (e->bound_to) {
        // Bound snapshots require a whole-image receipt and current native binding. That receipt covers
        // meaningful planes only. A partial clear must not revive the whole physical image.
        if (image_alias_whole_range(&e->pub, range) && e->image_device_count &&
            vk_mem_image_alias_current(e->pub.image, e->pub.addr,
                e->image_device_size, e->bound_to, e->image_device_intervals, e->image_device_count)) {
            bound_alias_forget(e);
            bound_alias_whole_written(e, output);
            return image_alias_plane_result(e, range, e->bound_alias_whole ?
                RESOURCE_IMAGE_TRACE_PLANE_PUBLISHED : RESOURCE_IMAGE_TRACE_PLANE_PUBLICATION);
        }
        return image_alias_plane_result(e, range, RESOURCE_IMAGE_TRACE_PLANE_PLACEMENT);
    }
    return image_alias_private_planes_written_locked(e, range, output);
}

void vk_texture_alias_clear_written(const tex_t *t, VkImage image, const VkImageSubresourceRange *range) {
    if (!t || !image || !nvn_gpu_only((uintptr_t)t->mem)) return;
    lock();
    Tex *e = nvn_texture_pin_attachment(t);
    if (!e) {
        TexKey key;
        make_key(t, &key);
        e = nvn_hm_get(&by_key, &key);
    }
    if (e && e->t.serial == t->serial && e->pub.image == image) image_alias_planes_written_locked(e, range);
    unlock();
}

static void image_alias_region_written(const tex_t *t, VkImage image, const view_t *view,
                                       const NVNcopyRegion *region, VkImageAspectFlags aspect) {
    if (!t || !image || !region || !nvn_gpu_only((uintptr_t)t->mem) || region->xoffset < 0 || region->yoffset < 0 ||
        region->zoffset || region->width <= 0 || region->height <= 0 || region->depth != 1 ||
        t->d.target != NVN_TEXTURE_TARGET_2D || t->d.levels != 1 ||
        (view && (view->set_format || (view->set_levels && view->base_level) ||
                  (view->set_layers && view->min_layer)))) return;
    int width, height, pixel = nvn_fmt_bpb(t->d.format, &width, &height);
    if (pixel <= 0 || width != 1 || height != 1) return;
    RcRegistryPosition output = vk_exec_resource_position();
    if (!rc_registry_position_valid(output) || output.ordinal == UINT64_MAX) return;
    if (!(output.ordinal & 1)) output.ordinal++;
    lock();
    Tex *e = nvn_texture_pin_attachment(t);
    if (!e) {
        TexKey key;
        make_key(t, &key);
        e = nvn_hm_get(&by_key, &key);
    }
    if (e && e->t.serial == t->serial && e->pub.image == image && e->pub.aspect == aspect) {
        if (e->bound_to) {
            if (!region->xoffset && !region->yoffset && region->width == t->d.width && region->height == t->d.height) {
                bound_alias_forget(e);
                bound_alias_whole_written(e, output);
            }
        } else image_alias_note_written(e, region, (uint32_t)pixel, output);
    }
    unlock();
}

int vk_texture_transfer_read_prove(const tex_t *t, const VkTexImage *selection, VkImageSubresourceLayers plane,
                                   const NVNcopyRegion *box) {
    if (!nvn_gpu_only(selection->addr)) return 1;
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read)) return -1;
    TexKey key;
    make_key(t, &key);
    lock();
    const Tex *e = nvn_hm_get(&by_key, &key);
    if (!e || e->t.serial != t->serial || e->pub.gone || e->pub.image != selection->image) { unlock(); return -1; }
    VkTextureAliasLayout layout;
    if (plane.layerCount != 1 || !image_alias_exact_layout(e, &layout)) { unlock(); return 0; }
    RcRegistry *registry = rc_registry_runtime();
    uint64_t image = (uint64_t)(uintptr_t)selection->image;
    int exact = 0;
    if (e->bound_to) {
        RcRegistryPosition output = e->native_write;
        output.ordinal |= 1;
        exact = e->bound_alias_whole && e->image_mapped_hold_count == e->image_device_count &&
            vk_mem_image_alias_current(e->pub.image, e->pub.addr, e->image_device_size, e->bound_to,
                                        e->image_device_intervals, e->image_device_count) &&
            rc_registry_native_image_read_current(registry, image, e->image_device_intervals,
                e->image_mapped_holds, e->image_device_count, output, read);
    } else if (e->image_private_mapping_count && image_alias_guest_mapping_current(e->pub.addr, e->t.L.size,
                   e->image_private_mapping, e->image_private_mapping_count)) {
        RcInterval *demand = malloc(IMAGE_ALIAS_MAX_WRITE_FRAGMENTS * sizeof *demand);
        uint32_t count = 0;
        int pixel = nvn_fmt_bpb(t->d.format, NULL, NULL);
        exact = demand && texture_alias_demand_box_plane(&e->t.d, box, (uint32_t)pixel, plane.mipLevel,
            plane.baseArrayLayer, e->image_private_mapping, e->image_private_mapping_count, e->pub.addr, e->t.L.size,
            demand, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &count) &&
            rc_registry_native_image_covers(registry, image, demand, count, read);
        free(demand);
    }
    unlock();
    return exact ? 1 : -1;
}

struct VkTextureProjectedTransfer {
    TexKey key;
    VkImage image;
    VkMemoryImageHold *hold;
    RcRegistryPosition read;
    uint64_t serial, revision, bytes;
    RcInterval *mapping, *covered, *prior;
    struct VkImageCopy *copies;
    uint32_t mappings, pieces, prior_count, copy_count;
    int whole;
    Tex *issuing;
};

static Tex *projected_transfer_current_locked(const VkTextureProjectedTransfer *target) {
    Tex *e = nvn_hm_get(&by_key, &target->key);
    if (!e || e->t.serial != target->serial || e->pub.image != target->image || e->pub.gone ||
        e->content_revision != target->revision || e->t.L.size != target->bytes || e->bound_to ||
        e->image_private_mapping_count != target->mappings || !target->hold ||
        vk_mem_image_hold_retired(target->hold)) return NULL;
    for (uint32_t i = 0; i < target->mappings; ++i) {
        RcInterval old = target->mapping[i], current = e->image_private_mapping[i];
        if (old.address != current.address || old.mapping != current.mapping || !rc_range_equal(old.range, current.range))
            return NULL;
    }
    return image_alias_guest_mapping_current(e->pub.addr, target->bytes, target->mapping, target->mappings) ? e : NULL;
}

VkImage vk_texture_projected_transfer_image(const VkTextureProjectedTransfer *target) {
    return target->image;
}

int vk_texture_projected_transfer_current(const VkTextureProjectedTransfer *target) {
    lock();
    int current = projected_transfer_current_locked(target) != NULL;
    unlock();
    return current;
}

void vk_texture_projected_transfer_cancel(VkTextureProjectedTransfer **owned) {
    VkTextureProjectedTransfer *target = *owned;
    if (!target) return;
    vk_mem_image_release(target->hold);
    free(target->mapping);
    free(target->covered);
    free(target->prior);
    free(target->copies);
    free(target);
    *owned = NULL;
}


static VkTextureProjectedTransfer *projected_transfer_alloc(const Tex *e, TexKey key, RcRegistryPosition read) {
    VkTextureProjectedTransfer *target = calloc(1, sizeof *target);
    if (!target) return NULL;
    target->key = key;
    target->read = read;
    target->image = e->pub.image;
    target->serial = e->t.serial;
    target->revision = e->content_revision;
    target->bytes = e->t.L.size;
    target->mappings = e->image_private_mapping_count;
    target->hold = vk_mem_image_hold(target->image);
    target->mapping = malloc(target->mappings * sizeof *target->mapping);
    target->covered = malloc(IMAGE_ALIAS_MAX_WRITE_FRAGMENTS * sizeof *target->covered);
    if (!target->hold || !target->mapping || !target->covered) {
        vk_texture_projected_transfer_cancel(&target);
        return NULL;
    }
    memcpy(target->mapping, e->image_private_mapping, target->mappings * sizeof *target->mapping);
    return target;
}

static void projected_transfer_trim(RcInterval **items, uint32_t count) {
    if (!count) return;
    RcInterval *trim = realloc(*items, count * sizeof **items);
    if (trim) *items = trim;
}

static int projected_transfer_address_compare(const void *a, const void *b) {
    const uint64_t x = ((const RcInterval *)a)->address, y = ((const RcInterval *)b)->address;
    return (x > y) - (x < y);
}

// The mapper supplies one affine segment for each guest byte. Merge only inside that segment.
static void projected_transfer_union(RcInterval *spans, uint32_t *count) {
    qsort(spans, *count, sizeof *spans, projected_transfer_address_compare);
    uint32_t kept = 0;
    for (uint32_t i = 0; i < *count; i++) {
        const RcInterval span = spans[i];
        if (kept) {
            RcInterval *last = &spans[kept - 1];
            const uint64_t last_end = last->address + last->range.size;
            if (span.mapping == last->mapping && span.range.backing == last->range.backing &&
                span.address <= last_end && span.range.offset - last->range.offset == span.address - last->address) {
                const uint64_t end = span.address + span.range.size;
                if (end > last_end) last->range.size = end - last->address;
                continue;
            }
        }
        spans[kept++] = span;
    }
    *count = kept;
}

static int projected_transfer_prior_part(VkTextureProjectedTransfer *target, RcInterval span,
                                         uint64_t begin, uint64_t end) {
    if (begin == end) return 1;
    if (target->prior_count == IMAGE_ALIAS_MAX_WRITE_FRAGMENTS) return 0;
    span.range.offset += begin - span.address;
    span.range.size = end - begin;
    span.address = begin;
    target->prior[target->prior_count++] = span;
    return 1;
}

// An earlier copy in this list can supply part of a later source on the very same image.
static int projected_transfer_prior_source(VkTextureProjectedTransfer *target, const RcInterval *source,
                                            uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        const RcInterval span = source[i];
        const uint64_t end = span.address + span.range.size;
        uint64_t begin = span.address;
        uint32_t lo = 0, hi = target->pieces;
        while (lo < hi) {
            const uint32_t mid = lo + (hi - lo) / 2;
            const RcInterval written = target->covered[mid];
            if (written.address + written.range.size <= begin) lo = mid + 1;
            else hi = mid;
        }
        for (uint32_t j = lo; j < target->pieces && begin < end; j++) {
            const RcInterval written = target->covered[j];
            if (written.address >= end) break;
            if (written.address > begin && !projected_transfer_prior_part(target, span, begin, written.address))
                return 0;
            begin = written.address + written.range.size;
        }
        if (begin < end && !projected_transfer_prior_part(target, span, begin, end)) return 0;
    }
    projected_transfer_union(target->prior, &target->prior_count);
    return 1;
}

static int projected_transfer_rect(VkOffset3D offset, VkExtent3D size, uint32_t width, uint32_t height,
                                  NVNcopyRegion *box) {
    if (offset.x < 0 || offset.y < 0 || offset.z || !size.width || !size.height || size.depth != 1 ||
        size.width > INT32_MAX || size.height > INT32_MAX || (uint64_t)offset.x + size.width > width ||
        (uint64_t)offset.y + size.height > height) return 0;
    *box = (NVNcopyRegion){offset.x, offset.y, 0, (int)size.width, (int)size.height, 1};
    return 1;
}

static int projected_transfer_copy_boxes(const VkTexImage *image, const VkImageCopy *copy,
                                        NVNcopyRegion *source, NVNcopyRegion *destination) {
    const VkImageSubresourceLayers s = copy->srcSubresource, d = copy->dstSubresource;
    if (s.aspectMask != image->aspect || d.aspectMask != s.aspectMask || s.layerCount != 1 || d.layerCount != 1 ||
        s.mipLevel != d.mipLevel || s.baseArrayLayer != d.baseArrayLayer || s.mipLevel >= image->levels ||
        s.mipLevel >= 32 || s.baseArrayLayer >= image->layers) return 0;
    const uint32_t w = mip(image->width, s.mipLevel), h = mip(image->height, s.mipLevel);
    if (!projected_transfer_rect(copy->srcOffset, copy->extent, w, h, source) ||
        !projected_transfer_rect(copy->dstOffset, copy->extent, w, h, destination)) return 0;
    // Same-image regions within one native copy must never overlap. Overlap between successive copies is allowed.
    return (int64_t)source->xoffset + source->width <= destination->xoffset ||
        (int64_t)destination->xoffset + destination->width <= source->xoffset ||
        (int64_t)source->yoffset + source->height <= destination->yoffset ||
        (int64_t)destination->yoffset + destination->height <= source->yoffset;
}

static int projected_transfer_self_copy_geometry(VkTextureProjectedTransfer *target, const VkTexImage *image,
                                                 const nvn_texdesc *desc, uint32_t pixel_bytes) {
    // A guest image with two non-affine views of the same backing byte cannot provide two independent pixels.
    for (uint32_t i = 0; i < target->mappings; i++)
        for (uint32_t j = 0; j < i; j++)
            if (rc_range_overlap(target->mapping[i].range, target->mapping[j].range)) return 0;
    RcInterval *scratch = malloc(IMAGE_ALIAS_MAX_WRITE_FRAGMENTS * sizeof *scratch);
    if (!scratch) return 0;
    int exact = 1;
    for (uint32_t i = 0; exact && i < target->copy_count; i++) {
        const VkImageCopy *copy = &target->copies[i];
        const uint32_t level = copy->srcSubresource.mipLevel, layer = copy->srcSubresource.baseArrayLayer;
        NVNcopyRegion source, destination;
        uint32_t count;
        exact = projected_transfer_copy_boxes(image, copy, &source, &destination) &&
            texture_alias_demand_box_plane(desc, &source, pixel_bytes, level, layer, target->mapping,
                target->mappings, image->addr, target->bytes, scratch, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &count) &&
            projected_transfer_prior_source(target, scratch, count) &&
            texture_alias_demand_box_plane(desc, &destination, pixel_bytes, level, layer, target->mapping,
                target->mappings, image->addr, target->bytes, target->covered + target->pieces,
                IMAGE_ALIAS_MAX_WRITE_FRAGMENTS - target->pieces, &count);
        if (exact) {
            target->pieces += count;
            projected_transfer_union(target->covered, &target->pieces);
        }
    }
    free(scratch);
    return exact && target->prior_count && target->pieces;
}

static int projected_transfer_sources_current(const VkTextureProjectedTransfer *target) {
    return !target->prior_count || rc_registry_native_image_covers(rc_registry_runtime(),
        (uint64_t)(uintptr_t)target->image, target->prior, target->prior_count, target->read);
}

int vk_texture_projected_self_copy_capture(const tex_t *t, const VkTexImage *selected, const VkImageCopy *copies,
                                           uint32_t count, VkTextureProjectedTransfer **out) {
    if (!t || !selected || !selected->image || !copies || !count || count > IMAGE_ALIAS_MAX_WRITE_FRAGMENTS ||
        !nvn_gpu_only((uintptr_t)t->mem)) return 0;
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read) || (read.ordinal & 1) || read.ordinal == UINT64_MAX) return -1;
    TexKey key;
    make_key(t, &key);
    lock();
    Tex *e = nvn_hm_get(&by_key, &key);
    if (!e || e->pub.image != selected->image || e->pub.addr != selected->addr || e->t.serial != t->serial ||
        e->pub.gone) { unlock(); return -1; }
    VkTextureAliasLayout layout;
    int block_width, block_height;
    const int pixel_bytes = nvn_fmt_bpb(t->d.format, &block_width, &block_height);
    if (!pixel_bytes || block_width != 1 || block_height != 1 || !e->image_private_mapping_count ||
        e->pub.type != VK_IMAGE_TYPE_2D || e->pub.depth != 1 || !(e->pub.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
        !image_alias_material_layout(e, &layout)) { unlock(); return 0; }
    VkTextureProjectedTransfer *target = projected_transfer_alloc(e, key, read);
    if (!target) { unlock(); return -1; }
    target->copies = malloc(count * sizeof *target->copies);
    target->prior = malloc(IMAGE_ALIAS_MAX_WRITE_FRAGMENTS * sizeof *target->prior);
    if (target->copies) memcpy(target->copies, copies, count * sizeof *target->copies);
    target->copy_count = count;
    if (!target->copies || !target->prior || !projected_transfer_current_locked(target) ||
        !projected_transfer_self_copy_geometry(target, &e->pub, &e->t.d, (uint32_t)pixel_bytes) ||
        !projected_transfer_sources_current(target) || !native_texture_output_reserve(e)) {
        unlock();
        vk_texture_projected_transfer_cancel(&target);
        return -1;
    }
    projected_transfer_trim(&target->covered, target->pieces);
    projected_transfer_trim(&target->prior, target->prior_count);
    *out = target;
    unlock();
    return 1;
}

const VkImageCopy *vk_texture_projected_self_copy_regions(const VkTextureProjectedTransfer *target, uint32_t *count) {
    *count = target->copy_count;
    return target->copies;
}

int vk_texture_projected_transfer_capture(const tex_t *t, const view_t *view, const NVNcopyRegion *box,
                                          VkTexImage *shape, VkTextureProjectedTransfer **out) {
    const VkImageAspectFlags aspect = shape->aspect;
    const int volume = shape->type == VK_IMAGE_TYPE_3D;
    int supported = volume ? aspect == VK_IMAGE_ASPECT_COLOR_BIT && vk_texture_alias_volume_transfer(t, view) :
        aspect == VK_IMAGE_ASPECT_DEPTH_BIT ? vk_texture_alias_depth_transfer(t, view, box) :
        aspect == VK_IMAGE_ASPECT_COLOR_BIT && vk_texture_alias_region_transfer(t, view, box);
    if (!supported) return 0;
    RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read)) return -1;
    TexKey key;
    make_key(t, &key);
    lock();
    const Tex *prior = nvn_hm_get(&by_key, &key);
    VkMemSpan logical;
    // A different object may still own a previously captured volume using the same key.
    if ((prior && (prior->bound_to || prior->pin_owned || (volume && prior->t.serial != t->serial))) ||
        !vk_mem_lookup((uintptr_t)t->mem, t->L.size, &logical) || !logical.alloc) {
        unlock();
        return 0;
    }
    const VkTexImage *selected = get_texture_write_mode(t, 0, 1);
    Tex *e = (Tex *)selected;
    VkTextureAliasLayout layout;
    if (!e || e->t.serial != t->serial || e->pub.aspect != aspect || !image_alias_material_layout(e, &layout) ||
        !(e->pub.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) || e->pub.skip ||
        e->pub.width != (uint32_t)t->d.width || e->pub.height != (uint32_t)t->d.height || !e->image_private_mapping_count ||
        (volume && (e->pub.type != VK_IMAGE_TYPE_3D || e->pub.view_type != VK_IMAGE_VIEW_TYPE_3D ||
            e->pub.format != shape->format || e->pub.layers != 1 || e->pub.levels != shape->levels ||
            e->pub.depth != shape->depth || e->pub.mirrored))) {
        unlock();
        return vk_texture_deferred_take() ? -1 : 0;
    }
    VkTextureProjectedTransfer *target = projected_transfer_alloc(e, key, read);
    if (!target) { unlock(); return -1; }
    const uint32_t mip = volume && view && view->set_levels ? view->base_level : 0;
    target->whole = !box->xoffset && !box->yoffset && (uint32_t)box->width == e->t.d.width &&
        (uint32_t)box->height == e->t.d.height &&
        (!volume || (e->pub.levels == 1 && !box->zoffset && (uint32_t)box->depth == e->t.d.depth));
    int pixel = nvn_fmt_bpb(t->d.format, NULL, NULL);
    if (!texture_alias_demand_box_plane(&e->t.d, box, (uint32_t)pixel, mip, 0, target->mapping, target->mappings,
            e->pub.addr, target->bytes, target->covered, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &target->pieces) ||
        !target->pieces || !projected_transfer_current_locked(target) || !native_texture_output_reserve(e)) {
        unlock();
        vk_texture_projected_transfer_cancel(&target);
        return -1;
    }
    projected_transfer_trim(&target->covered, target->pieces);
    *shape = e->pub;
    *out = target;
    unlock();
    return 1;
}

RcRegistryResult vk_texture_projected_transfer_declare(const VkTextureProjectedTransfer *target,
                                                        ResourceCommandEffects *effects, RcRegistryPosition output) {
    if (target->read.scene != output.scene || target->read.ordinal + 1 != output.ordinal ||
        !vk_texture_projected_transfer_current(target)) return RC_REGISTRY_STALE;
    // Full captured backing identifies the image owner. Its meaningful write is the separately captured box.
    return resource_effects_add_pinned_image(effects, (uint64_t)(uintptr_t)target->image,
                                              target->mapping, target->mappings);
}

int vk_texture_projected_transfer_begin(VkTextureProjectedTransfer *target) {
    if (rc_registry_position_compare(target->read, vk_exec_resource_position())) return 0;
    lock();
    Tex *e = projected_transfer_current_locked(target);
    if (!e || !projected_transfer_sources_current(target)) { unlock(); return 0; }
    resource_image_prepare_pinned((uint64_t)(uintptr_t)target->image, e->pub.addr, target->bytes,
                                  target->mapping, target->mappings, 0);
    target->issuing = e;
    return 1; // Keep the selected entry locked through this command and its exact output report.
}

void vk_texture_projected_transfer_written(VkTextureProjectedTransfer *target) {
    Tex *e = target->issuing;
    target->issuing = NULL;
    gpu_written_prepared(e);
    RcRegistryPosition output = {target->read.scene, target->read.ordinal + 1};
    if (e->image_mapped_holds && e->image_mapped_hold_count == target->mappings &&
        image_alias_project_write(e, target->mapping, target->mappings, target->covered, target->pieces, output, 0))
        image_alias_note_private_projection(e, target->covered, target->pieces, target->whole);
    unlock();
}

void vk_texture_alias_transfer_written(const tex_t *t, VkImage image, const view_t *view,
                                        const NVNcopyRegion *region) {
    image_alias_region_written(t, image, view, region, VK_IMAGE_ASPECT_COLOR_BIT);
}

void vk_texture_alias_depth_clear_written(const tex_t *t, VkImage image, const NVNcopyRegion *region) {
    if (vk_texture_alias_depth_clear_candidate(t))
        image_alias_region_written(t, image, NULL, region, VK_IMAGE_ASPECT_DEPTH_BIT);
}

typedef struct {
    VkBuffer buffer;
    VkBufferCopy region;
    uint32_t fragment;
} ImageAliasBufferCopy;

typedef struct {
    VkTexImage image;
    nvn_texdesc desc;
    VkTextureAliasLayout layout;
    VkMemoryImageHold *hold;
    uint64_t stage_offset, workspace_offset, guest_bytes;
    uint64_t cpu_serial, cpu_revision, cpu_layout;
    uint8_t bound;
} ImageAliasSource;

struct VkTextureAliasRead {
    const tex_t *receiver;
    TexKey key;
    RcRegistryPosition read;
    uint64_t receiver_registration;
    uint64_t receiver_pool;
    int receiver_logical, receiver_native;
    uint8_t registration_only, transfer_source, raw_output, cpu_handed, sparse_buffer_rows;
    VkMemSpan raw_source;
    VkTexImage result;
    VkImageSubresourceRange load_planes;
    ImgKey placement;
    VkTextureAliasLayout receiver_layout;
    RcInterval *receiver_mapping, *demands;
    RcRegistryNativeImageSnapshotFragment *fragments, *current;
    VkTextureAliasSlice *slices;
    VkMemImageAliasBaseline *baseline;
    uint64_t raw_upload;
    ImageAliasBufferCopy *buffer_copies;
    uint32_t mapping_count, demand_count, fragment_count, source_count, buffer_count, owners;
    uint64_t stage_bytes, upload_offset, workspace_bytes, guest_bytes;
    ImageAliasSource *sources;
    VkTextureAliasBytes *source_bytes;
    RcBudgetTicket source_ticket;
    VkMemoryImageHold *target_hold, *predecessor_hold;
    VkImage predecessor;
    uint64_t predecessor_serial, predecessor_revision, placement_bytes, storage_revision;
    uint8_t storage_seed, comparison_depth, comparison_range_refused;
    uint8_t predecessor_dormant, target_created, target_replaced, uploaded, upload_canceled;
    VkPreparedStaging staging;
    VmaAllocation allocation;
    RcBudgetTicket workspace_ticket;
    uint8_t *workspace;
    struct ImageAliasView {
        VkImageViewCreateInfo create;
        VkImageView view;
    } views[VK_POOL_KINDS];
    uint32_t view_count;
};

static int image_alias_guest_mapping_current(uint64_t address, uint64_t bytes, const RcInterval *expected,
                                             uint32_t count) {
    VkMemSpan location;
    RcInterval *mapping = NULL;
    unsigned current = vk_mem_lookup(address, bytes, &location) ?
        vk_mem_device_intervals(&location, address, bytes, &mapping) : 0;
    int exact = count && current == count;
    for (uint32_t i = 0; exact && i < count; i++)
        exact = mapping[i].address == expected[i].address && mapping[i].mapping == expected[i].mapping &&
            rc_range_equal(mapping[i].range, expected[i].range);
    free(mapping);
    return exact;
}

static int image_alias_placement_current(const Tex *e) {
    return e && e->pub.image && !e->pub.gone && e->alloc && !e->bound_to &&
        e->image_private_mapping_count && image_alias_guest_mapping_current(e->pub.addr, e->t.L.size,
            e->image_private_mapping, e->image_private_mapping_count);
}

static int image_alias_source_current(const Tex *e) {
    return e && e->alias_fragment_owner && image_alias_placement_current(e);
}

static int preserve_pool_contents_current(const Tex *e) {
    if (!e->pub.preserve_pool_bytes) return 1;
    if (!e->alias_full_count || !image_alias_source_current(e)) return 0;
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read)) return 0;
    return rc_registry_native_image_covers(rc_registry_runtime(), (uint64_t)(uintptr_t)e->pub.image,
        e->alias_full_demand, e->alias_full_count, read);
}

static int preserve_pool_contents_handed(const Tex *e) {
    // Called on the serialized present boundary. The captured VkImage remains the one
    // qualified by the actual handed producer cutoff and is retained by the present job.
    return e->pub.gpu_owned && !e->released && !e->retiring && !e->superseded && !e->overwritten &&
        e->alias_full_count && image_alias_source_current(e) &&
        rc_registry_native_image_covers_handed(rc_registry_runtime(), (uint64_t)(uintptr_t)e->pub.image,
                                               e->alias_full_demand, e->alias_full_count);
}

static int image_alias_load_current(Tex *, const VkImageSubresourceRange *, RcRegistryPosition);

int vk_texture_attachment_load_ready(const VkTexImage *selected, const VkImageSubresourceRange *planes) {
    if (!selected->preserve_pool_bytes) return 1;
    lock();
    const NativeTextureOutput *owner = nvn_hm_get(&alias_fragment_owners, &selected->image);
    Tex *entry = owner ? owner->entry : NULL;
    int ready = entry && entry->pub.addr == selected->addr && (planes ?
        image_alias_load_current(entry, planes, vk_exec_resource_position()) : preserve_pool_contents_current(entry));
    unlock();
    return ready;
}

static void image_alias_stage_release(VkTextureAliasRead *alias) {
    vk_staging_prepare_cancel(&alias->staging);
    if (alias->workspace) {
        resource_core_budget_retire(&alias->workspace_ticket);
        free(alias->workspace);
        alias->workspace = NULL;
        resource_core_budget_destroyed(&alias->workspace_ticket);
    } else if (alias->workspace_ticket.token.ledger) resource_core_budget_cancel(&alias->workspace_ticket);
}

static void image_alias_sources_release(VkTextureAliasRead *alias) {
    for (uint32_t i = 0; i < alias->source_count; i++) vk_mem_image_release(alias->sources[i].hold);
    if (alias->sources) vk_replay_metadata_free(alias->sources, &alias->source_ticket);
}

static void image_alias_release(void *opaque) {
    VkTextureAliasRead *alias = opaque;
    if (__atomic_sub_fetch(&alias->owners, 1, __ATOMIC_ACQ_REL)) return;
    image_alias_sources_release(alias);
    for (uint32_t i = 0; i < alias->view_count; i++) vkDestroyImageView(vk_ctx()->device, alias->views[i].view, NULL);
    if (alias->allocation) {
        resource_core_vma_destroy_image(vk_ctx()->vma, alias->result.image, alias->allocation);
        if (alias->predecessor && alias->uploaded)
            __atomic_fetch_add(&alias_canceled_target_placements, 1, __ATOMIC_RELAXED);
    }
    if (alias->target_hold) vk_mem_image_release(alias->target_hold);
    if (alias->predecessor_hold) vk_mem_image_release(alias->predecessor_hold);
    image_alias_stage_release(alias);
    free(alias->demands);
    free(alias->receiver_mapping);
    free(alias->fragments);
    free(alias->current);
    free(alias->slices);
    vk_mem_image_alias_baseline_release(&alias->baseline);
    nvn_texture_pin_release(alias->receiver);
    free(alias);
}

static void image_alias_cancel(void *opaque, int may_have_executed) {
    (void)may_have_executed; // uncertain native ownership remains with the real completion record
    image_alias_release(opaque);
}

static void image_alias_upload_completed(void *opaque) {
    VkTextureAliasRead *alias = opaque;
    image_alias_stage_release(alias);
    image_alias_release(alias);
}

static void image_alias_upload_canceled(void *opaque, int may_have_executed) {
    VkTextureAliasRead *alias = opaque;
    (void)may_have_executed;
    __atomic_store_n(&alias->upload_canceled, 1, __ATOMIC_RELEASE);
    image_alias_upload_completed(alias);
}

const RcInterval *vk_texture_alias_read_intervals(const VkTextureAliasRead *alias, uint32_t *count) {
    *count = alias ? alias->mapping_count : 0;
    return alias ? alias->receiver_mapping : NULL;
}

void vk_texture_alias_read_cancel(VkTextureAliasRead *alias) {
    if (alias) image_alias_release(alias);
}

VkTextureAliasRead *vk_texture_alias_read_retain(VkTextureAliasRead *alias) {
    if (alias && __atomic_add_fetch(&alias->owners, 1, __ATOMIC_RELAXED) == 0)
        rt_fatal("vk: image alias read owner count exhausted");
    return alias;
}

void vk_texture_alias_read_use(VkTextureAliasRead *alias, uint64_t fence) {
    vk_texture_alias_read_retain(alias);
    vk_completion_add_owned(fence, image_alias_release, image_alias_cancel, alias);
}

VkImageView vk_texture_alias_read_view_locked(VkTextureAliasRead *alias, const VkImageViewCreateInfo *create) {
    if (create->image != alias->result.image || create->pNext || create->flags) return VK_NULL_HANDLE;
    if (alias->registration_only && !texture_alias_view_covered(create->subresourceRange, &alias->receiver_layout))
        return VK_NULL_HANDLE;
    if (alias->storage_seed && alias->result.type == VK_IMAGE_TYPE_3D &&
        (create->viewType != VK_IMAGE_VIEW_TYPE_3D || create->format != alias->result.format ||
         !storage_volume_mip(&alias->result, &create->subresourceRange) ||
         !texture_alias_view_covered(create->subresourceRange, &alias->receiver_layout))) return VK_NULL_HANDLE;
    for (uint32_t i = 0; i < alias->view_count; ++i) {
        const struct ImageAliasView *view = &alias->views[i];
        if (view->create.viewType == create->viewType && view->create.format == create->format &&
            !memcmp(&view->create.components, &create->components, sizeof create->components) &&
            !memcmp(&view->create.subresourceRange, &create->subresourceRange, sizeof create->subresourceRange))
            return view->view;
    }
    if (alias->view_count == VK_POOL_KINDS) return VK_NULL_HANDLE;
    VkImageView view;
    if (vkCreateImageView(vk_ctx()->device, create, NULL, &view) != VK_SUCCESS) return VK_NULL_HANDLE;
    alias->views[alias->view_count++] = (struct ImageAliasView){*create, view};
    return view;
}

static int image_alias_bound_depth_current(const Tex *e, VkImage image) {
    return e && e->pub.image == image && e->pub.aspect == VK_IMAGE_ASPECT_DEPTH_BIT &&
        alias_depth_format(e->t.d.format) == e->pub.format && !e->pub.gone &&
        e->bound_to && e->bound_alias_whole && e->image_device_count &&
        e->image_device_count == e->image_mapped_hold_count &&
        vk_mem_image_alias_current(image, e->pub.addr, e->image_device_size, e->bound_to,
                                  e->image_device_intervals, e->image_device_count);
}

static RcRegistryResult image_alias_stage_buffer(VkTextureAliasRead *alias, uint32_t index) {
    const RcRegistryNativeImageSnapshotFragment *fragment = &alias->fragments[index];
    const RcRegistryNativeImageFragment *f = &fragment->fragment;
    if (!alias->baseline || f->binding.image || fragment->baseline == UINT32_MAX) return RC_REGISTRY_INVALID;
    VkBuffer buffer;
    VkDeviceSize offset;
    const uint64_t bytes = f->interval.range.size;
    if (!vk_mem_image_alias_baseline_source(alias->baseline, fragment->baseline, fragment->native_buffer,
                                            bytes, &buffer, &offset)) return RC_REGISTRY_STALE;
    // A raw read copies only its own proved bytes. It cannot round into an image-owned interval.
    if (offset != fragment->native_buffer.offset) return RC_REGISTRY_STALE;
    if (!buffer || !bytes) return RC_REGISTRY_UNSUPPORTED;
    const uint64_t stage_offset = alias->stage_bytes;
    if (stage_offset > VK_TEXTURE_ALIAS_MAX_BYTES ||
        bytes > VK_TEXTURE_ALIAS_MAX_BYTES - stage_offset) return RC_REGISTRY_CAPACITY;
    alias->buffer_copies[alias->buffer_count++] = (ImageAliasBufferCopy){buffer, {offset, stage_offset, bytes}, index};
    alias->stage_bytes = stage_offset + bytes;
    alias->slices[index] = (VkTextureAliasSlice){.covered = f->interval.range, .writer_address = stage_offset,
                                             .source = alias->source_count, .demand = f->demand};
    return RC_REGISTRY_OK;
}

static int native_texture_output_contains(const NativeTextureOutput *owner,
                                          const RcRegistryNativeImageFragment *fragment) {
    const RcInterval part = fragment->interval;
    for (uint32_t i = 0; i < owner->mapping_count; i++) {
        const RcInterval mapping = owner->mapping[i];
        if (fragment->binding.hold.id != owner->holds[i].id || fragment->binding.hold.index != owner->holds[i].index ||
            part.mapping != mapping.mapping || part.range.backing != mapping.range.backing ||
            part.address < mapping.address || part.range.size > mapping.range.size) continue;
        const uint64_t offset = part.address - mapping.address;
        if (offset <= mapping.range.size - part.range.size && part.range.offset == mapping.range.offset + offset)
            return 1;
    }
    return 0;
}

static int image_alias_compare_handles(const void *left, const void *right) {
    const uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
    return a < b ? -1 : a > b;
}

static RcRegistryResult image_alias_source_storage(VkTextureAliasRead *alias, uint64_t *keys) {
    uint32_t images = 0, raw = 0;
    for (uint32_t i = 0; i < alias->fragment_count; i++) {
        const RcRegistryNativeImageSnapshotFragment *fragment = &alias->fragments[i];
        if (fragment->native_buffer.allocation) raw++;
        else if (fragment->fragment.binding.image) keys[images++] = fragment->fragment.binding.image;
        else return RC_REGISTRY_INVALID;
    }
    qsort(keys, images, sizeof *keys, image_alias_compare_handles);
    uint32_t unique = 0;
    for (uint32_t i = 0; i < images; i++)
        if (!unique || keys[i] != keys[unique - 1]) keys[unique++] = keys[i];
    const uint64_t bytes = (uint64_t)unique * sizeof *alias->sources + (uint64_t)raw * sizeof *alias->buffer_copies +
        ((uint64_t)unique + (raw != 0)) * sizeof *alias->source_bytes;
    if (!bytes || bytes > SIZE_MAX) return RC_REGISTRY_CAPACITY;
    void *memory;
    if (vk_replay_metadata_allocate((size_t)bytes, 1, RC_BUDGET_TEXTURE, &alias->source_ticket, &memory) != VK_SUCCESS)
        return RC_REGISTRY_CAPACITY;
    alias->source_count = unique;
    alias->sources = memory;
    alias->buffer_copies = (ImageAliasBufferCopy *)(alias->sources + unique);
    alias->source_bytes = (VkTextureAliasBytes *)(alias->buffer_copies + raw);
    return RC_REGISTRY_OK;
}

static uint32_t image_alias_source_index(const uint64_t *keys, uint32_t count, uint64_t image) {
    uint32_t begin = 0, end = count;
    while (begin < end) {
        const uint32_t middle = begin + (end - begin) / 2;
        if (keys[middle] < image) begin = middle + 1;
        else end = middle;
    }
    return begin;
}

static RcRegistryResult image_alias_capture_source_table(VkTextureAliasRead *alias, const uint64_t *keys,
                                                         int retain, VkTextureAliasFailure *failure) {
    for (uint32_t i = 0; i < alias->fragment_count; i++) {
        const RcRegistryNativeImageSnapshotFragment *fragment = &alias->fragments[i];
        const RcRegistryNativeImageFragment *f = &fragment->fragment;
        if (f->demand >= alias->demand_count) return RC_REGISTRY_INVALID;
        const RcInterval *demand = &alias->demands[f->demand];
        const RcSourceRange part = f->interval.range;
        if (!rc_range_valid(part) || part.backing != demand->range.backing ||
            part.offset < demand->range.offset || part.size > demand->range.size ||
            part.offset - demand->range.offset > demand->range.size - part.size) return RC_REGISTRY_INVALID;
        if (fragment->native_buffer.allocation) {
            if (failure) {
                failure->receiver = (RcInterval){.address = demand->address + (part.offset - demand->range.offset),
                    .mapping = demand->mapping, .range = part};
                failure->coverage = (RcRegistryNativeImageFailure){.interval = failure->receiver,
                    .selected_output = f->output, .demand = f->demand};
            }
            if (alias->raw_upload) {
                if (f->binding.image || fragment->baseline == UINT32_MAX) return RC_REGISTRY_INVALID;
            } else {
                RcRegistryResult result = image_alias_stage_buffer(alias, i);
                if (result != RC_REGISTRY_OK) return result;
            }
            continue;
        }
        if (!f->binding.image || fragment->baseline != UINT32_MAX) return RC_REGISTRY_INVALID;
        VkImage image = (VkImage)(uintptr_t)f->binding.image;
        const NativeTextureOutput *owner = nvn_hm_get(&alias_fragment_owners, &image);
        if (owner && !owner->entry && !native_texture_output_contains(owner, f)) return RC_REGISTRY_STALE;
        const uint32_t known = image_alias_source_index(keys, alias->source_count, f->binding.image);
        if (known == alias->source_count || keys[known] != f->binding.image) return RC_REGISTRY_INVALID;
        ImageAliasSource *source = &alias->sources[known];
        if (!source->image.image) {
            if (failure) {
                const RcInterval *demand = &alias->demands[f->demand];
                failure->receiver = (RcInterval){.address = demand->address + (f->interval.range.offset - demand->range.offset),
                    .mapping = demand->mapping, .range = f->interval.range};
                failure->coverage = (RcRegistryNativeImageFailure){.interval = failure->receiver,
                    .selected = f->binding, .selected_output = f->output, .demand = f->demand};
            }
            const Tex *entry = owner ? owner->entry : nvn_hm_get(&bound_alias_owners, &image);
            if (owner ? (entry ? !image_alias_source_current(entry) : !owner->allocation) :
                !image_alias_bound_depth_current(entry, image)) return RC_REGISTRY_STALE;
            const VkTexImage *shape = entry ? &entry->pub : &owner->image;
            const nvn_texdesc *descriptor = entry ? &entry->t.d : &owner->descriptor;
            const TexVkFormat *format = entry ? &entry->f : &owner->format;
            source->bound = owner == NULL;
            if (alias->cpu_handed) {
                if (!owner || !entry || !entry->content_revision || !entry->sample_general_revision ||
                    entry->pending_write || entry->pin_detached) return RC_REGISTRY_UNSUPPORTED;
                source->cpu_serial = entry->t.serial;
                source->cpu_revision = entry->content_revision;
                source->cpu_layout = entry->sample_general_revision;
            }
            source->guest_bytes = entry ? entry->t.L.size : owner->guest_bytes;
            if (!image_alias_layout_for(shape, descriptor, format, source->guest_bytes, &source->layout))
                return RC_REGISTRY_UNSUPPORTED;
            source->stage_offset = (alias->stage_bytes + 15) & ~UINT64_C(15);
            source->workspace_offset = alias->workspace_bytes;
            if (source->stage_offset > VK_TEXTURE_ALIAS_MAX_BYTES ||
                source->layout.bytes > VK_TEXTURE_ALIAS_MAX_BYTES - source->stage_offset ||
                source->guest_bytes > VK_TEXTURE_ALIAS_MAX_BYTES - alias->workspace_bytes) return RC_REGISTRY_CAPACITY;
            alias->stage_bytes = source->stage_offset + source->layout.bytes;
            alias->workspace_bytes += source->guest_bytes;
            source->image = *shape;
            source->desc = *descriptor;
            if (retain) {
                source->hold = vk_mem_image_hold(image);
                if (!source->hold) return RC_REGISTRY_STALE;
            }
        }
        alias->slices[i] = (VkTextureAliasSlice){.covered = f->interval.range, .writer_address = f->interval.address,
                                               .source = known, .demand = f->demand};
    }
    if (!alias->buffer_count && !alias->raw_upload) vk_mem_image_alias_baseline_release(&alias->baseline);
    return alias->source_count || alias->buffer_count || alias->raw_upload ? RC_REGISTRY_OK : RC_REGISTRY_STALE;
}

static RcRegistryResult image_alias_capture_sources(VkTextureAliasRead *alias, int retain, VkTextureAliasFailure *failure) {
    const uint64_t bytes = (uint64_t)alias->fragment_count * sizeof(uint64_t);
    if (!bytes || bytes > SIZE_MAX) return RC_REGISTRY_CAPACITY;
    RcBudgetTicket key_ticket = {0};
    void *memory;
    if (vk_replay_metadata_allocate((size_t)bytes, 0, RC_BUDGET_TEXTURE, &key_ticket, &memory) != VK_SUCCESS)
        return RC_REGISTRY_CAPACITY;
    uint64_t *keys = memory;
    RcRegistryResult status = image_alias_source_storage(alias, keys);
    if (status == RC_REGISTRY_OK) status = image_alias_capture_source_table(alias, keys, retain, failure);
    vk_replay_metadata_free(keys, &key_ticket);
    return status;
}

static int image_alias_refuse(VkTextureAliasFailure *out, VkTextureAliasPhase phase, RcRegistryResult status,
                             RcInterval receiver) {
    if (out) {
        out->phase = phase;
        out->status = status;
        out->receiver = receiver;
    }
    return -1;
}

static int image_alias_refuse_layout(VkTextureAliasFailure *out, RcInterval receiver, const char *gate) {
    if (out) out->layout_gate = gate;
    return image_alias_refuse(out, VK_TEXTURE_ALIAS_LAYOUT, RC_REGISTRY_UNSUPPORTED, receiver);
}

typedef struct {
    const tex_t *texture;
    TexKey key;
    ImgKey placement;
    VkTexImage image;
    const RcInterval *mapping;
    uint32_t mapping_count;
    const view_t *view;
    const VkImageSubresourceRange *load_planes;
    VkMemImageAliasBaseline **prepared_baseline;
    const RcInterval *transfer_demand;
    uint32_t transfer_demand_count;
    int allow_rgba8_linear_view, allow_submitted_raw;
} ImageAliasReceiver;

static int image_alias_finish_upload_layout(VkTextureAliasRead *alias) {
    const uint64_t offset = (alias->stage_bytes + 15) & ~UINT64_C(15);
    if (offset > VK_TEXTURE_ALIAS_MAX_BYTES || alias->receiver_layout.bytes > VK_TEXTURE_ALIAS_MAX_BYTES - offset)
        return 0;
    alias->upload_offset = offset;
    alias->stage_bytes = offset + alias->receiver_layout.bytes;
    return 1;
}

static int image_alias_read_prepare_locked(const ImageAliasReceiver *receiver, const Tex *target_entry,
    VkTextureAliasRead **out, VkTexImage *shape, int force, int target, VkTextureAliasFailure *failure) {
    const tex_t *t = receiver->texture;
    const RcInterval mapped = receiver->mapping[0];
    const int prospective = target_entry == NULL;
    RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read))
        return image_alias_refuse(failure, VK_TEXTURE_ALIAS_ORDER, RC_REGISTRY_INVALID, mapped);
    VkTextureAliasRead *alias = calloc(1, sizeof *alias);
    if (!alias) return image_alias_refuse(failure, VK_TEXTURE_ALIAS_CAPACITY, RC_REGISTRY_CAPACITY, mapped);
    alias->owners = 1;
    alias->read = read;
    alias->key = receiver->key;
    alias->result = receiver->image;
    VkImage original = receiver->image.image;
    alias->transfer_source = receiver->transfer_demand != NULL;
    alias->registration_only = prospective && !alias->transfer_source;
    if (target == 1) alias->target_hold = vk_mem_image_hold(original);
    else alias->result.image = VK_NULL_HANDLE;
    if (target == 2) {
        alias->predecessor = original;
        alias->predecessor_serial = target_entry->t.serial;
        alias->predecessor_dormant = target_entry->released;
        alias->predecessor_revision = target_entry->content_revision;
        alias->predecessor_hold = vk_mem_image_hold(original);
    }
    alias->result.bound = 0;
    alias->placement = receiver->placement;
    if (receiver->load_planes) alias->load_planes = *receiver->load_planes;
    alias->guest_bytes = t->L.size;
    alias->workspace_bytes = alias->guest_bytes;
    alias->mapping_count = receiver->mapping_count;
    alias->receiver_mapping = malloc(alias->mapping_count * sizeof *alias->receiver_mapping);
    alias->demands = malloc(IMAGE_ALIAS_MAX_WRITE_FRAGMENTS * sizeof *alias->demands);
    if (!alias->receiver_mapping || !alias->demands) {
        image_alias_release(alias);
        return image_alias_refuse(failure, VK_TEXTURE_ALIAS_CAPACITY, RC_REGISTRY_CAPACITY, mapped);
    }
    memcpy(alias->receiver_mapping, receiver->mapping, alias->mapping_count * sizeof *alias->receiver_mapping);
    if (receiver->prepared_baseline) {
        alias->baseline = *receiver->prepared_baseline;
        *receiver->prepared_baseline = NULL;
    }
    int layout = prospective ? texture_alias_layout(&t->d, &receiver->image, &alias->receiver_layout)
                             : image_alias_material_layout(target_entry, &alias->receiver_layout);
    const int planes = layout && (receiver->load_planes ?
        texture_alias_clear_planes(alias->load_planes, &receiver->image, &alias->receiver_layout) :
        texture_alias_selected_planes(receiver->view, &receiver->image, &alias->receiver_layout));
    int demand = 0;
    if (planes && receiver->transfer_demand) {
        alias->demand_count = receiver->transfer_demand_count;
        memcpy(alias->demands, receiver->transfer_demand, alias->demand_count * sizeof *alias->demands);
        demand = 1;
    } else if (planes) {
        demand = texture_alias_demand(&t->d, &alias->receiver_layout, alias->receiver_mapping, alias->mapping_count,
            alias->result.addr, alias->guest_bytes, alias->demands, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &alias->demand_count);
    }
    if (!demand) {
        const int required = !prospective || alias->baseline ||
            rc_registry_native_image_buffer_requires_coverage(rc_registry_runtime(), receiver->mapping, receiver->mapping_count, read);
        image_alias_release(alias);
        return required ?
            image_alias_refuse_layout(failure, mapped, !layout ? "native-layout" : !planes ? "selected-planes" : "mapped-demand") : 0;
    }
    // Only a projected meaningful byte can require reconstruction. A retained RAW receipt can
    // independently prove the texels even when all image projections are confined to padding.
    if (prospective && !out && !rc_registry_native_image_has_prior_projection(
            rc_registry_runtime(), alias->demands, alias->demand_count, read)) {
        image_alias_release(alias);
        return 0;
    }
    const int projected = prospective && rc_registry_native_image_buffer_requires_coverage(
        rc_registry_runtime(), alias->demands, alias->demand_count, read);
    // Physically bound snapshot donors are supported only for exact depth. For an ordinary
    // color registration with no independent image authority, seek a RAW receipt first.
    const int image_first = !prospective || projected || receiver->image.aspect == VK_IMAGE_ASPECT_DEPTH_BIT;
    RcRegistryNativeImageFailure local_detail = {.gate = RC_NATIVE_IMAGE_READ_NO_PRODUCER};
    RcRegistryNativeImageFailure *detail = failure ? &failure->coverage : &local_detail;
    RcRegistryResult coverage = RC_REGISTRY_BLOCKED;
    if (image_first) {
        alias->fragments = malloc(IMAGE_ALIAS_MAX_WRITE_FRAGMENTS * sizeof *alias->fragments);
        if (!alias->fragments) {
            image_alias_release(alias);
            return image_alias_refuse(failure, VK_TEXTURE_ALIAS_CAPACITY, RC_REGISTRY_CAPACITY, mapped);
        }
        coverage = rc_registry_native_image_snapshot_mixed(rc_registry_runtime(), alias->demands, alias->demand_count,
            NULL, 0, read, alias->fragments, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &alias->fragment_count, detail);
    }
    if (coverage == RC_REGISTRY_BLOCKED && out) {
        // The existing image-only path needs no raw provider. An uncovered part can
        // proceed only with a positive native allocation and initialization receipt.
        RcRegistryResult captured = alias->baseline ? RC_REGISTRY_OK :
            vk_mem_image_alias_baseline_capture(alias->result.addr, alias->guest_bytes,
                alias->receiver_mapping, alias->mapping_count, read, &alias->baseline);
        if (captured == RC_REGISTRY_OK && !alias->baseline && receiver->allow_submitted_raw)
            captured = vk_mem_image_alias_baseline_capture_submitted(alias->result.addr, alias->guest_bytes,
                alias->receiver_mapping, alias->mapping_count, read, &alias->baseline, &alias->raw_upload);
        if (failure) {
            failure->raw_attempted = 1;
            failure->raw_status = captured;
        }
        if (captured == RC_REGISTRY_OK && alias->baseline) {
            if (!alias->fragments)
                alias->fragments = malloc(IMAGE_ALIAS_MAX_WRITE_FRAGMENTS * sizeof *alias->fragments);
            if (!alias->fragments) {
                image_alias_release(alias);
                return image_alias_refuse(failure, VK_TEXTURE_ALIAS_CAPACITY, RC_REGISTRY_CAPACITY, mapped);
            }
            uint32_t count;
            const RcRegistryBufferSpan *spans = alias->raw_upload ?
                vk_mem_image_alias_baseline_submitted_spans(alias->baseline, alias->raw_upload, &count) :
                vk_mem_image_alias_baseline_spans(alias->baseline, &count);
            if (alias->raw_upload && !count) {
                image_alias_release(alias);
                return image_alias_refuse(failure, VK_TEXTURE_ALIAS_MAPPING, RC_REGISTRY_STALE, mapped);
            }
            if (failure && count) {
                failure->raw_spans = count;
                failure->raw_origin = spans[0].native;
            }
            coverage = rc_registry_native_image_snapshot_mixed(rc_registry_runtime(), alias->demands, alias->demand_count,
                spans, count, read, alias->fragments, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &alias->fragment_count, detail);
            if (coverage == RC_REGISTRY_OK && alias->raw_upload) {
                int raw_selected = 0;
                for (uint32_t i = 0; i < alias->fragment_count; i++)
                    raw_selected |= alias->fragments[i].native_buffer.allocation != 0;
                if (!raw_selected) alias->raw_upload = 0;
            }
        } else if (captured != RC_REGISTRY_OK) {
            coverage = captured;
        } else if (prospective && !projected && (!image_first || detail->gate == RC_NATIVE_IMAGE_READ_NO_PRODUCER)) {
            image_alias_release(alias);
            return 0;
        }
    }
    if (coverage != RC_REGISTRY_OK) {
        image_alias_release(alias);
        return image_alias_refuse(failure, VK_TEXTURE_ALIAS_COVERAGE, coverage,
                                  detail->interval.mapping ? detail->interval : mapped);
    }
    // The original live texture path is sufficient when that very VkImage supplies every demanded byte.
    int reconstruct = force || prospective;
    for (uint32_t i = 0; i < alias->fragment_count; i++)
        reconstruct |= alias->fragments[i].fragment.binding.image != (uint64_t)(uintptr_t)original;
    if (!reconstruct) {
        image_alias_release(alias);
        return 0;
    }
    if (out) {
        alias->receiver = nvn_texture_pin_acquire(t);
        alias->current = malloc(alias->fragment_count * sizeof *alias->current);
    }
    alias->slices = malloc(alias->fragment_count * sizeof *alias->slices);
    if ((out && (!alias->receiver || !alias->current)) || !alias->slices) {
        image_alias_release(alias);
        return image_alias_refuse(failure, VK_TEXTURE_ALIAS_CAPACITY, RC_REGISTRY_CAPACITY, mapped);
    }
    RcRegistryResult sources = image_alias_capture_sources(alias, out != NULL, failure);
    if (sources != RC_REGISTRY_OK) {
        image_alias_release(alias);
        return image_alias_refuse(failure, sources == RC_REGISTRY_CAPACITY ? VK_TEXTURE_ALIAS_CAPACITY : VK_TEXTURE_ALIAS_OWNER,
                                  sources, failure && failure->receiver.mapping ? failure->receiver : mapped);
    }
    if (!alias->raw_upload && !image_alias_finish_upload_layout(alias)) {
        image_alias_release(alias);
        return image_alias_refuse(failure, VK_TEXTURE_ALIAS_CAPACITY, RC_REGISTRY_CAPACITY, mapped);
    }
    if (failure) {
        failure->receiver = (RcInterval){0};
        failure->coverage = (RcRegistryNativeImageFailure){0};
    }
    if (out) {
        *shape = alias->result;
        *out = alias;
    } else image_alias_release(alias);
    return 1;
}

// Clip the already captured hull mapping to the intervals the transfer actually reads.
static uint32_t image_alias_buffer_rows(const RcInterval *mapping, uint32_t count, uint64_t address,
    uint64_t bytes, uint64_t row_bytes, uint64_t stride, RcInterval *demand, uint32_t capacity) {
    uint32_t used = 0, part = 0;
    for (uint64_t row = 0; row <= bytes - row_bytes;) {
        uint64_t next = address + row, limit = next + row_bytes;
        while (next < limit) {
            while (part < count && mapping[part].address + mapping[part].range.size <= next) ++part;
            if (part == count || mapping[part].address > next || used == capacity) return 0;
            RcInterval interval = mapping[part];
            const uint64_t skip = next - interval.address;
            interval.address = next;
            interval.range.offset += skip;
            interval.range.size -= skip;
            if (interval.range.size > limit - next) interval.range.size = limit - next;
            demand[used++] = interval;
            next += interval.range.size;
        }
        if (bytes - row - row_bytes < stride) break;
        row += stride;
    }
    return used;
}

RcRegistryResult vk_texture_alias_buffer_capture_rows(const VkMemSpanCapture *capture, const VkMemSpan *selected,
    uint64_t address, uint64_t bytes, uint64_t row_bytes, uint64_t stride,
    VkTextureAliasRead **out, VkTextureAliasFailure *failure) {
    if (!capture || !selected || !out || *out || !row_bytes || row_bytes > bytes || stride < row_bytes ||
        (bytes - row_bytes) % stride || bytes > selected->avail || bytes > UINT64_MAX - address)
        return RC_REGISTRY_INVALID;
    if (selected->cls != VK_MCLS_DEVICE) return RC_REGISTRY_OK;
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_open(rc_registry_runtime(), read)) return RC_REGISTRY_STALE;
    RcInterval *mapping;
    uint32_t count = vk_mem_span_capture_device_intervals(capture, selected, address, bytes, &mapping);
    if (!count) return RC_REGISTRY_STALE;
    if (!rc_registry_native_image_buffer_requires_coverage(rc_registry_runtime(), mapping, count, read)) {
        free(mapping);
        return RC_REGISTRY_OK;
    }
    if (count > IMAGE_ALIAS_MAX_WRITE_FRAGMENTS || bytes > VK_TEXTURE_ALIAS_MAX_BYTES) {
        free(mapping);
        return RC_REGISTRY_CAPACITY;
    }
    VkTextureAliasRead *alias = calloc(1, sizeof *alias);
    if (!alias) { free(mapping); return RC_REGISTRY_CAPACITY; }
    alias->owners = 1;
    alias->read = read;
    alias->result.addr = address;
    alias->guest_bytes = alias->workspace_bytes = bytes;
    alias->raw_source = *selected;
    alias->raw_output = 1;
    alias->sparse_buffer_rows = stride != row_bytes && row_bytes < bytes;
    alias->receiver_mapping = mapping;
    alias->mapping_count = count;
    const uint32_t capacity = alias->sparse_buffer_rows ? IMAGE_ALIAS_MAX_WRITE_FRAGMENTS : count;
    alias->demands = malloc((size_t)capacity * sizeof *alias->demands);
    alias->fragments = malloc(IMAGE_ALIAS_MAX_WRITE_FRAGMENTS * sizeof *alias->fragments);
    alias->current = malloc(IMAGE_ALIAS_MAX_WRITE_FRAGMENTS * sizeof *alias->current);
    alias->slices = malloc(IMAGE_ALIAS_MAX_WRITE_FRAGMENTS * sizeof *alias->slices);
    RcRegistryResult status = RC_REGISTRY_CAPACITY;
    if (!alias->demands || !alias->fragments || !alias->current || !alias->slices) goto fail;
    if (alias->sparse_buffer_rows) {
        alias->demand_count = image_alias_buffer_rows(mapping, count, address, bytes, row_bytes, stride, alias->demands, capacity);
        if (!alias->demand_count) goto fail;
        if (!rc_registry_native_image_buffer_requires_coverage(rc_registry_runtime(), alias->demands, alias->demand_count, read)) {
            status = RC_REGISTRY_OK;
            goto fail;
        }
    } else {
        alias->demand_count = count;
        memcpy(alias->demands, mapping, (size_t)count * sizeof *mapping);
    }
    RcRegistryNativeImageFailure *detail = failure ? &failure->coverage : NULL;
    lock();
    status = rc_registry_native_image_snapshot_mixed(rc_registry_runtime(), alias->demands, alias->demand_count,
        NULL, 0, read, alias->fragments, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &alias->fragment_count, detail);
    if (status == RC_REGISTRY_BLOCKED) {
        RcRegistryResult captured = vk_mem_image_alias_baseline_capture(address, bytes, mapping, count, read,
                                                                        &alias->baseline);
        if (captured == RC_REGISTRY_OK && alias->baseline) {
            uint32_t spans_count;
            const RcRegistryBufferSpan *spans = vk_mem_image_alias_baseline_spans(alias->baseline, &spans_count);
            status = rc_registry_native_image_snapshot_mixed(rc_registry_runtime(), alias->demands, alias->demand_count,
                spans, spans_count, read, alias->fragments, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &alias->fragment_count,
                detail);
        } else if (captured != RC_REGISTRY_OK) status = captured;
    }
    int selected_image = 0;
    if (status == RC_REGISTRY_OK) {
        for (uint32_t i = 0; i < alias->fragment_count; i++)
            selected_image |= alias->fragments[i].fragment.binding.image != 0;
        if (selected_image) status = image_alias_capture_sources(alias, 1, failure);
    }
    unlock();
    if (!selected_image || status != RC_REGISTRY_OK) goto fail;
    alias->upload_offset = (alias->stage_bytes + 15) & ~UINT64_C(15);
    if (alias->upload_offset > VK_TEXTURE_ALIAS_MAX_BYTES || bytes > VK_TEXTURE_ALIAS_MAX_BYTES - alias->upload_offset) {
        status = RC_REGISTRY_CAPACITY;
        goto fail;
    }
    alias->stage_bytes = alias->upload_offset + bytes;
    *out = alias;
    return RC_REGISTRY_OK;
fail:
    image_alias_release(alias);
    return status;
}

RcRegistryResult vk_texture_alias_buffer_capture(const VkMemSpanCapture *capture, const VkMemSpan *selected,
    uint64_t address, uint64_t bytes, VkTextureAliasRead **out, VkTextureAliasFailure *failure) {
    return vk_texture_alias_buffer_capture_rows(capture, selected, address, bytes, bytes, bytes, out, failure);
}

static int image_alias_read_capture_locked(const tex_t *t, const Tex *e, VkTextureAliasRead **out,
    VkTexImage *shape, int force, int target, const VkImageSubresourceRange *load_planes,
    VkMemImageAliasBaseline **baseline, VkTextureAliasFailure *failure) {
    if (!e || (!target && !e->alias_fragment_owner && !e->pub.preserve_pool_bytes)) return 0;
    const RcInterval mapped = e->image_private_mapping_count ? e->image_private_mapping[0] : (RcInterval){0};
    if (!image_alias_placement_current(e))
        return image_alias_refuse(failure, VK_TEXTURE_ALIAS_MAPPING, RC_REGISTRY_STALE, mapped);
    ImageAliasReceiver receiver = {.texture = t, .key = e->key, .placement = e->ik, .image = e->pub,
        .mapping = e->image_private_mapping, .mapping_count = e->image_private_mapping_count,
        .load_planes = load_planes, .prepared_baseline = baseline};
    return image_alias_read_prepare_locked(&receiver, e, out, shape, force, target, failure);
}

int vk_texture_alias_read_capture(const tex_t *t, VkTextureAliasRead **out, VkTexImage *shape,
                                   VkTextureAliasFailure *failure) {
    if (!t || !t->mem || !t->serial || !nvn_gpu_only((uintptr_t)t->mem)) return 0;
    TexKey key;
    make_key(t, &key);
    lock();
    const Tex *e = nvn_hm_get(&by_key, &key);
    int captured = e && e->t.serial == t->serial ? image_alias_read_capture_locked(t, e, out, shape, 0, 0, NULL, NULL, failure) : 0;
    unlock();
    return captured;
}

int vk_texture_transfer_source_geometry(const tex_t *t, VkTexImage *shape) {
    if (!t || !t->mem || !nvn_gpu_only((uintptr_t)t->mem)) return 0;
    TexKey key;
    make_key(t, &key);
    lock();
    const Tex *entry = nvn_texture_pin_attachment(t);
    if (!entry) entry = nvn_hm_get(&by_key, &key);
    const int native = entry && entry->t.serial == t->serial && entry->pub.image && !entry->pub.gone;
    if (native) *shape = entry->pub;
    unlock();
    if (!native && !vk_texture_transfer_write_geometry(t, shape)) return 0;
    shape->addr = (uintptr_t)t->mem;
    return 1;
}

static int texture_transfer_input_demand(const tex_t *t, const VkTexImage *shape, VkImageSubresourceLayers layers,
        const NVNcopyRegion *box, const RcInterval *mapping, uint32_t count, RcInterval *intervals, uint32_t *used) {
    VkTextureAliasDemand demand;
    int bw, bh;
    const unsigned bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (!bpb || bw <= 0 || bh <= 0 || !layers.layerCount || layers.aspectMask != shape->aspect ||
        layers.mipLevel >= shape->levels || layers.baseArrayLayer >= shape->layers ||
        layers.layerCount > shape->layers - layers.baseArrayLayer || box->xoffset < 0 || box->yoffset < 0 ||
        box->zoffset < 0 || box->width <= 0 || box->height <= 0 || box->depth <= 0 ||
        box->xoffset % bw || box->yoffset % bh || !texture_alias_demand_setup(mapping, count, shape->addr, t->L.size,
            intervals, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &demand)) return 0;

    const uint64_t x = (uint64_t)(box->xoffset / bw) * bpb;
    const uint64_t width = (((uint64_t)box->width + bw - 1) / bw) * bpb;
    const uint32_t y = (uint32_t)(box->yoffset / bh);
    const uint32_t rows = (uint32_t)(((uint64_t)box->height + bh - 1) / bh);
    if (x > UINT32_MAX || width > UINT32_MAX) return 0;
    const int volume = shape->type == VK_IMAGE_TYPE_3D;
    const uint32_t first = volume ? (uint32_t)box->zoffset : 0;
    const uint32_t slices = volume ? (uint32_t)box->depth : 1;
    for (uint32_t l = 0; l < layers.layerCount && !demand.failed; l++)
        for (uint32_t z = 0; z < slices && !demand.failed; z++)
            if (nvn_texels_box_ranges(&t->d, layers.mipLevel, layers.baseArrayLayer + l, (uint32_t)x, y, first + z,
                    (uint32_t)width, rows, texture_alias_demand_range, &demand)) return 0;
    *used = demand.count;
    return !demand.failed && demand.count != 0;
}

static int transfer_input_mapping(const tex_t *t, RcInterval **mapping, uint32_t *count) {
    VkMemSpan span;
    const uint64_t address = (uintptr_t)t->mem;
    *mapping = NULL;
    *count = vk_mem_lookup(address, t->L.size, &span) ?
        vk_mem_device_intervals(&span, address, t->L.size, mapping) : 0;
    return *count != 0;
}

int vk_texture_transfer_input_capture(const tex_t *t, const VkTexImage *shape, VkImageSubresourceLayers layers,
        const NVNcopyRegion *box, VkTextureTransferInput *input, VkTextureAliasFailure *failure) {
    const RcRegistryPosition read = vk_exec_resource_position();
    RcRegistry *registry = rc_registry_runtime();
    RcInterval *mapping;
    uint32_t count;
    if (!transfer_input_mapping(t, &mapping, &count))
        return image_alias_refuse(failure, VK_TEXTURE_ALIAS_MAPPING, RC_REGISTRY_STALE, (RcInterval){0});
    int status = 0;
    RcInterval *intervals = NULL;
    if (!rc_registry_native_image_buffer_requires_coverage(registry, mapping, count, read)) goto done;
    intervals = malloc(IMAGE_ALIAS_MAX_WRITE_FRAGMENTS * sizeof *intervals);
    if (!intervals) {
        status = image_alias_refuse(failure, VK_TEXTURE_ALIAS_CAPACITY, RC_REGISTRY_CAPACITY, mapping[0]);
        goto done;
    }
    uint32_t used = 0;
    if (shape->scale > 1 || shape->skip || !texture_transfer_input_demand(t, shape, layers, box, mapping, count, intervals, &used)) {
        status = image_alias_refuse_layout(failure, mapping[0], "transfer-rectangle");
        goto done;
    }
    if (!rc_registry_native_image_buffer_requires_coverage(registry, intervals, used, read)) goto done;

    lock();
    VkTexImage resident = {0};
    if (shape->image && rc_registry_native_image_covers(registry, (uintptr_t)shape->image, intervals, used, read))
        input->resident = vk_texture_transfer_read_capture(t, &resident);
    if (input->resident && resident.image == shape->image && resident.format == shape->format &&
        resident.width == shape->width && resident.height == shape->height && resident.depth == shape->depth &&
        resident.scale == shape->scale) {
        input->image = resident;
        status = 1;
    } else {
        vk_texture_present_release(input->resident);
        input->resident = NULL;
        TexVkFormat format;
        if (shape->samples != 1 || !tex_vk_format(t->d.format, &format) ||
            format.vk != shape->format || format.ideal != shape->format || format.astc_bw || format.astc_bc ||
            format.expand_rgb || format.stencil || t->L.size > VK_TEXTURE_ALIAS_MAX_BYTES) {
            status = image_alias_refuse_layout(failure, mapping[0], "transfer-representation");
        } else {
            ImageAliasReceiver receiver = {.texture = t, .mapping = mapping, .mapping_count = count, .image = *shape,
                .transfer_demand = intervals, .transfer_demand_count = used, .allow_submitted_raw = 1};
            const VkImageSubresourceRange planes = {layers.aspectMask, layers.mipLevel, 1,
                                                     layers.baseArrayLayer, layers.layerCount};
            receiver.load_planes = &planes;
            make_key(t, &receiver.key);
            receiver.image.image = VK_NULL_HANDLE;
            receiver.image.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            receiver.placement = (ImgKey){.type = shape->type, .format = shape->format, .w = shape->width,
                .h = shape->height, .d = shape->depth, .levels = shape->levels, .layers = shape->layers,
                .samples = 1, .usage = receiver.image.usage};
            status = image_alias_read_prepare_locked(&receiver, NULL, &input->alias, &input->image, 1, 0, failure);
        }
    }
    unlock();
    if (status > 0) {
        input->texture = t;
        input->read = read;
        if (input->resident) {
            input->mapping = mapping;
            input->mapping_count = count;
            input->demand = intervals;
            input->demand_count = used;
            mapping = NULL;
            intervals = NULL;
        }
    }
done:
    free(intervals);
    free(mapping);
    return status;
}

int vk_texture_transfer_input_current(const VkTextureTransferInput *input) {
    if (!input->texture) return 1;
    if (rc_registry_position_compare(input->read, vk_exec_resource_position())) return 0;
    if (input->alias) return vk_texture_alias_read_current(input->alias);
    if (!vk_texture_transfer_read_current(input->resident, input->image.image)) return 0;
    return image_alias_guest_mapping_current(input->image.addr, input->texture->L.size,
        input->mapping, input->mapping_count) && rc_registry_native_image_covers(rc_registry_runtime(),
            (uintptr_t)input->image.image, input->demand, input->demand_count, input->read);
}

int vk_texture_transfer_input_use(const VkTextureTransferInput *input) {
    if (!input->texture) return 1;
    lock();
    const int ready = vk_texture_transfer_input_current(input) &&
        (input->alias || vk_texture_record_selected_sample_locked(input->resident, input->image.image));
    unlock();
    return ready;
}

void vk_texture_transfer_input_cancel(VkTextureTransferInput *input) {
    vk_texture_alias_read_cancel(input->alias);
    vk_texture_present_release(input->resident);
    free(input->mapping);
    free(input->demand);
    *input = (VkTextureTransferInput){0};
}

static int image_alias_predecessor_matches(const VkTextureAliasRead *alias, const Tex *entry) {
    return entry && entry->t.serial == alias->predecessor_serial && entry->pub.image == alias->predecessor &&
        entry->content_revision == alias->predecessor_revision && entry->released == alias->predecessor_dormant &&
        !entry->retiring && !entry->pub.gone;
}

static int image_alias_sample_receiver_locked(int logical, const VkTextureAliasRead *alias);

static int storage_seed_cold(const Tex *texture) {
    // A compatibility clear only initialized the Vulkan allocation. An authored, uploaded or shared version
    // needs its own current coverage or a separate writable placement; it cannot be overwritten in place.
    return !texture->uploaded && !texture->up_retry && !texture->material && !texture->pin_owned &&
        !texture->pub.gpu_owned && !texture->alias_fragment_owner && !rc_registry_position_valid(texture->native_write);
}

static int storage_seed_receiver_current(const VkTextureAliasRead *alias, const Tex *destination) {
    return destination && !destination->released && !destination->retiring && !destination->superseded &&
        !destination->overwritten && !destination->pub.gone && destination->content_revision == alias->storage_revision &&
        destination->alloc && !destination->bound_to && !destination->material && !destination->pin_owned &&
        !destination->pub.fb_learned &&
        (alias->predecessor ? alias->predecessor_hold != NULL : alias->target_hold && storage_seed_cold(destination)) &&
        !__atomic_load_n(&alias->upload_canceled, __ATOMIC_ACQUIRE);
}

static int image_alias_fragment_equal(const RcRegistryNativeImageSnapshotFragment *a,
                                      const RcRegistryNativeImageSnapshotFragment *b) {
    const RcRegistryNativeImageFragment *x = &a->fragment, *y = &b->fragment;
    return x->demand == y->demand && x->interval.address == y->interval.address &&
        x->interval.mapping == y->interval.mapping && rc_range_equal(x->interval.range, y->interval.range) &&
        x->binding.image == y->binding.image && x->binding.hold.id == y->binding.hold.id &&
        x->binding.hold.index == y->binding.hold.index && !rc_registry_position_compare(x->output, y->output) &&
        a->baseline == b->baseline && a->native_buffer.allocation == b->native_buffer.allocation &&
        a->native_buffer.incarnation == b->native_buffer.incarnation && a->native_buffer.offset == b->native_buffer.offset;
}

static RcRegistryResult image_alias_snapshot(const VkTextureAliasRead *alias, const RcRegistryBufferSpan *spans,
    uint32_t count, RcRegistryPosition read, RcRegistryNativeImageSnapshotFragment *out, uint32_t capacity,
    uint32_t *received) {
    return alias->cpu_handed ?
        rc_registry_native_image_snapshot_handed(rc_registry_runtime(), alias->demands, alias->demand_count,
            spans, count, read, out, capacity, received, NULL) :
        rc_registry_native_image_snapshot_mixed(rc_registry_runtime(), alias->demands, alias->demand_count,
            spans, count, read, out, capacity, received, NULL);
}

static int image_alias_read_candidate_with(const VkTextureAliasRead *alias, RcRegistryPosition read,
    RcRegistryNativeImageSnapshotFragment *scratch, uint32_t capacity, uint64_t raw_progress) {
    lock();
    const Tex *destination = alias->raw_output || alias->registration_only || alias->transfer_source ? NULL :
        nvn_hm_get(&by_key, &alias->key);
    int exact;
    if (alias->raw_output) {
        RcInterval *mapping;
        uint32_t count = vk_mem_device_intervals(&alias->raw_source, alias->result.addr, alias->guest_bytes, &mapping);
        exact = count && count == alias->mapping_count;
        for (uint32_t i = 0; exact && i < count; i++)
            exact = mapping[i].address == alias->receiver_mapping[i].address &&
                mapping[i].mapping == alias->receiver_mapping[i].mapping &&
                rc_range_equal(mapping[i].range, alias->receiver_mapping[i].range);
        free(mapping);
    } else {
        const uint64_t expected_serial = alias->predecessor ? alias->predecessor_serial : alias->receiver->serial;
        exact = alias->transfer_source || (alias->registration_only ?
            image_alias_sample_receiver_locked(alias->receiver_logical, alias) :
            (destination && destination->t.serial == expected_serial));
        if (exact) exact = image_alias_guest_mapping_current(alias->result.addr, alias->guest_bytes,
                                                             alias->receiver_mapping, alias->mapping_count);
    }
    if (exact && alias->target_hold)
        exact = destination->pub.image == alias->result.image && !vk_mem_image_hold_retired(alias->target_hold);
    if (exact && alias->storage_seed) exact = storage_seed_receiver_current(alias, destination);
    if (exact && alias->predecessor)
        exact = image_alias_predecessor_matches(alias, destination) && !vk_mem_image_hold_retired(alias->predecessor_hold);
    for (uint32_t i = 0; exact && i < alias->source_count; i++) {
        const ImageAliasSource *source = &alias->sources[i];
        const VkImage image = source->image.image;
        if (source->bound) {
            const Tex *entry = nvn_hm_get(&bound_alias_owners, &image);
            exact = image_alias_bound_depth_current(entry, image);
        } else {
            const NativeTextureOutput *owner = nvn_hm_get(&alias_fragment_owners, &image);
            const Tex *entry = owner ? owner->entry : NULL;
            exact = owner && (entry ? image_alias_source_current(entry) : owner->allocation != NULL);
            if (exact && alias->cpu_handed) exact = entry && entry->t.serial == source->cpu_serial &&
                entry->content_revision == source->cpu_revision && entry->sample_general_revision == source->cpu_layout &&
                !entry->pending_write && !entry->pin_detached;
        }
        exact = exact && !vk_mem_image_hold_retired(source->hold);
    }
    uint32_t count = 0, received = 0;
    const RcRegistryBufferSpan *spans = NULL;
    if (exact && alias->baseline) {
        if (raw_progress) {
            spans = vk_mem_image_alias_baseline_submitted_spans(alias->baseline, raw_progress, &count);
            exact = count != 0;
        } else {
            exact = vk_mem_image_alias_baseline_current(alias->baseline);
            if (exact) spans = vk_mem_image_alias_baseline_spans(alias->baseline, &count);
        }
    }
    if (exact) exact = image_alias_snapshot(alias, spans, count, read, scratch, capacity, &received) == RC_REGISTRY_OK &&
        received == alias->fragment_count;
    for (uint32_t i = 0; exact && i < received; i++)
        exact = image_alias_fragment_equal(&alias->fragments[i], &scratch[i]);
    unlock();
    return exact;
}

static int image_alias_read_current_with(const VkTextureAliasRead *alias, RcRegistryPosition read,
    RcRegistryNativeImageSnapshotFragment *scratch, uint32_t capacity) {
    return !alias->raw_upload && image_alias_read_candidate_with(alias, read, scratch, capacity, 0);
}

static int image_alias_read_current_at(VkTextureAliasRead *alias, RcRegistryPosition read) {
    return image_alias_read_current_with(alias, read, alias->current, alias->fragment_count);
}

int vk_texture_alias_read_current(VkTextureAliasRead *alias) {
    return !rc_registry_position_compare(alias->read, vk_exec_resource_position()) &&
        image_alias_read_current_at(alias, alias->read);
}

int vk_texture_alias_read_raw_progress(VkTextureAliasRead *alias, RcRegistryPosition read, uint64_t *upload) {
    if (!alias || !upload) return 0;
    *upload = alias->raw_upload;
    return !*upload || ((alias->registration_only || alias->transfer_source) && alias->baseline &&
        !rc_registry_position_compare(read, alias->read) && !rc_registry_position_compare(read, vk_exec_resource_position()) &&
        image_alias_read_candidate_with(alias, read, alias->current, alias->fragment_count, *upload));
}

int vk_texture_alias_read_raw_finish(VkTextureAliasRead *alias, RcRegistryPosition read) {
    if (!alias) return 0;
    if (!alias->raw_upload) return 1;
    lock();
    int exact = (alias->registration_only || alias->transfer_source) && alias->baseline && !alias->buffer_count &&
        !rc_registry_position_compare(read, alias->read) && !rc_registry_position_compare(read, vk_exec_resource_position()) &&
        image_alias_read_candidate_with(alias, read, alias->current, alias->fragment_count, 0);
    if (exact) {
        const uint64_t image_stage_bytes = alias->stage_bytes;
        for (uint32_t i = 0; exact && i < alias->fragment_count; i++)
            if (alias->fragments[i].native_buffer.allocation)
                exact = image_alias_stage_buffer(alias, i) == RC_REGISTRY_OK;
        exact = exact && alias->buffer_count && image_alias_finish_upload_layout(alias);
        if (exact) alias->raw_upload = 0;
        else {
            alias->buffer_count = 0;
            alias->stage_bytes = image_stage_bytes;
        }
    }
    unlock();
    return exact;
}

typedef struct {
    VkImageCreateInfo image;
    VmaAllocationCreateInfo placement;
    RcAdmissionVector image_peak, image_reuse, staging, workspace;
    int grow, must_grow;
} AliasReadPlacement;

static VkResult image_alias_placement_plan(VkTextureAliasRead *alias, int required, AliasReadPlacement *plan,
                                           int *must_grow) {
    if (!alias->raw_output && !alias->target_hold) {
        const ImgKey *key = &alias->placement;
        plan->image = (VkImageCreateInfo){.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = key->flags,
            .imageType = (VkImageType)key->type, .format = (VkFormat)key->format, .extent = {key->w, key->h, key->d},
            .mipLevels = key->levels, .arrayLayers = key->layers, .samples = (VkSampleCountFlagBits)key->samples,
            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = key->usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        RcVmaDependency dependency;
        RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = required, .dependency = &dependency};
        const VmaAllocationCreateInfo preferred = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkResult result = resource_core_vma_image_peak(&request, &plan->image, &preferred, &plan->placement, &plan->image_peak);
        if (result != VK_SUCCESS) return result;
        *must_grow = !dependency.can_reuse;
        plan->image_reuse = dependency.reuse;
    }
    plan->workspace.amount[RC_BUDGET_RAM] = plan->workspace.amount[RC_BUDGET_COMMIT] = alias->workspace_bytes;
    return vk_staging_prepare_plan(alias->stage_bytes, &alias->staging, &plan->staging);
}

static void image_alias_drop_unissued_image(VkTextureAliasRead *alias) {
    if (!alias->allocation) return;
    resource_core_vma_destroy_image(vk_ctx()->vma, alias->result.image, alias->allocation);
    alias->result.image = VK_NULL_HANDLE;
    alias->allocation = NULL;
    alias->placement_bytes = 0;
}

void vk_texture_alias_read_unprepare(VkTextureAliasRead *const *aliases, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        image_alias_stage_release(aliases[i]);
        image_alias_drop_unissued_image(aliases[i]);
    }
}

static int image_alias_cohort_peak(const AliasReadPlacement *plan, uint32_t count,
                                   RcAdmissionVector *peak, RcAdmissionVector *without_staging) {
    *without_staging = (RcAdmissionVector){0};
    for (uint32_t i = 0; i < count; ++i) {
        const RcAdmissionVector *image = plan[i].grow ? &plan[i].image_peak : &plan[i].image_reuse;
        if (!restore_peak_add(without_staging, image) || !restore_peak_add(without_staging, &plan[i].workspace)) return 0;
    }
    *peak = *without_staging;
    for (uint32_t i = 0; i < count; ++i)
        if (!restore_peak_add(peak, &plan[i].staging)) return 0;
    return 1;
}

static VkResult image_alias_cohort_images(VkTextureAliasRead *const *aliases, const AliasReadPlacement *plan,
    uint32_t count, int required, RcBudgetTicket *ticket, RcVmaDependency *dependency,
    uint32_t *failed) {
    RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = required, .peak_ticket = ticket,
                            .dependency = dependency};
    // Validate the non-growing placements before any placement can add native blocks.
    for (int may_grow = 0; may_grow <= 1; ++may_grow) {
        for (uint32_t i = 0; i < count; ++i) {
            if (!plan[i].image.sType || plan[i].grow != may_grow) continue;
            if (vk_sync_stopping() || vk_device_is_lost()) return VK_NOT_READY;
            VmaAllocationCreateInfo selected = plan[i].placement;
            if (!may_grow) selected.flags |= VMA_ALLOCATION_CREATE_NEVER_ALLOCATE_BIT;
            VkTextureAliasRead *alias = aliases[i];
            VmaAllocationInfo actual;
            VkResult result = resource_core_vma_create_image(&request, vk_ctx()->vma, &plan[i].image, &selected,
                                                            &alias->result.image, &alias->allocation, &actual, NULL);
            if (result != VK_SUCCESS) {
                *failed = i;
                return result;
            }
            alias->placement_bytes = actual.size;
        }
    }
    return VK_SUCCESS;
}

static VkTextureAliasStagingProgress image_alias_cohort_staging_supplier(VkTextureAliasRead *const *aliases,
    const AliasReadPlacement *plans, uint32_t count, const RcAdmissionVector *peak,
    const RcAdmissionVector *without_staging, uint64_t after) {
    RcBudgetReadiness now;
    resource_core_budget_readiness(1, &now);
    if (!resource_core_budget_peak_ready(without_staging, &now)) return (VkTextureAliasStagingProgress){0};
    VkTextureAliasStagingProgress selected = {0};
    for (uint32_t i = 0; i < count; ++i) {
        int contributes = 0;
        for (unsigned d = 0; d < RC_ADMISSION_MAX_DOMAINS; ++d) {
            if (plans[i].staging.amount[d] && peak->amount[d] > now.available.amount[d]) {
                contributes = 1;
                break;
            }
        }
        if (!contributes) continue;
        uint64_t upload = vk_staging_prepare_supplier(aliases[i]->stage_bytes, after);
        if (upload && (!selected.upload || upload < selected.upload))
            selected = (VkTextureAliasStagingProgress){upload, aliases[i]->stage_bytes};
    }
    return selected;
}

// The per-leg plans and optional large input index outlive each joint admission attempt.
static VkResult image_alias_prepare_cohort(VkTextureAliasRead *const *aliases, uint32_t count, int required,
    uint64_t after_upload, VkTextureAliasStagingProgress *upload, RcVmaDependency *native, AliasReadPlacement *plans) {
    int can_try_reuse = 0;
    uint64_t allocation_count = 0;
    for (uint32_t i = 0; i < count; ++i) {
        int must_grow = 0;
        VkResult result = image_alias_placement_plan(aliases[i], required, &plans[i], &must_grow);
        if (result != VK_SUCCESS) {
            vk_texture_alias_read_unprepare(aliases, i + 1);
            return result;
        }
        plans[i].grow = plans[i].image.sType != 0;
        plans[i].must_grow = must_grow;
        can_try_reuse |= plans[i].grow && !must_grow;
        allocation_count += plans[i].grow + !aliases[i]->staging.buffer;
    }

    RcAdmissionVector peak, without_staging;
    uint32_t failed_stage = count;
    int tried_reuse = 0;
    RcVmaDependency image_failure = {0};
    VkResult result;
    RcAdmissionStatus admission;
    RcBudgetTicket ticket = {0};
    for (;;) {
        if (!image_alias_cohort_peak(plans, count, &peak, &without_staging)) {
            vk_texture_alias_read_unprepare(aliases, count);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        admission = resource_core_budget_reserve(RC_BUDGET_TEXTURE, required, &peak, &ticket);
        if (admission != RC_ADMISSION_OK) {
            if (admission == RC_ADMISSION_REFUSED && !tried_reuse && can_try_reuse) {
                tried_reuse = 1;
                for (uint32_t i = 0; i < count; ++i) plans[i].grow = plans[i].must_grow;
                continue;
            }
            result = admission == RC_ADMISSION_REFUSED || admission == RC_ADMISSION_NO_RECORDS
                ? VK_NOT_READY : VK_ERROR_OUT_OF_HOST_MEMORY;
            break;
        }

        uint32_t failed_image = count;
        result = image_alias_cohort_images(aliases, plans, count, required, &ticket, &image_failure, &failed_image);
        if (failed_image == count || result != VK_ERROR_OUT_OF_DEVICE_MEMORY || plans[failed_image].grow) break;
        // A non-growing miss only reclassifies this leg. Cancel the whole attempt before reserving
        // the adjusted cohort. Each leg can require this reclassification once, without a wait.
        for (uint32_t i = 0; i < count; ++i) image_alias_drop_unissued_image(aliases[i]);
        resource_core_budget_cancel(&ticket);
        plans[failed_image].grow = 1;
    }

    if (result == VK_SUCCESS) {
        image_failure = (RcVmaDependency){0};
        for (uint32_t i = 0; i < count; ++i) {
            if (vk_sync_stopping() || vk_device_is_lost()) {
                result = VK_NOT_READY;
                break;
            }
            result = vk_staging_prepare_allocate(&aliases[i]->staging, &ticket, required);
            if (result != VK_SUCCESS) {
                failed_stage = i;
                break;
            }
        }
    }
    for (uint32_t i = 0; i < count && result == VK_SUCCESS; ++i) {
        VkTextureAliasRead *alias = aliases[i];
        if (resource_core_budget_split(&ticket, &plans[i].workspace, RC_BUDGET_TEXTURE, &alias->workspace_ticket) != RC_ADMISSION_OK) {
            result = VK_ERROR_OUT_OF_HOST_MEMORY;
            break;
        }
        alias->workspace = malloc(alias->workspace_bytes);
        if (!alias->workspace || resource_core_budget_materialize(&alias->workspace_ticket, &plans[i].workspace) != RC_ADMISSION_OK) {
            free(alias->workspace);
            alias->workspace = NULL;
            result = VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    }
    if (ticket.token.ledger) resource_core_budget_cancel(&ticket);
    if (result == VK_SUCCESS) return VK_SUCCESS;
    vk_texture_alias_read_unprepare(aliases, count);

    const int pressure = result == VK_NOT_READY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY;
    if (!required || !pressure || vk_sync_stopping() || vk_device_is_lost()) return result;
    if (failed_stage < count) {
        VkDeviceSize bytes = aliases[failed_stage]->stage_bytes;
        *upload = (VkTextureAliasStagingProgress){vk_staging_prepare_supplier(bytes, after_upload), bytes};
    } else if (admission == RC_ADMISSION_REFUSED) {
        *upload = image_alias_cohort_staging_supplier(aliases, plans, count, &peak, &without_staging, after_upload);
    }
    if ((image_failure.can_reuse && (result == VK_ERROR_OUT_OF_DEVICE_MEMORY || admission == RC_ADMISSION_REFUSED)) ||
        image_failure.owner_full) {
        // The owner-record readiness API takes a signed count.
        if (image_failure.owner_full && allocation_count > INT_MAX) return result;
        *native = image_failure;
        native->peak = (RcAdmissionVector){0};
        if (native->owner_full) native->owner_full = (int)allocation_count;
    }
    return result;
}

static int image_alias_compare_addresses(const void *left, const void *right) {
    const uintptr_t a = *(const uintptr_t *)left, b = *(const uintptr_t *)right;
    return a < b ? -1 : a > b;
}

static VkResult image_alias_plan_storage(uint32_t count, int required, RcBudgetTicket *ticket, AliasReadPlacement **out) {
    const size_t stride = sizeof(AliasReadPlacement) + sizeof(uintptr_t);
    if (stride > SIZE_MAX / count) return VK_ERROR_OUT_OF_HOST_MEMORY;
    const size_t bytes = stride * count;
    const RcAdmissionVector cost = {.amount = {[RC_BUDGET_RAM] = bytes, [RC_BUDGET_COMMIT] = bytes}};
    RcAdmissionStatus admitted = resource_core_budget_reserve(RC_BUDGET_TEXTURE, required, &cost, ticket);
    if (admitted != RC_ADMISSION_OK)
        return admitted == RC_ADMISSION_REFUSED || admitted == RC_ADMISSION_NO_RECORDS
            ? VK_NOT_READY : VK_ERROR_OUT_OF_HOST_MEMORY;
    void *memory = malloc(bytes);
    if (memory) {
        memset(memory, 0, bytes);
        volatile uint8_t *pages = memory;
        for (size_t off = 0; ; off += 4096) {
            pages[off] = 0;
            if (bytes - off <= 4096) break;
        }
        pages[bytes - 1] = 0;
    }
    if (!memory || !rc_admission_accounted(resource_core_budget_materialize(ticket, &cost))) {
        free(memory);
        resource_core_budget_cancel(ticket);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    *out = memory;
    return VK_SUCCESS;
}

VkResult vk_texture_alias_read_prepare(VkTextureAliasRead *const *aliases, uint32_t count, int required,
    uint64_t after_upload, VkTextureAliasStagingProgress *upload, RcVmaDependency *native) {
    *upload = (VkTextureAliasStagingProgress){0};
    *native = (RcVmaDependency){0};
    if (!aliases || !count) return VK_ERROR_INITIALIZATION_FAILED;
    for (uint32_t i = 0; i < count; ++i) {
        const VkTextureAliasRead *alias = aliases[i];
        if (!alias || alias->raw_upload || alias->uploaded || alias->allocation || alias->workspace || alias->staging.buffer)
            return VK_ERROR_INITIALIZATION_FAILED;
    }

    AliasReadPlacement local[VK_EXEC_ALIAS_READ_LIMIT] = {0};
    AliasReadPlacement *plans = local;
    RcBudgetTicket plan_ticket = {0};
    if (count > VK_EXEC_ALIAS_READ_LIMIT) {
        VkResult result = image_alias_plan_storage(count, required, &plan_ticket, &plans);
        if (result != VK_SUCCESS) return result;
        // Sort only the validation keys. Preparation and diagnostics retain the caller's exact order.
        uintptr_t *keys = (uintptr_t *)(plans + count);
        for (uint32_t i = 0; i < count; ++i) keys[i] = (uintptr_t)aliases[i];
        qsort(keys, count, sizeof *keys, image_alias_compare_addresses);
        for (uint32_t i = 1; i < count; ++i) if (keys[i] == keys[i - 1]) {
            vk_replay_metadata_free(plans, &plan_ticket);
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    } else {
        for (uint32_t i = 0; i < count; ++i)
            for (uint32_t j = 0; j < i; ++j)
                if (aliases[j] == aliases[i]) return VK_ERROR_INITIALIZATION_FAILED;
    }

    VkResult result = image_alias_prepare_cohort(aliases, count, required, after_upload, upload, native, plans);
    if (plans != local) vk_replay_metadata_free(plans, &plan_ticket);
    if (native->can_reuse || native->owner_full) {
        // Ignore capacity returned by all of this attempt's rollback.
        resource_core_vma_dependency_rebase(native, required);
    }
    return result;
}

static void image_alias_record_copies(VkTextureAliasRead *alias, VkCommandBuffer cb) {
    barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    for (uint32_t i = 0; i < alias->source_count; i++) {
        const ImageAliasSource *source = &alias->sources[i];
        VkBufferImageCopy regions[VK_TEXTURE_ALIAS_MAX_PLANES];
        for (uint32_t j = 0; j < source->layout.count; j++) {
            regions[j] = source->layout.planes[j].copy;
            regions[j].bufferOffset += source->stage_offset;
        }
        vkCmdCopyImageToBuffer(cb, source->image.image, VK_IMAGE_LAYOUT_GENERAL, alias->staging.buffer,
                               source->layout.count, regions);
    }
    const char *probe = alias->buffer_count ? cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS") : NULL;
    for (uint32_t i = 0; i < alias->buffer_count; i++) {
        const ImageAliasBufferCopy *copy = &alias->buffer_copies[i];
        vkCmdCopyBuffer(cb, copy->buffer, alias->staging.buffer, 1, &copy->region);
        if (probe && (!strcmp(probe, "24") || !strcmp(probe, "25") || !strcmp(probe, "26"))) {
            const RcRegistryNativeImageSnapshotFragment *f = &alias->fragments[copy->fragment];
            rt_log("vk: alias raw fragment demand %u baseline %u read %llu/%llu output %llu/%llu "
                   "VkBuffer %p allocation %llu incarnation %llu offset %#llx size %#llx "
                   "mapping %llu backing %llu offset %#llx",
                   f->fragment.demand, f->baseline,
                   (unsigned long long)alias->read.scene, (unsigned long long)alias->read.ordinal,
                   (unsigned long long)f->fragment.output.scene, (unsigned long long)f->fragment.output.ordinal,
                   (void *)copy->buffer, (unsigned long long)f->native_buffer.allocation,
                   (unsigned long long)f->native_buffer.incarnation, (unsigned long long)copy->region.srcOffset,
                   (unsigned long long)copy->region.size, (unsigned long long)f->fragment.interval.mapping,
                   (unsigned long long)f->fragment.interval.range.backing,
                   (unsigned long long)f->fragment.interval.range.offset);
        }
    }
    barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
}

void vk_texture_alias_read_record(VkTextureAliasRead *alias, VkCommandBuffer cb, uint64_t fence) {
    __atomic_add_fetch(&alias->owners, 1, __ATOMIC_RELAXED);
    vk_completion_add_owned(fence, image_alias_release, image_alias_cancel, alias);
    image_alias_record_copies(alias, cb);
}

static int image_alias_compose_guest(VkTextureAliasRead *alias) {
    VkTextureAliasBytes *sources = alias->source_bytes;
    uint32_t source_count = alias->source_count;
    if (alias->buffer_count) {
        sources[source_count++] = (VkTextureAliasBytes){alias->staging.map, 0, alias->upload_offset};
    }
    for (uint32_t i = 0; i < alias->source_count; i++) {
        const ImageAliasSource *source = &alias->sources[i];
        uint8_t *bytes = alias->workspace + source->workspace_offset;
        if (!texture_alias_project(&source->desc, &source->layout, bytes, alias->staging.map + source->stage_offset, 0)) return 0;
        sources[i] = (VkTextureAliasBytes){bytes, source->image.addr, source->guest_bytes};
    }
    if (alias->sparse_buffer_rows || alias->transfer_source) memset(alias->workspace, 0, alias->guest_bytes);
    return texture_alias_compose(sources, source_count, alias->workspace, alias->result.addr, alias->guest_bytes,
            alias->demands, alias->demand_count, alias->slices, alias->fragment_count);
}

static int image_alias_compose_buffer(VkTextureAliasRead *alias) {
    return alias && alias->raw_output && vk_texture_alias_read_current(alias) &&
        vmaInvalidateAllocation(vk_ctx()->vma, alias->staging.allocation, 0, alias->upload_offset) == VK_SUCCESS &&
        image_alias_compose_guest(alias) && vk_texture_alias_read_current(alias);
}

int vk_texture_alias_buffer_copy(VkTextureAliasRead *alias, void *destination, uint64_t bytes) {
    if (!alias || !destination || bytes != alias->guest_bytes || !image_alias_compose_buffer(alias)) return 0;
    memcpy(destination, alias->workspace, bytes);
    return vk_texture_alias_read_current(alias);
}

int vk_texture_alias_buffer_source(VkTextureAliasRead *alias, VkBuffer *buffer, VkDeviceSize *offset) {
    if (!buffer || !offset || !image_alias_compose_buffer(alias)) return 0;
    memcpy(alias->staging.map + alias->upload_offset, alias->workspace, alias->guest_bytes);
    if (vmaFlushAllocation(vk_ctx()->vma, alias->staging.allocation, alias->upload_offset, alias->guest_bytes) != VK_SUCCESS ||
        !vk_texture_alias_read_current(alias)) return 0;
    *buffer = alias->staging.buffer;
    *offset = alias->upload_offset;
    return 1;
}

int vk_texture_alias_read_uses_image(const VkTextureAliasRead *alias, VkImage image) {
    for (uint32_t i = 0; image && i < alias->source_count; ++i)
        if (alias->sources[i].image.image == image) return 1;
    return 0;
}

int vk_texture_alias_comparison_source(const VkTextureAliasRead *alias, VkImage image) {
    return alias && alias->comparison_depth && vk_texture_alias_read_uses_image(alias, image);
}

int vk_texture_alias_comparison_range_refused(const VkTextureAliasRead *alias) {
    return alias && alias->comparison_range_refused;
}

int vk_texture_publication_comparison_source_locked(const TextureImagePublication *publication,
                                                     uint32_t kinds, VkImage image) {
    for (const TextureNativeUse *use = publication ? publication->native : NULL; use; use = use->next)
        if (use->descriptor < VK_POOL_KINDS * VK_POOL_TEX && (kinds >> (use->descriptor / VK_POOL_TEX) & 1) &&
            vk_texture_alias_comparison_source(use->alias, image))
            return 1;
    return 0;
}

VkFormat vk_texture_color_depth_format(VkFormat color) {
    return color == VK_FORMAT_R16_UNORM ? VK_FORMAT_D16_UNORM :
           color == VK_FORMAT_R32_SFLOAT ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_UNDEFINED;
}

// Retype only the private destination of an already captured original color read.
// Its normalized intervals, packing, original producer receipts and color source remain unchanged.
int vk_texture_alias_depth_compare_locked(VkTextureAliasRead *alias, VkTexImage *shape) {
    if (!alias || !shape || alias->result.image || alias->allocation || alias->target_hold ||
        alias->transfer_source || alias->raw_output || alias->storage_seed || alias->uploaded ||
        alias->result.type != VK_IMAGE_TYPE_2D || alias->result.depth != 1 || alias->result.samples != 1 ||
        alias->result.aspect != VK_IMAGE_ASPECT_COLOR_BIT || !alias->receiver_layout.count)
        return 0;
    const VkFormat destination = vk_texture_color_depth_format(alias->result.format);
    if (destination == VK_FORMAT_UNDEFINED) return 0;
    const uint32_t bpp = destination == VK_FORMAT_D16_UNORM ? 2 : 4;
    for (uint32_t i = 0; i < alias->receiver_layout.count; ++i) {
        const VkTextureAliasPlane *plane = &alias->receiver_layout.planes[i];
        if (plane->copy.imageSubresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT ||
            !plane->row_bytes || plane->row_bytes % bpp || plane->copy.bufferOffset % 4)
            return 0;
    }
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImageFormatProperties support;
    VkCtx *vk = vk_ctx();
    VkFormatProperties3 f3 = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
    VkFormatProperties2 f2 = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &f3};
    vkGetPhysicalDeviceFormatProperties2(vk->phys, destination, &f2);
    const VkFormatFeatureFlags2 features = VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT;
    if ((f3.optimalTilingFeatures & features) != features ||
        vkGetPhysicalDeviceImageFormatProperties(vk->phys, destination, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
            usage, 0, &support) != VK_SUCCESS ||
        alias->placement.w > support.maxExtent.width || alias->placement.h > support.maxExtent.height ||
        alias->placement.levels > support.maxMipLevels || alias->placement.layers > support.maxArrayLayers ||
        !(support.sampleCounts & VK_SAMPLE_COUNT_1_BIT)) return 0;
    alias->comparison_depth = 1;
    alias->placement.flags = 0;
    alias->placement.format = destination;
    alias->placement.usage = usage;
    alias->result.format = destination;
    alias->result.aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    alias->result.usage = usage;
    *shape = alias->result;
    return 1;
}

static int image_alias_sample_depth_values_valid(const VkTextureAliasRead *alias) {
    if ((!alias->registration_only && !alias->comparison_depth) || alias->result.aspect != VK_IMAGE_ASPECT_DEPTH_BIT ||
        alias->result.format != VK_FORMAT_D32_SFLOAT) return 1;
    // With no unrestricted depth range enabled, a buffer upload may only supply depths in [0,1].
    // Inspect the packed depth bits already composed for upload, excluding raw padding and other planes.
    const uint8_t *packed = alias->staging.map + alias->upload_offset;
    for (uint32_t i = 0; i < alias->receiver_layout.count; i++) {
        const VkTextureAliasPlane *plane = &alias->receiver_layout.planes[i];
        const uint8_t *row = packed + plane->copy.bufferOffset;
        const uint64_t bytes = (uint64_t)plane->row_bytes * plane->rows * plane->slices;
        if (bytes % sizeof(uint32_t)) return 0;
        for (uint64_t offset = 0; offset < bytes; offset += sizeof(uint32_t)) {
            uint32_t bits;
            memcpy(&bits, row + offset, sizeof bits);
            if (bits > UINT32_C(0x3f800000) && bits != UINT32_C(0x80000000)) return 0;
        }
    }
    return 1;
}

const VkTexImage *vk_texture_alias_read_upload(VkTextureAliasRead *alias, VkCommandBuffer cb, uint64_t fence) {
    if (!vk_texture_alias_read_current(alias) ||
        vmaInvalidateAllocation(vk_ctx()->vma, alias->staging.allocation, 0, alias->upload_offset) != VK_SUCCESS ||
        !image_alias_compose_guest(alias) ||
        !texture_alias_project(&alias->receiver->d, &alias->receiver_layout, alias->workspace,
            alias->staging.map + alias->upload_offset, 1)) return NULL;
    if (!image_alias_sample_depth_values_valid(alias)) {
        if (alias->comparison_depth) alias->comparison_range_refused = 1;
        return NULL;
    }
    if (vmaFlushAllocation(vk_ctx()->vma, alias->staging.allocation, alias->upload_offset,
                           alias->receiver_layout.bytes) != VK_SUCCESS) return NULL;
    if (!vk_texture_alias_read_current(alias)) return NULL;
    // The read prefix and the copy tail are independent native owners, even when they share the scene.
    __atomic_add_fetch(&alias->owners, 1, __ATOMIC_RELAXED);
    vk_completion_add_owned(fence, image_alias_upload_completed, image_alias_upload_canceled, alias);
    VkImageMemoryBarrier2 initialize = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = alias->target_hold ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_NONE,
        .srcAccessMask = alias->target_hold ? (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT) : 0, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .oldLayout = alias->target_hold ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = alias->result.image,
        .subresourceRange = {alias->result.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &initialize};
    vkCmdPipelineBarrier2(cb, &dependency);
    VkBufferImageCopy regions[VK_TEXTURE_ALIAS_MAX_PLANES];
    for (uint32_t i = 0; i < alias->receiver_layout.count; i++) {
        regions[i] = alias->receiver_layout.planes[i].copy;
        if (alias->comparison_depth) regions[i].imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        regions[i].bufferOffset += alias->upload_offset;
    }
    vkCmdCopyBufferToImage(cb, alias->staging.buffer, alias->result.image, VK_IMAGE_LAYOUT_GENERAL,
                           alias->receiver_layout.count, regions);
    barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
    alias->uploaded = 1;
    __atomic_fetch_add(&alias_native_reconstructions, 1, __ATOMIC_RELAXED);
    return &alias->result;
}

static int image_alias_whole_load_current(const Tex *entry, RcRegistryPosition read) {
    if (!entry->alias_full_count) return 0;
    const VkImage image = entry->pub.image;
    RcRegistry *registry = rc_registry_runtime();
    if (image_alias_source_current(entry))
        return rc_registry_native_image_covers(registry, (uint64_t)(uintptr_t)image,
                                               entry->alias_full_demand, entry->alias_full_count, read);
    if (!entry->bound_alias_whole || entry->pub.gone || !entry->image_device_count ||
        entry->image_mapped_hold_count != entry->image_device_count ||
        !vk_mem_image_alias_current(image, entry->pub.addr, entry->image_device_size, entry->bound_to,
                                    entry->image_device_intervals, entry->image_device_count)) return 0;
    RcRegistryPosition output = entry->native_write;
    output.ordinal |= 1;
    return rc_registry_native_image_read_current(registry, (uint64_t)(uintptr_t)image,
        entry->image_device_intervals, entry->image_mapped_holds, entry->image_device_count, output, read);
}

static int image_alias_load_current(Tex *entry, const VkImageSubresourceRange *planes, RcRegistryPosition read) {
    if (!planes) return image_alias_whole_load_current(entry, read);
    if (planes->aspectMask != entry->pub.aspect || !planes->levelCount || !planes->layerCount ||
        planes->baseMipLevel >= entry->pub.levels || planes->levelCount > entry->pub.levels - planes->baseMipLevel ||
        planes->baseArrayLayer >= entry->pub.layers || planes->layerCount > entry->pub.layers - planes->baseArrayLayer)
        return 0;
    if (entry->bound_to || (entry->alias_full_count && image_alias_whole_range(&entry->pub, planes)))
        return image_alias_whole_load_current(entry, read);
    if (!image_alias_source_current(entry)) return 0;
    uint32_t count;
    const RcInterval *demands = image_alias_plane_demand(entry, planes, &count);
    return demands && rc_registry_native_image_covers(rc_registry_runtime(), (uint64_t)(uintptr_t)entry->pub.image,
                                                     demands, count, read);
}

int vk_texture_attachment_base_view(const tex_t *t, const view_t *view) {
    if (!view) return 1;
    // Attachments select one mip. An explicit zero layer count means all
    // remaining layers, which is equivalent to one only for a single-layer texture.
    return (!view->set_format || view->format == t->d.format) &&
        (!view->set_target || view->target == t->d.target) &&
        (!view->set_levels || (!view->base_level && view->nlevels <= 1)) &&
        (!view->set_layers || (!view->min_layer &&
            (view->nlayers == 1 || (!view->nlayers && t->L.layers == 1)))) &&
        (!view->set_dsmode || view->dsmode == NVN_TEXTURE_DEPTH_STENCIL_MODE_DEPTH);
}

VkTextureStorageSeedResult vk_texture_storage_seed_capture(const VkTexImage *selected, VkImageSubresourceRange planes,
    VkTextureAliasRead **out, VkTextureAliasFailure *failure) {
    if (failure) *failure = (VkTextureAliasFailure){0};
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!out || *out || !selected || !selected->image || !rc_registry_position_valid(read) || (read.ordinal & 1)) {
        image_alias_refuse(failure, VK_TEXTURE_ALIAS_ORDER, RC_REGISTRY_INVALID, (RcInterval){0});
        return VK_TEXTURE_STORAGE_SEED_REFUSED;
    }

    lock();
    Tex *entry = nvn_hm_get(&by_addr, &selected->addr);
    while (entry && entry->pub.image != selected->image) entry = entry->next_at;
    const RcInterval mapped = entry && entry->image_private_mapping_count ? entry->image_private_mapping[0] : (RcInterval){0};
    if (failure) {
        failure->image = selected->image;
        failure->material_serial = entry ? entry->t.serial : 0;
    }
    VkTextureStorageSeedResult result = VK_TEXTURE_STORAGE_SEED_REFUSED;
    if (!entry || entry->released || entry->retiring || entry->superseded || entry->overwritten || entry->pub.gone ||
        nvn_hm_get(&by_key, &entry->key) != entry || entry->pub.format != selected->format) {
        image_alias_refuse(failure, VK_TEXTURE_ALIAS_OWNER, RC_REGISTRY_STALE, mapped);
    } else {
        VkTextureAliasLayout layout;
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (entry->pub.mirrored || !nvn_gpu_only(entry->pub.addr) || (entry->pub.usage & usage) != usage ||
            (entry->pub.type == VK_IMAGE_TYPE_3D && (!storage_volume_shape(entry) ||
                selected->type != VK_IMAGE_TYPE_3D || selected->view_type != VK_IMAGE_VIEW_TYPE_3D ||
                !storage_volume_mip(&entry->pub, &planes))) ||
            !image_alias_material_layout(entry, &layout) || !texture_alias_clear_planes(planes, &entry->pub, &layout)) {
            result = VK_TEXTURE_STORAGE_SEED_UNSUPPORTED;
        } else if (!image_alias_placement_current(entry)) {
            image_alias_refuse(failure, VK_TEXTURE_ALIAS_MAPPING, RC_REGISTRY_STALE, mapped);
        } else if (image_alias_load_current(entry, &planes, read)) {
            result = VK_TEXTURE_STORAGE_SEED_CURRENT;
        } else if (entry->material || entry->pin_owned || entry->pub.fb_learned) {
            image_alias_refuse(failure, VK_TEXTURE_ALIAS_OWNER, RC_REGISTRY_BLOCKED, mapped);
        } else {
            VkTexImage shape;
            const int replacement = !storage_seed_cold(entry);
            const int captured = image_alias_read_capture_locked(&entry->t, entry, out, &shape, 1,
                                                                 replacement ? 2 : 1, &planes, NULL, failure);
            if (captured == 1) {
                VkTextureAliasRead *seed = *out;
                const int exact = replacement ? seed->predecessor_hold && seed->predecessor == selected->image && !shape.image :
                    seed->target_hold && shape.image == selected->image;
                if (exact) {
                    seed->storage_seed = 1;
                    seed->storage_revision = entry->content_revision;
                    result = VK_TEXTURE_STORAGE_SEED_CAPTURED;
                }
            }
            if (result == VK_TEXTURE_STORAGE_SEED_REFUSED && captured >= 0) {

                if (*out) image_alias_release(*out);
                *out = NULL;
                image_alias_refuse(failure, VK_TEXTURE_ALIAS_OWNER, RC_REGISTRY_BLOCKED, mapped);
            }
        }
    }
    unlock();
    return result;
}

int vk_texture_alias_target_capture(const tex_t *t, const view_t *view, uint32_t layer_limit, VkTextureAliasRead **out, int ordered,
                                     VkTextureAliasFailure *failure) {
    if (!t) return 0;
    VkImageSubresourceRange planes;
    const int depth = vk_texture_alias_depth_attachment_range(t, view, &planes);
    if (!depth && !vk_texture_alias_attachment_range(t, view, 0, &planes)) return 0;
    if (layer_limit && planes.layerCount > layer_limit) planes.layerCount = layer_limit;
    RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read)) return 0;
    lock();
    TexKey key;
    make_key(t, &key);
    Tex *e = nvn_hm_get(&by_key, &key);
    if (e && e->t.serial == t->serial && !e->released && !e->superseded && !e->overwritten &&
        image_alias_load_current(e, &planes, read)) { unlock(); return 0; }
    VkMemSpan span;
    RcInterval *intervals = NULL;
    uint32_t count = vk_mem_lookup((uintptr_t)t->mem, t->L.size, &span) ?
        vk_mem_device_intervals(&span, (uintptr_t)t->mem, t->L.size, &intervals) : 0;
    const int projected = count && rc_registry_native_image_has_prior_projection(rc_registry_runtime(), intervals, count, read);
    const RcInterval mapped = count ? intervals[0] : (RcInterval){0};
    // Pure buffer data is relevant on the first LOAD, before an independent image has
    // produced contents. An existing ordinary native attachment still supports its own LOAD.
    const int needs_seed = e && e->pub.preserve_pool_bytes &&
        (depth || !image_alias_whole_range(&e->pub, &planes) || (!e->pub.gpu_owned && !e->alias_fragment_owner));
    VkMemImageAliasBaseline *baseline = NULL;
    RcRegistryResult raw = RC_REGISTRY_OK;
    if (count && !projected && (!e || needs_seed))
        raw = vk_mem_image_alias_baseline_capture((uintptr_t)t->mem, t->L.size, intervals, count, read, &baseline);
    free(intervals);
    if (raw != RC_REGISTRY_OK || (needs_seed && !projected && !baseline)) {
        vk_mem_image_alias_baseline_release(&baseline);
        unlock();
        return image_alias_refuse(failure, VK_TEXTURE_ALIAS_COVERAGE,
                                  raw == RC_REGISTRY_OK ? RC_REGISTRY_BLOCKED : raw, mapped);
    }
    if (!projected && !baseline) { unlock(); return 0; }
    if (!ordered) {
        vk_mem_image_alias_baseline_release(&baseline);
        unlock();
        return 2;
    }
    // A used native attachment keeps its earlier physical pixels and its writer ownership until
    // an actual draw issues. A seed for that attachment goes to an independently placed writable image.
    if (e && ((e->t.serial != t->serial && !e->released) || e->t.L.size != t->L.size ||
              e->bound_to || e->pin_owned || e->material || e->pub.fb_learned || e->retiring)) {
        vk_mem_image_alias_baseline_release(&baseline);
        unlock();
        return image_alias_refuse(failure, VK_TEXTURE_ALIAS_OWNER, RC_REGISTRY_BLOCKED, mapped);
    }
    int created = !e;
    int replacement = e && (e->released || e->superseded || e->overwritten || e->pub.gpu_owned ||
                            e->alias_fragment_owner || vk_mem_image_held(e->pub.image));
    if (!e) e = entry_of_mode(t, 1, NULL);
    VkTexImage shape;
    const VkImageUsageFlags usage = depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    int captured = e && e->pub.image && (e->pub.usage & usage) &&
        (e->pub.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ?
        image_alias_read_capture_locked(t, e, out, &shape, 1, replacement ? 2 : 1, &planes, &baseline, failure) :
        image_alias_refuse(failure, VK_TEXTURE_ALIAS_LAYOUT, RC_REGISTRY_UNSUPPORTED, mapped);
    vk_mem_image_alias_baseline_release(&baseline);
    if (captured == 1) (*out)->target_created = (uint8_t)created;
    else if (created && e) drop_tex(e, DROP_REPLACED);
    unlock();
    return captured;
}

void vk_texture_alias_target_cancel(VkTextureAliasRead *alias) {
    if (!alias) return;
    if (alias->target_created) {
        lock();
        Tex *e = nvn_hm_get(&by_key, &alias->key);
        if (e && e->t.serial == alias->receiver->serial && e->pub.image == alias->result.image &&
            !e->pub.gpu_owned && !e->alias_fragment_owner) {
            drop_tex(e, DROP_REPLACED);
            __atomic_fetch_add(&alias_canceled_target_placements, 1, __ATOMIC_RELAXED);
        }
        unlock();
    }
    image_alias_release(alias);
}

int vk_texture_alias_target_current(VkTextureAliasRead *alias, VkImage image) {
    return alias && (alias->target_hold || alias->predecessor) && alias->uploaded && alias->result.image == image &&
        (alias->target_replaced ? vk_texture_render_target_load_current(image, alias->result.addr,
                                      alias->load_planes.aspectMask ? &alias->load_planes : NULL) :
         vk_texture_alias_read_current(alias));
}

int vk_texture_alias_target_load_current(VkTextureAliasRead *alias, VkImage image, const VkImageSubresourceRange *planes) {
    if (!alias || !planes) return 0;
    const VkImageSubresourceRange *prepared = &alias->load_planes;
    // The rendering layer count can be smaller than this attachment's retained view.
    return planes->aspectMask == prepared->aspectMask && planes->baseMipLevel == prepared->baseMipLevel &&
        planes->levelCount == prepared->levelCount && planes->baseArrayLayer == prepared->baseArrayLayer &&
        planes->layerCount && planes->layerCount <= prepared->layerCount && vk_texture_alias_target_current(alias, image);
}

VkTexturePresentSource *vk_texture_present_retain_alias_image(VkTextureAliasRead *seed, VkImage exact) {
    const VkTexImage *image = vk_texture_alias_target_image(seed);
    // The selected operation already proved its LOAD while its read was open.
    // Retaining that owned placement later must not re-read today's registration.
    if (!image || !exact || image->image != exact || (!seed->allocation && !seed->target_hold) ||
        __atomic_load_n(&seed->upload_canceled, __ATOMIC_ACQUIRE)) return NULL;
    VkTexturePresentSource *source = calloc(1, sizeof *source);
    if (source) source->seed = vk_texture_alias_read_retain(seed);
    return source;
}

const VkTexImage *vk_texture_alias_target_image(const VkTextureAliasRead *alias) {
    return alias && alias->uploaded && (alias->target_hold || alias->predecessor) && alias->result.image ?
        &alias->result : NULL;
}

int vk_texture_alias_probe_detach(const tex_t *texture, VkImage expected) {
    TexKey key;
    make_key(texture, &key);
    lock();
    Tex *e = nvn_hm_get(&by_key, &key);
    const int exact = e && e->released && e->t.serial == texture->serial &&
                      e->pub.image == expected && e->alias_fragment_owner;
    if (exact) drop_tex(e, DROP_REPLACED);
    unlock();
    return exact;
}

int vk_texture_alias_probe_retained(VkImage image) {
    lock();
    const NativeTextureOutput *owner = nvn_hm_get(&alias_fragment_owners, &image);
    const int retained = owner && !owner->entry && owner->allocation && owner->holds;
    unlock();
    return retained;
}

void vk_texture_alias_probe_retirements(uint64_t *detached, uint64_t *destroyed) {
    *detached = __atomic_load_n(&native_outputs_detached, __ATOMIC_ACQUIRE);
    *destroyed = __atomic_load_n(&native_outputs_destroyed, __ATOMIC_ACQUIRE);
}

const VkTexImage *vk_texture_alias_target_replacement(const VkTextureAliasRead *alias) {
    return alias && alias->predecessor && !alias->target_replaced ? &alias->result : NULL;
}

// The pending replacement has its own VMA allocation and is populated at this read.
int vk_texture_alias_target_read_prior(VkTextureAliasRead *alias, VkImage target, VkImage sampled, int fragment) {
    if (!vk_texture_alias_target_replacement(alias) || !alias->allocation || !target || !sampled ||
        target == sampled || alias->result.image != target ||
        __atomic_load_n(&alias->upload_canceled, __ATOMIC_ACQUIRE)) return 0;
    // Preserve the native fragment feedback relation when the selected input is the actual predecessor.
    return (!fragment || sampled != alias->predecessor) && vk_texture_alias_target_current(alias, target);
}

int vk_texture_alias_target_prepare_replacement(VkTextureAliasRead *alias, const VkImageSubresourceRange *planes) {
    if (!vk_texture_alias_target_replacement(alias) ||
        !vk_texture_alias_target_load_current(alias, alias->result.image, planes)) return 0;
    resource_image_prepare_mapped((uint64_t)(uintptr_t)alias->result.image, alias->result.addr, alias->guest_bytes,
                                  alias->receiver_mapping, alias->mapping_count);
    return 1;
}

static void image_alias_promote_target_locked(VkTextureAliasRead *alias, Tex *e) {
    if (!image_alias_predecessor_matches(alias, e) || !alias->allocation || alias->target_replaced)
        rt_fatal("vk: issued image cannot own its prepared writable replacement");
    if (e->released) texture_resume_use(e);
    if (e->superseded) n_restarts++;
    e->superseded = e->overwritten = 0;
    texture_rebind_object(e, alias->receiver);
    const VkImage previous = e->pub.image;
    const VmaAllocation previous_allocation = e->alloc;
    const uint64_t previous_bytes = e->bytes;
    const int retained = image_owner_replaced(e, alias->result.image);
    compatibility_invalidate(e);
    e->pub.image = alias->result.image;
    e->alloc = alias->allocation;
    e->bytes = alias->placement_bytes;
    e->image_private_mapping = alias->receiver_mapping;
    e->image_private_mapping_count = alias->mapping_count;
    if (!alias->load_planes.aspectMask || image_alias_whole_range(&e->pub, &alias->load_planes)) {
        e->alias_full_demand = alias->demands;
        e->alias_full_count = alias->demand_count;
    } else {
        e->alias_plane_demand = alias->demands;
        e->alias_plane_count = alias->demand_count;
        e->alias_plane_range = alias->load_planes;
    }
    alias->allocation = NULL;
    alias->receiver_mapping = NULL;
    alias->demands = NULL;
    alias->target_hold = vk_mem_image_hold(e->pub.image);
    alias->target_replaced = 1;
    if (!retained) {
        vk_exec_image_gone(previous);
        vk_defer_image_reclaim(previous, previous_allocation, previous_bytes);
    }
    tex_gen_bump(e->key.addr);
}

static void image_alias_replacement_part_dispose(void *part, void *owner, int known_unhanded);

static void image_alias_replacement_record_part(VkTextureAliasRead *alias, TextureUseBatch *batch) {
    if (!batch) rt_fatal("vk: issued image replacement has no recording part");
    resource_effects_retain_part_disposition(texture_use_part_retain(batch), texture_use_part_known_unhanded,
        vk_texture_alias_read_retain(alias), image_alias_replacement_part_dispose);
}

void vk_texture_alias_target_record_replacement(VkTextureAliasRead *alias, const VkImageSubresourceRange *planes) {
    lock();
    Tex *e = nvn_hm_get(&by_key, &alias->key);
    image_alias_promote_target_locked(alias, e);
    vk_dlaa_hud_write(e->pub.image);
    gpu_written_prepared(e);
    alias->load_planes = *planes;
    if (!image_alias_whole_range(&e->pub, planes)) e->pub.preserve_pool_bytes = 1;
    resource_effects_emitted();
    image_alias_replacement_record_part(alias, texture_use_active(vk_exec_resource_position().scene, 1));
    if (!image_alias_planes_written_locked(e, planes))
        rt_fatal("vk: emitted replacement did not publish its initialized meaningful bytes");
    if (alias->predecessor_dormant) __atomic_fetch_add(&alias_dormant_target_replacements, 1, __ATOMIC_RELAXED);
    unlock();
}

enum { MAX_BOUND_RELOCATIONS = 8 };
typedef struct {
    const tex_t *texture;
    TexKey key;
    VkTexImage source;
    ImgKey placement;
    VmaAllocation source_allocation;
    VkMemoryImageHold *source_hold;
    RcRegistryPosition output;
    RcRegistryImageWriteExtent *extents;
    VkTextureAliasLayout layout;
    VkImage clone;
    VmaAllocation clone_allocation;
    uint64_t clone_bytes;
    uint32_t extent_count;
    NativeTextureOutput *provider;
} BoundRelocation;

struct VkTextureBoundRelocation {
    RcRegistryPosition read;
    uint64_t destination, destination_size;
    RcInterval *destination_intervals;
    uint32_t destination_count, count, owners;
    BoundRelocation images[MAX_BOUND_RELOCATIONS];
};

static uint64_t alias_relocated_images;
uint64_t vk_texture_alias_probe_relocations(void) {
    return __atomic_load_n(&alias_relocated_images, __ATOMIC_ACQUIRE);
}

static void bound_relocation_drop_allocations(VkTextureBoundRelocation *plan);

static void bound_relocation_release(void *opaque) {
    VkTextureBoundRelocation *plan = opaque;
    if (__atomic_sub_fetch(&plan->owners, 1, __ATOMIC_ACQ_REL)) return;
    bound_relocation_drop_allocations(plan);
    for (uint32_t i = 0; i < plan->count; ++i) {
        BoundRelocation *entry = &plan->images[i];
        if (entry->source_hold) vk_mem_image_release(entry->source_hold);
        nvn_texture_pin_release(entry->texture);
        free(entry->extents);
        native_texture_output_drop(entry->provider);
    }
    free(plan->destination_intervals);
    free(plan);
}

static void bound_relocation_canceled(void *opaque, int may_have_executed) {
    (void)may_have_executed;
    bound_relocation_release(opaque);
}

void vk_texture_bound_relocation_cancel(VkTextureBoundRelocation *plan) {
    if (plan) bound_relocation_release(plan);
}

static int bound_relocation_capture_one(BoundRelocation *entry, const Tex *e) {
    const uint32_t count = e->image_device_count;
    if (!count || count != e->image_mapped_hold_count || !e->alias_full_count ||
        !image_alias_exact_layout(e, &entry->layout) || !(e->pub.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return 0;
    entry->texture = nvn_texture_pin_acquire(&e->t);
    entry->key = e->key;
    entry->source = e->pub;
    entry->source_hold = vk_mem_image_hold(e->pub.image);
    entry->source_allocation = e->bound_to;
    entry->placement = e->ik;
    entry->output = e->native_write;
    entry->output.ordinal |= 1;
    entry->extent_count = count;
    entry->extents = malloc(count * sizeof *entry->extents);
    entry->provider = native_texture_output_create();
    if (!entry->texture || !entry->source_hold || !entry->extents || !entry->provider) return 0;
    for (uint32_t i = 0; i < count; ++i)
        entry->extents[i] = (RcRegistryImageWriteExtent){e->image_device_intervals[i], e->image_mapped_holds[i]};
    return 1;
}

static int bound_relocation_current_locked(const VkTextureBoundRelocation *plan) {
    if (rc_registry_position_compare(plan->read, vk_exec_resource_position()) ||
        !image_alias_guest_mapping_current(plan->destination, plan->destination_size,
                                           plan->destination_intervals, plan->destination_count)) return 0;
    for (uint32_t i = 0; i < plan->count; ++i) {
        const BoundRelocation *entry = &plan->images[i];
        const Tex *e = nvn_hm_get(&by_key, &entry->key);
        if (!e || e->t.serial != entry->texture->serial || !e->bound_alias_whole ||
            e->pub.image != entry->source.image || e->bound_to != entry->source_allocation ||
            e->image_device_count != entry->extent_count || e->image_mapped_hold_count != entry->extent_count ||
            vk_mem_image_hold_retired(entry->source_hold) ||
            !vk_mem_image_alias_current(e->pub.image, e->pub.addr, e->image_device_size, e->bound_to,
                                        e->image_device_intervals, e->image_device_count) ||
            !rc_registry_native_image_read_current(rc_registry_runtime(), (uint64_t)(uintptr_t)e->pub.image,
                e->image_device_intervals, e->image_mapped_holds, entry->extent_count, entry->output, plan->read)) return 0;
        for (uint32_t j = 0; j < entry->extent_count; ++j) {
            const RcInterval registered = entry->extents[j].interval, current = e->image_device_intervals[j];
            if (entry->extents[j].hold.id != e->image_mapped_holds[j].id ||
                entry->extents[j].hold.index != e->image_mapped_holds[j].index || registered.address != current.address ||
                registered.mapping != current.mapping || !rc_range_equal(registered.range, current.range)) return 0;
        }
    }
    return 1;
}

int vk_texture_bound_relocation_capture(const tex_t *destination, VkTextureBoundRelocation **out) {
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!destination || !nvn_gpu_only((uintptr_t)destination->mem) || !destination->L.size ||
        !rc_registry_position_valid(read)) return 0;
    lock();
    if (!bound_alias_owners.n) { unlock(); return 0; }
    VkMemSpan span;
    const uint64_t address = (uintptr_t)destination->mem;
    VkImage overlapping[MAX_BOUND_RELOCATIONS];
    int count = vk_mem_lookup(address, destination->L.size, &span) ?
        vk_mem_image_alias_overlaps(address, destination->L.size, &span, overlapping, MAX_BOUND_RELOCATIONS) : 0;
    if (count <= 0) { unlock(); return count; }
    VkTextureBoundRelocation *plan = calloc(1, sizeof *plan);
    if (!plan) { unlock(); return -1; }
    plan->read = read;
    plan->destination = address;
    plan->destination_size = destination->L.size;
    plan->owners = 1;
    plan->destination_count = vk_mem_device_intervals(&span, address, destination->L.size, &plan->destination_intervals);
    int exact = plan->destination_count != 0;
    for (int i = 0; exact && i < count; ++i) {
        const Tex *older = nvn_hm_get(&bound_alias_owners, &overlapping[i]);
        if (!older || older->t.serial == destination->serial) continue;
        exact = bound_relocation_capture_one(&plan->images[plan->count++], older);
    }
    if (exact && plan->count) exact = bound_relocation_current_locked(plan);
    unlock();
    if (!exact || !plan->count) {
        bound_relocation_release(plan);
        return exact ? 0 : -1;
    }
    *out = plan;
    return 1;
}

int vk_texture_bound_relocation_current(VkTextureBoundRelocation *plan) {
    lock();
    int current = bound_relocation_current_locked(plan);
    unlock();
    return current;
}

static void bound_relocation_drop_allocations(VkTextureBoundRelocation *plan) {
    for (uint32_t i = 0; i < plan->count; ++i) {
        BoundRelocation *entry = &plan->images[i];
        if (entry->clone) resource_core_vma_destroy_image(vk_ctx()->vma, entry->clone, entry->clone_allocation);
        entry->clone = VK_NULL_HANDLE;
        entry->clone_allocation = NULL;
        entry->clone_bytes = 0;
    }
}

VkResult vk_texture_bound_relocation_allocate(VkTextureBoundRelocation *plan, RcVmaDependency *dependency) {
    VmaAllocationCreateInfo preferred = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VmaAllocationCreateInfo placements[MAX_BOUND_RELOCATIONS];
    VkImageCreateInfo images[MAX_BOUND_RELOCATIONS];
    RcAdmissionVector combined = {0};
    RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = 1, .dependency = dependency};
    for (uint32_t i = 0; i < plan->count; ++i) {
        const ImgKey *key = &plan->images[i].placement;
        images[i] = (VkImageCreateInfo){.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .flags = key->flags & ~VK_IMAGE_CREATE_ALIAS_BIT, .imageType = (VkImageType)key->type,
            .format = (VkFormat)key->format, .extent = {key->w, key->h, key->d},
            .mipLevels = key->levels, .arrayLayers = key->layers, .samples = (VkSampleCountFlagBits)key->samples,
            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = key->usage, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        RcAdmissionVector required;
        VkResult result = resource_core_vma_image_peak(&request, &images[i], &preferred, &placements[i], &required);
        if (result != VK_SUCCESS) return result;
        if (!restore_peak_add(&combined, &required)) return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    dependency->peak = combined;
    if (plan->count > 1) dependency->can_reuse = dependency->reuse_unattempted = 0;
    RcBudgetTicket peak = {0};
    RcAdmissionStatus admitted = resource_core_budget_reserve(RC_BUDGET_TEXTURE, 1, &combined, &peak);
    if (admitted != RC_ADMISSION_OK) {
        if (admitted == RC_ADMISSION_NO_RECORDS) dependency->owner_full = (int)plan->count;
        return admitted == RC_ADMISSION_REFUSED || admitted == RC_ADMISSION_NO_RECORDS ? VK_NOT_READY : VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    request.dependency = NULL;
    request.peak_ticket = &peak;
    VkResult result = VK_SUCCESS;
    for (uint32_t i = 0; i < plan->count; ++i) {
        BoundRelocation *entry = &plan->images[i];
        VmaAllocationInfo actual;
        result = resource_core_vma_create_image(&request, vk_ctx()->vma, &images[i], &placements[i],
                                               &entry->clone, &entry->clone_allocation, &actual, NULL);
        if (result != VK_SUCCESS) break;
        entry->clone_bytes = actual.size;
    }
    if (peak.token.ledger) resource_core_budget_cancel(&peak);
    if (result != VK_SUCCESS) {
        bound_relocation_drop_allocations(plan);
        resource_core_vma_dependency_rebase(dependency, 1);
    }
    return result;
}

void vk_texture_bound_relocation_record(VkTextureBoundRelocation *plan, VkCommandBuffer cb, uint64_t fence) {
    __atomic_add_fetch(&plan->owners, 1, __ATOMIC_RELAXED);
    vk_completion_add_owned(fence, bound_relocation_release, bound_relocation_canceled, plan);
    barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    for (uint32_t i = 0; i < plan->count; ++i) {
        const BoundRelocation *entry = &plan->images[i];
        VkImageMemoryBarrier2 initialize = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = entry->clone, .subresourceRange = {entry->source.aspect, 0, VK_REMAINING_MIP_LEVELS,
                                                       0, VK_REMAINING_ARRAY_LAYERS}};
        VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &initialize};
        vkCmdPipelineBarrier2(cb, &dependency);
        VkImageCopy copies[VK_TEXTURE_ALIAS_MAX_PLANES];
        for (uint32_t j = 0; j < entry->layout.count; ++j) {
            const VkBufferImageCopy *plane = &entry->layout.planes[j].copy;
            copies[j] = (VkImageCopy){.srcSubresource = plane->imageSubresource,
                                    .dstSubresource = plane->imageSubresource, .extent = plane->imageExtent};
        }
        vkCmdCopyImage(cb, entry->source.image, VK_IMAGE_LAYOUT_GENERAL, entry->clone, VK_IMAGE_LAYOUT_GENERAL,
                       entry->layout.count, copies);
    }
    barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
}

int vk_texture_bound_relocation_commit(VkTextureBoundRelocation *plan) {
    lock();
    int current = bound_relocation_current_locked(plan);
    for (uint32_t i = 0; current && i < plan->count; ++i) {
        BoundRelocation *entry = &plan->images[i];
        Tex *e = nvn_hm_get(&by_key, &entry->key);
        current = rc_registry_native_image_relocate(rc_registry_runtime(), (uint64_t)(uintptr_t)entry->source.image,
            (uint64_t)(uintptr_t)entry->clone, entry->extents, entry->extent_count, entry->output, plan->read) == RC_REGISTRY_OK;
        if (!current) break;
        bound_alias_forget(e);
        texture_registration_source_clear(e);
        compatibility_invalidate(e);
        // The logical native writer keeps its original held extents. Only its physical placement moves.
        // Older retained descriptor/command owners release the previous image on their own fences.
        e->pub.image = entry->clone;
        e->pub.bound = 0;
        e->ik.flags &= ~VK_IMAGE_CREATE_ALIAS_BIT;
        e->alloc = entry->clone_allocation;
        e->bytes = entry->clone_bytes;
        e->bound_to = NULL;
        e->image_device_size = 0;
        e->image_private_mapping = e->image_device_intervals;
        e->image_private_mapping_count = e->image_device_count;
        e->image_device_intervals = NULL;
        e->image_device_count = 0;
        entry->provider->entry = e;
        e->native_output = entry->provider;
        entry->provider = NULL;
        native_texture_output_publish(e);
        image_alias_possible_written(e);
        entry->clone = VK_NULL_HANDLE;
        entry->clone_allocation = NULL;
        tex_gen_bump(e->key.addr);
        vk_exec_image_gone(entry->source.image);
        vk_defer_image(entry->source.image, NULL);
        __atomic_fetch_add(&alias_relocated_images, 1, __ATOMIC_RELAXED);
    }
    unlock();
    return current;
}

int vk_texture_render_target_load_current(VkImage image, uint64_t addr, const VkImageSubresourceRange *planes) {
    if (!image) return 0;
    const RcRegistryPosition read = vk_exec_resource_position();
    lock();
    int current = 0;
    for (Tex *e = nvn_hm_get(&by_addr, &addr); e; e = e->next_at) {
        if (e->pub.image != image) continue;
        current = image_alias_load_current(e, planes, read);
        break;
    }
    unlock();
    return current;
}

static int render_target_written(VkImage image, uint64_t addr, int loaded, VkTextureAliasRead *seed,
                                 const VkImageSubresourceRange *planes) {
    if (!image) return 0;
    lock();
    for (Tex *e = nvn_hm_get(&by_addr, &addr); e; e = e->next_at) {
        if (e->pub.image != image) continue;
        vk_dlaa_hud_write(image);
        gpu_written_prepared(e);
        if (loaded && planes) {
            const int projected = image_alias_planes_written_locked(e, planes);
            unlock();
            return projected ? 2 : 1;
        }
        if (seed && loaded && !e->alias_full_demand && seed->result.image == image && seed->receiver->serial == e->t.serial) {
            e->alias_full_demand = malloc(seed->demand_count * sizeof *e->alias_full_demand);
            if (e->alias_full_demand) {
                memcpy(e->alias_full_demand, seed->demands, seed->demand_count * sizeof *seed->demands);
                e->alias_full_count = seed->demand_count;
            }
        }
        int projected = 0;
        if (loaded && e->alias_full_count) {
            RcRegistryPosition output = vk_exec_resource_position();
            if (rc_registry_position_valid(output) && output.ordinal < UINT64_MAX) {
                output.ordinal |= 1;
                if (e->bound_to) bound_alias_whole_written(e, output);
                else if (image_alias_placement_current(e)) projected = image_alias_note_written(e, NULL, 0, output);
            }
        }
        unlock();
        return projected ? 2 : 1;
    }
    unlock();
    return 0;
}

int vk_texture_render_target_written(VkImage image, uint64_t addr) {
    return render_target_written(image, addr, 0, NULL, NULL);
}

int vk_texture_render_target_loaded_written(VkImage image, uint64_t addr, VkTextureAliasRead *seed,
                                           const VkImageSubresourceRange *planes) {
    return render_target_written(image, addr, 1, seed, planes);
}

static int finalize_slot(int id, const TexKey *key, uint64_t serial) {
    TexSlot *s = &tslots[id];
    if (s->finalized || (uintptr_t)s->t.mem != key->addr) return 0;
    TexKey own;
    make_key(&s->t, &own);
    if (memcmp(&own, key, sizeof own)) return 0;
    if (s->t.serial != serial) {
        n_fin_other++; n_fin_other_hm += terrain_heightmap(&s->t);
        return 0;
    }
    texture_registration_finalize(s,id);
    s->finalized = 1; s->ce = NULL; s->sample_owned = 0;
    group_finalize_slot(id);
    n_fin_own++;
    return 1;
}

static int texture_finalize_slot(int id, const TexKey *key, uint64_t serial, uint64_t queued_publication) {
    if (!queued_publication) return finalize_slot(id, key, serial);
    const TexSlot *slot = &tslots[id];
    if (slot->finalized || (uintptr_t)slot->t.mem != key->addr || slot->t.serial != serial) return 0;
    TexKey own;
    make_key(&slot->t, &own);
    return !memcmp(&own, key, sizeof own) && texture_registration_pending(slot, queued_publication);
}

static int texture_finalize_slots(const TexKey *key, uint64_t serial, uint64_t queued_publication) {
    if (!sinfo) return 0;
    int changed = 0;
    uint32_t bucket = agen_idx(key->addr);
    for (int id = bucket_head[bucket], next; id >= 0; id = next) {
        next = slot_next[id];
        changed |= texture_finalize_slot(id, key, serial, queued_publication);
        if (queued_publication && changed) return 1;
    }
    // Finalizing a member can move it or recycle its group. Save both links before changing it.
    for (int g = bucket_ghead[bucket], next_group; g >= 0; g = next_group) {
        next_group = grp[g].gnext;
        for (int id = grp[g].pub.head, next; id >= 0; id = next) {
            next = slot_next[id];
            changed |= texture_finalize_slot(id, key, serial, queued_publication);
            if (queued_publication && changed) return 1;
        }
    }
    return changed;
}

int vk_texture_finalize_registration_ordered(const tex_t *t, uint64_t queued_publication) {
    TexKey key;
    make_key(t, &key);
    lock();
    queued_publication = texture_registration_cutoff_locked(queued_publication);
    if (queued_publication && texture_finalize_slots(&key, t->serial, queued_publication)) {
        unlock();
        return 0;
    }
    if (texture_finalize_slots(&key, t->serial, 0)) tex_gen_bump(key.addr);
    unlock();
    return 1;
}

static int texture_release(const tex_t *t, int finalize_registrations, uint64_t queued_publication) {
    if (!t || !t->mem) return 1;
    TexKey k;
    make_key(t, &k);
    lock();
    queued_publication = texture_registration_cutoff_locked(queued_publication);
    if (finalize_registrations && queued_publication && texture_finalize_slots(&k, t->serial, queued_publication)) {
        unlock();
        return 0;
    }
    rc_registry_finalize_object(rc_registry_runtime(), t->serial,
                                (RcSourceRange){RC_GUEST_COMPATIBILITY_BACKING, (uintptr_t)t->mem, t->L.size});
    Tex *e = nvn_hm_get(&by_key, &k);
    if (e && e->source_mapping && e->t.serial==t->serial) {
        const TextureSourceMapping *mapped=e->source_mapping;
        for (uint32_t i=0;i<mapped->count;i++)
            rc_registry_finalize_object(rc_registry_runtime(),t->serial,mapped->intervals[i].range);
    }
    // Staleness belongs to the registered descriptor, not the cached image: a released Tex can be destroyed before the
    // slot looks again (eviction, the released cap, start_at for a mirrored one). A registered texture may also be
    // finalized before its image is created.
    // Only the slots this texture object registered (its initialization serial): a slot registered with another
    // texture initialized at the same storage with the same parameters names that one, which is still live. Ocarina
    // streams terrain heightmaps (R32F 260x260) through a fixed set of storage and initializes and registers the next
    // chunk's texture there before it finalizes the previous one; finalizing the new registration left the slot stale,
    // the draws sampled the zero stand-in, and the chunk was drawn at height zero, tens of metres below the ground.
    int changed = finalize_registrations && texture_finalize_slots(&k, t->serial, 0);
    if (e && !e->released && (!e->source_canonical || e->t.serial==t->serial)) {
        mark_released(e);
        changed = 0;   // the image's release already invalidated the address bucket
        sweep_released();
    }
    if (changed) tex_gen_bump(k.addr);
    unlock();
    return 1;
}

int vk_texture_release_ordered(const tex_t *t, uint64_t queued_publication) {
    return texture_release(t, 1, queued_publication);
}
void vk_texture_release(const tex_t *t) {
    if (!vk_texture_release_ordered(t, 0)) rt_fatal("vk: direct texture release requires an idle registration resolver");
}
void vk_texture_release_replayed(const tex_t *t) { texture_release(t, 0, 0); }

void vk_texture_range_gone(uint64_t lo, uint64_t size, VmaAllocation alloc) {
    lock();
    rc_registry_range_gone(rc_registry_runtime(), (RcSourceRange){1, lo, size});
    Tex **list = malloc(sizeof *list * (size_t)(by_key.n + 1));
    int n = 0;
    for (uint32_t i = 0; i < by_key.cap; i++) {
        Tex *e = by_key.vals[i];
        if (e && ((e->key.addr >= lo && e->key.addr - lo < size) || (alloc && e->bound_to == alloc))) list[n++] = e;
    }
    for (int i = 0; i < n; i++) drop_tex(list[i], DROP_RANGE);
    free(list);
    unlock();
}

// ---------------------------------------------------------------- descriptor slots
int vk_texture_register_in_pool_ordered(uint64_t owner, int logical, const tex_t *t, const view_t *v,
                                        uint64_t queued_publication) {
    if (logical < 0 || logical >= (1 << 20)) rt_fatal("vk: texture slot %d out of range", logical);
    lock();
    queued_publication = texture_registration_cutoff_locked(queued_publication);
    int previous = vk_texture_pool_slot_locked(owner, logical);
    if (previous >= 0 && texture_registration_pending(&tslots[previous], queued_publication) &&
        !texture_registration_same(&tslots[previous], t, v)) {
        unlock();
        return 0;
    }
    int id = texture_pool_claim(owner, logical);
    if (id >= ntslots) {
        int n = ntslots ? ntslots : 1024;
        while (n <= id) n *= 2;
        TexSlot *s = realloc(tslots, sizeof *s * (size_t)n);
        if (!s) rt_fatal("vk: out of memory for texture slots");
        memset(s + ntslots, 0, sizeof *s * (size_t)(n - ntslots));
        tslots = s, ntslots = n;
    }
    if (!sinfo) {
        uint64_t *p = calloc(1 << 20, sizeof *p);
        slot_next = malloc(sizeof *slot_next << 20), slot_prev = malloc(sizeof *slot_prev << 20);
        slot_grp = malloc(sizeof *slot_grp << 20);
        slot_bucket = calloc(1 << 20, sizeof *slot_bucket);
        if (!p || !slot_next || !slot_prev || !slot_grp || !slot_bucket) rt_fatal("vk: out of memory for texture slot tokens");
        for (int i = 0; i < (1 << 20); i++) slot_prev[i] = -2, slot_next[i] = -1, slot_grp[i] = -1;
        for (int i = 0; i < AGEN_N; i++) bucket_head[i] = -1, bucket_ghead[i] = -1;
        __atomic_store_n(&sinfo, p, __ATOMIC_RELEASE);
    }
    TexSlot *s = &tslots[id];
    s->pool_owner = owner;
    s->logical_id = logical;
    // The same texture and view registered again (Ocarina rewrites much of its descriptor pool every frame): the slot
    // keeps its serial and resolved entry, so the texture pool refresh (vk_exec_draw.c pool_sync_entries) does not
    // resolve it again. Only while that entry is live: after a release, a registration is what makes a slot current
    // again (slot_resolve's stale rule), so it goes the full way. A slot held out of the pool (cheld) keeps that too:
    // the same descriptor names the same held texture. Both only while the resolution is current (cgen): a destroyed
    // entry bumped the generation and its record may be freed, so ce is not read past that.
    if (s->used && !s->finalized && texture_registration_source(s) && texture_registration_same(s, t, v)) {
        n_same_regs++;
        unlock();
        return 1;
    }
    int current = s->used && !s->finalized && s->cgen == agen[sinfo[id] & 0xffff];
    if (current && ((s->ce && !s->ce->released) || s->cheld) && !memcmp(&s->t, t, sizeof *t) &&
        s->has_view == (v != NULL) && (!v || !memcmp(&s->v, v, sizeof *v))) {
        n_same_regs++;
        unlock();
        return 1;
    }
    // Replay history changes with the descriptor or its lifetime. Association refresh can repeat under
    // the same logical registration even when its cache never selected an image or lost its current entry.
    if (!texture_registration_same(s, t, v)) texture_registration_publish(s,id,t,v);
    s->t = s->registration->descriptor;
    if (!s->used && id < VK_POOL_TEX) pool_slots++;
    s->used = 1;
    s->finalized = 0;
    s->ce = NULL;
    s->sample_owned = 0;
    s->cheld = 0;
    s->absent_mapping = s->absent_protection = 0;
    slots_gen++;
    if (!++reg_serial) reg_serial = 1;
    __atomic_store_n(&sinfo[id], (uint64_t)reg_serial << 16 | agen_idx((uintptr_t)t->mem), __ATOMIC_RELEASE);
    dirty_push((uint32_t)id);
    s->has_view = s->registration->has_view;
    s->v = s->registration->view;
    s->khash = 0;
    if (!tex_mirrored(t)) {   // FNV-1a over the key (make_key zeroes its padding) and the view
        TexKey k;
        make_key(t, &k);
        uint64_t h = 0xcbf29ce484222325ull;
        const uint8_t *b = (const uint8_t *)&k;
        for (size_t i = 0; i < sizeof k; i++) h = (h ^ b[i]) * 0x100000001b3ull;
        b = (const uint8_t *)&s->v;
        for (size_t i = 0; i < sizeof s->v; i++) h = (h ^ b[i]) * 0x100000001b3ull;
        s->khash = (h ^ s->has_view) | 1;
    }
    slot_place(id, agen_idx((uintptr_t)t->mem), s->khash);
    if (id < VK_POOL_TEX && !s->khash && t->mem && stream_images_enabled() && !nvn_gpu_only((uintptr_t)t->mem))
        stream_image_request(t);
    unlock();
    return 1;
}

void vk_texture_register_in_pool(uint64_t owner, int logical, const tex_t *t, const view_t *v) {
    if (!vk_texture_register_in_pool_ordered(owner, logical, t, v, 0))
        rt_fatal("vk: direct texture registration requires an idle registration resolver");
}

void vk_texture_register(int id, const tex_t *t, const view_t *v) {
    vk_texture_register_in_pool(0, id, t, v);
}

static void texture_pool_close_slot(int native_slot) {
    TexSlot *s = &tslots[native_slot];
    texture_registration_finalize(s, native_slot);
    slot_unplace(native_slot);
    __atomic_store_n(&sinfo[native_slot], 0, __ATOMIC_RELEASE);
    dirty_push((uint32_t)native_slot);
    *s = (TexSlot){0};
    if (native_slot < VK_POOL_TEX) pool_slots--;
    else {
        s->free_slot = texture_free_extra_slot;
        texture_free_extra_slot = native_slot;
    }
}

static int texture_pool_needs_replay(const TexturePoolNames *names, int primary_count, uint64_t queued_publication) {
    for (int id = 0; id < primary_count; id++)
        if (texture_registration_pending(&tslots[id], queued_publication)) return 1;
    for (uint32_t i = 0; i < names->extra_slots.cap; ++i) if (names->extra_slots.vals[i]) {
        int id = (int)(intptr_t)names->extra_slots.vals[i] - 1;
        if (texture_registration_pending(&tslots[id], queued_publication)) return 1;
    }
    return 0;
}

int vk_texture_pool_release_ordered(uint64_t owner, uint64_t queued_publication) {
    lock();
    queued_publication = texture_registration_cutoff_locked(queued_publication);
    TexturePoolNames *names = nvn_hm_get(&texture_pool_names, &owner);
    if (names) {
        int primary = vk_texture_pool_primary(owner);
        int primary_count = primary ? (names->count < VK_POOL_TEX ? names->count : VK_POOL_TEX) : 0;
        if (queued_publication && texture_pool_needs_replay(names, primary_count, queued_publication)) {
            unlock();
            return 0;
        }
        nvn_hm_del(&texture_pool_names, &owner);
        if (primary) {
            for (int id = 0; id < primary_count; ++id)
                if (tslots[id].used) texture_pool_close_slot(id);
            __atomic_store_n(&texture_primary_pool, UINT64_MAX, __ATOMIC_RELEASE);
        }
        for (uint32_t i = 0; i < names->extra_slots.cap; ++i)
            if (names->extra_slots.vals[i])
                texture_pool_close_slot((int)(intptr_t)names->extra_slots.vals[i] - 1);
        texture_pool_names_free(names);
        slots_gen++;
    }
    unlock();
    return 1;
}

void vk_texture_pool_release(uint64_t owner) {
    if (!vk_texture_pool_release_ordered(owner, 0))
        rt_fatal("vk: direct texture pool release requires an idle registration resolver");
}

uint64_t vk_texture_pool_slot_token(uint64_t owner, int logical) {
    if (logical >= 0 && logical < VK_POOL_TEX && vk_texture_pool_primary(owner))
        return vk_texture_slot_token(logical);
    lock();
    int slot = vk_texture_pool_slot_locked(owner, logical);
    uint64_t token = slot >= 0 ? vk_texture_slot_token(slot) : 0;
    unlock();
    return token;
}

// The descriptor hash of a GPU-written slot: two slots with equal hashes, the same address generation and no entry
// created, destroyed, released or taken back between their lookups (vk_texture_entry_gen) resolve alike. 0 for an
// unregistered or CPU-written slot (its resolution depends on when it was registered: slot_resolve's stale rule).
uint64_t vk_texture_slot_khash_locked(int id) { return id >= 0 && id < ntslots && tslots[id].used ? tslots[id].khash : 0; }
uint32_t vk_texture_entry_gen(void) { return tex_gen; }

// The entry slot s resolves to, and the view and has_view a caller gets with it (the slot's, with the descriptor's
// swizzle when the entry is another descriptor at the same storage). NULL when the slot names no texture.
// Entry creation budget of slot lookups (vk_texture_create_budget_locked): -1 none. The bindless pools look up every
// registered slot, and most of a pool is stale descriptors (storage freed or reused); with a budget a lookup creates at
// most that many entries, only for mapped storage, and notes the slots it left for later (create_deferred).
static int create_budget = -1, create_deferred;
// A slot whose stand-in a shader sampled is on screen as that stand-in: its texture is made by the next lookup even
// with the budget at 0 (the frame's creation time spent, vk_exec_draw.c pool_create_ns), WANT_PER_FRAME of them a
// present. Left to the budget, it stayed dark for as long as the refresh had no time over, about a second in a town.
#define WANT_PER_FRAME 32
static int want_take(void) {
    static uint64_t frame = ~0ull;
    static int left;
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (f != frame) frame = f, left = WANT_PER_FRAME;
    return left > 0 ? left-- : 0;
}

void vk_texture_create_budget_locked(int n) { create_budget = n, create_deferred = 0; }
int vk_texture_create_deferred_locked(void) { int d = create_deferred; create_deferred = 0; return d; }

// A cache hit by address and descriptor identifies a representation, not the object that registered it.
static int slot_finalized_owner(const TexSlot *slot, const Tex *entry) {
    return entry && entry->released && !entry->pub.gone && slot->t.serial &&
        entry->t.serial == slot->t.serial && entry->t.L.size == slot->t.L.size;
}

// NX2NAVI_TEX_STALE_KEPT (default 1; 0: the stand-in, as before): a finalized slot of a CPU-written texture resolves to
// its own entry while that entry holds the texture's content: uploaded or drawn by the GPU, and neither superseded by
// another descriptor at its address nor overwritten. The game finalizes texture objects on its own thread ahead of the
// replay, which still draws the frame the game recorded before that; on the console the memory still holds the texels
// those draws read. Kakariko moves about 30 of its textures to new addresses every four or five frames: each move
// finalized the old descriptors, the replay's draws of the frame before then met finalized slots, and their stand-ins
// took the village's haze out of a frame a few times a minute (thousands of stand-in lookups in 60 frames). The image
// is sampled as it is: the lookup neither takes the entry back nor reads its storage (vk_texture_by_id_locked).
static int stale_kept(const Tex *own) {
    static int on = -1;
    if (on < 0) on = rt_knob("TEX_STALE_KEPT", "1") == 1;
    return on && own && !own->superseded && !own->overwritten && (own->uploaded || own->pub.gpu_owned);
}

// Only a lack of readable backing with no alias at the address is reusable. Existing aliases can acquire GPU
// content without a mapping change, and budget, eviction and allocation failures need their ordinary retries.
static int slot_storage_readable(TexSlot *s) {
    uint64_t addr = (uint64_t)(uintptr_t)s->t.mem, size = s->t.L.size;
    uint64_t mapping = mem_mapping_serial(), protection = mem_protection_serial();
    int readable = mem_readable(addr, size);
    if (!readable && !s->finalized && !nvn_hm_get(&by_addr, &addr) &&
        mem_mapping_range_unchanged(addr, size, mapping) &&
        mem_protection_range_unchanged(addr, size, protection)) {
        s->absent_mapping = mapping, s->absent_protection = protection;
        PD.absence_learned++;
    }
    return readable;
}

static int slot_absence_valid(const TexSlot *s, uint32_t generation) {
    uint64_t addr = (uint64_t)(uintptr_t)s->t.mem;
    int valid = !s->ce && !s->finalized && s->cgen == generation && s->absent_mapping &&
           mem_mapping_range_unchanged(addr, s->t.L.size, s->absent_mapping) &&
           mem_protection_range_unchanged(addr, s->t.L.size, s->absent_protection);
    PD.absence_reused += (uint64_t)valid;
    return valid;
}

static void slot_result_view(const TexSlot *s, const Tex *e, view_t *view, int *has_view) {
    const TextureRegistration *record = s->registration;
    int qualified = record && record->source && record->source == e;
    *view = qualified ? record->view : s->v;
    *has_view = qualified ? record->has_view : s->has_view;
    if (!e || (*has_view && view->set_swizzle)) return;
    const nvn_texdesc *d = qualified ? &record->descriptor.d : &s->t.d;
    uint8_t sw[4] = {(uint8_t)d->swizzle_r, (uint8_t)d->swizzle_g, (uint8_t)d->swizzle_b, (uint8_t)d->swizzle_a};
    if (!(sw[0] | sw[1] | sw[2] | sw[3]))
        sw[0] = NVN_TEXTURE_SWIZZLE_R, sw[1] = NVN_TEXTURE_SWIZZLE_G,
        sw[2] = NVN_TEXTURE_SWIZZLE_B, sw[3] = NVN_TEXTURE_SWIZZLE_A;
    if (memcmp(sw, e->pub.swz, sizeof sw)) {
        if (!*has_view) memset(view, 0, sizeof *view);
        memcpy(view->swz, sw, sizeof sw);
        view->set_swizzle = 1;
        *has_view = 1;
    }
}

// Shader selection needs the registered type and the representation's format, not uploaded texels. These
// metadata values deliberately have no image handle or readiness flags and must never be used as a binding.
static VkTexImage shader_metadata_of(const VkTexImage *p) {
    return (VkTexImage){.format = p->format, .type = p->type, .view_type = p->view_type,
        .samples = p->samples, .width = p->width, .height = p->height, .depth = p->depth,
        .levels = p->levels, .layers = p->layers};
}
static int shader_metadata_cold(const tex_t *t, VkTexImage *out) {
    const nvn_texdesc *d = &t->d;
    if (!t->mem || d->target == NVN_TEXTURE_TARGET_BUFFER) return 0;
    if (!vk_ctx()) return -1;
    TexVkFormat f;
    if (!tex_vk_format(d->format, &f) || !tex_vk_format_supported(&f)) return 0;
    nvn_texlayout layout;
    nvn_tex_layout(d, &layout);
    uint32_t layers = 1, samples = d->samples > 1 ? (uint32_t)d->samples : 1;
    VkImageType type = VK_IMAGE_TYPE_2D;
    switch (d->target) {
    case NVN_TEXTURE_TARGET_1D: type = VK_IMAGE_TYPE_1D; break;
    case NVN_TEXTURE_TARGET_1D_ARRAY: type = VK_IMAGE_TYPE_1D; layers = layout.layers; break;
    case NVN_TEXTURE_TARGET_3D: type = VK_IMAGE_TYPE_3D; break;
    case NVN_TEXTURE_TARGET_2D_ARRAY: case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY:
    case NVN_TEXTURE_TARGET_CUBEMAP: case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: layers = layout.layers; break;
    default: break;
    }
    // Detail reduction applies only to 2D/2D-array ASTC images, and shadow scaling only to depth arrays. Neither
    // changes these shader-visible type answers. ASTC's optional BC1/BC3 choice has no integer view format answer.
    int cube = type == VK_IMAGE_TYPE_2D && layers >= 6 && umax(d->width, 1) == umax(d->height, 1) && samples == 1;
    VkImageViewType view_type = type == VK_IMAGE_TYPE_1D ?
        (d->target == NVN_TEXTURE_TARGET_1D_ARRAY ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D) :
        type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D :
        cube && d->target == NVN_TEXTURE_TARGET_CUBEMAP ? VK_IMAGE_VIEW_TYPE_CUBE :
        cube && d->target == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY :
        layers > 1 || d->target == NVN_TEXTURE_TARGET_2D_ARRAY || d->target == NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY ?
        VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    *out = (VkTexImage){.format = f.vk, .type = type, .view_type = view_type, .samples = samples,
        .width = umax(d->width, 1), .height = type == VK_IMAGE_TYPE_1D ? 1 : umax(d->height, 1),
        .depth = type == VK_IMAGE_TYPE_3D ? umax(d->depth, 1) : 1, .layers = layers, .levels = umax(d->levels, 1)};
    return 1;
}
int vk_texture_transfer_write_geometry(const tex_t *t, VkTexImage *out) {
    TexVkFormat f;
    if (!t || shader_metadata_cold(t, out) != 1 || !tex_vk_format(t->d.format, &f)) return 0;
    out->aspect = (f.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (f.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    if (!out->aspect) out->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    out->scale = shadow_scale_of(&t->d, &f, out->samples, tex_mirrored(t));
    return 1;
}

static int shader_metadata_equal(const VkTexImage *a, const VkTexImage *b, const view_t *v, int hv) {
    // A view target fully determines gfx_type_of; without it only view kind and multisample class matter.
    return ((hv && v->set_target) || (a->view_type == b->view_type && (a->samples > 1) == (b->samples > 1))) &&
        (!(hv && v->set_format) || a->format == b->format);
}
static void shader_metadata_merge(VkTexImage *out, int *state, const VkTexImage *candidate,
                                  const view_t *view, int has_view) {
    int next = candidate ? 1 : 2;
    if (!*state) { *state = next; if (candidate) *out = shader_metadata_of(candidate); return; }
    if (*state != next || (candidate && !shader_metadata_equal(out, candidate, view, has_view))) *state = -1;
}
int vk_texture_metadata_locked(int logical, VkTexImage *out, view_t *view, int *has_view) {
    *out = (VkTexImage){0}; *view = (view_t){0}; *has_view = 0;
    const TextureRegistration *history;
    int historical=texture_registration_resolve(logical,&history,NULL);
    if (historical == VK_TEXTURE_REGISTRATION_ABSENT) return 0;
    if (historical == VK_TEXTURE_REGISTRATION_GONE) {
        *view = history->view;
        *has_view = history->has_view;
        return shader_metadata_cold(&history->descriptor, out) > 0;
    }
    if (historical>0) {
        *out=shader_metadata_of(&history->exact);
        *view=history->exact_view;
        *has_view=history->has_exact_view;
        return 1;
    }
    int id = vk_texture_pool_slot_locked(vk_exec_texture_pool(), logical);
    if (id < 0 || id >= ntslots || !tslots[id].used) return 0;
    const TexSlot *s = &tslots[id];
    *view = s->v; *has_view = s->has_view;
    const Tex *source = texture_registration_source(s);
    if (source) {
        *out = shader_metadata_of(&source->pub);
        slot_result_view(s, source, view, has_view);
        return 1;
    }
    if (s->ce && s->cgen == agen[sinfo[id] & 0xffff] && !s->ce->pub.gone) {
        *out = shader_metadata_of(&s->ce->pub);
        slot_result_view(s, s->ce, view, has_view);
        return 1;
    }
    TexKey key;
    make_key(&s->t, &key);
    const Tex *own = nvn_hm_get(&by_key, &key);
    if (own && !own->released && !s->finalized) {
        *out = shader_metadata_of(&own->pub); slot_result_view(s, own, view, has_view); return 1;
    }
    int cpu_slot = tex_mirrored(&s->t), state = 0, any_state = 0, any_certain = 0;
    VkTexImage any = {0};
    for (const Tex *p = nvn_hm_get(&by_addr, &key.addr); p; p = p->next_at) {
        if (p->released || p->key.d.target != key.d.target) continue;
        // CPU overwrite decides whether a mirrored GPU alias still owns the bytes. Do not read or write-watch
        // those bytes for shader selection: retain both possible choices and accept only agreeing metadata.
        int gpu_possible = p->pub.gpu_owned && (!p->pub.mirrored || p->gpu_dirty);
        int gpu_certain = p->pub.gpu_owned && !p->pub.mirrored;
        if (same_but_swizzle(&p->key, &key) && (!cpu_slot || !s->finalized || gpu_possible)) {
            shader_metadata_merge(out, &state, &p->pub, view, *has_view);
            if (!cpu_slot || !s->finalized || gpu_certain) return state == 1 ? 1 : -1;
        }
        if (!any_certain && (!cpu_slot || gpu_possible) && follow_size_matches(p, &key)) {
            shader_metadata_merge(&any, &any_state, &p->pub, view, *has_view);
            any_certain = !cpu_slot || gpu_certain;
        }
    }
    if (any_state == -1) return -1;
    if (any_state) shader_metadata_merge(out, &state, &any, view, *has_view);
    if (!any_certain) {
        if (own && ((!cpu_slot && !own->superseded) ||
            (cpu_slot && s->finalized && slot_finalized_owner(s, own) &&
             (stale_kept(own) || (own->material && !own->pub.image)))))
            shader_metadata_merge(out, &state, &own->pub, view, *has_view);
        else if (cpu_slot && s->finalized) shader_metadata_merge(out, &state, NULL, view, *has_view);
        else {
            VkTexImage cold = {0};
            int known = shader_metadata_cold(&s->t, &cold);
            if (known < 0) return -1;
            shader_metadata_merge(out, &state, known ? &cold : NULL, view, *has_view);
        }
    }
    return state == 1 ? 1 : state == 2 ? 0 : -1;
}

static Tex *slot_resolve(TexSlot *s, view_t *view, int *has_view, int private_output,
    uint32_t *installed_generation) {
    s->absent_mapping = s->absent_protection = 0;
    *view = s->v;
    *has_view = s->has_view;
    TexKey k;
    make_key(&s->t, &k);
    Tex *e = nvn_hm_get(&by_key, &k);
    int stale = 0;
    if (!e || e->released || s->finalized) {   // a finalized slot follows live GPU content, not newly reused CPU bytes
        // Prefer the live entry that differs from the slot descriptor only in its swizzle: transient render targets
        // share storage, and the newest one at the address is usually another size. The map screen samples its
        // 2250x1080 map target through an (R,G,B,1) descriptor and followed a 960x60 target at the same address.
        Tex *own = e, *any = NULL;
        e = NULL;
        // A slot whose content the CPU writes (tex_mirrored) follows another image only for content its own bytes do
        // not hold, the GPU's: Ocarina rasterizes each UI caption on the CPU into a small r8 glyph atlas and reuses the
        // memory of a freed one for the next, of another width. Following the older 256x39 atlas at the address, the
        // replay uploaded the new 128-wide bytes with a 256-texel row, and the Basic Controls screen's ZL caption
        // ("Target") sampled a mix of its glyphs and stale ones. Without such an image the slot gets its own below
        // (entry_of), uploaded from its storage with its own geometry.
        int cpu_slot = tex_mirrored(&s->t);
        for (Tex *p = nvn_hm_get(&by_addr, &k.addr); p; p = p->next_at) {
            if (p->released) continue;
            // Only an entry of the slot's target: Ocarina's volumetric fog registers a 3D two-channel volume (32x24x64)
            // over the storage of the bloom pass's 480x270 2D target; followed, the fog computes and the fog pass got
            // that 2D image, no 3D view can be made of it (vk_exec_draw.c get_view) and they read and wrote stand-ins.
            // With the target kept they get the volume itself.
            if (p->key.d.target != k.d.target) continue;
            if (same_but_swizzle(&p->key, &k) && (!cpu_slot || !s->finalized || alias_has_gpu_content(p))) { e = p; break; }
            if (!any && (!cpu_slot || alias_has_gpu_content(p)) && follow_size_ok(p, &k)) any = p;
        }
        // A finalized CPU descriptor can reconstruct its own retained provider without consulting freed storage.
        const int kept_owner = cpu_slot && s->finalized && slot_finalized_owner(s, own);
        if (!e && !any && kept_owner && own->material && !own->pub.image)
            content_require_resident(own);
        if (!e && any) e = any;
        else if (!e && !cpu_slot) e = own && own->superseded ? NULL : own;   // a superseded one: entry_of takes it back
        else if (!e && kept_owner && stale_kept(own)) e = own, n_stale_kept++;
        else if (!e && cpu_slot && s->finalized) stale = 1, n_stale++, n_stale_hm += terrain_heightmap(&s->t);
    }
    resolve_stale = stale;
    // A stale same-key owner cannot enter legacy alias-copy revival during ordered capture.
    if (!e && private_output && !stale) e = nvn_hm_get(&by_key, &k);
    if (!e && s->t.mem && !stale) {
        // evicted by disuse: the pool refresh keeps the stand-in, without spending the creation budget on it
        if (pool_ctx && holds.n && nvn_hm_get(&holds, &k)) resolve_held = 1;
        else if (create_budget < 0) e = entry_of_mode(&s->t, private_output, installed_generation);
        // Unmapped storage first: such a slot has nothing to make, now or later. Asked after the budget, every stale
        // slot a refresh met with the budget at 0 was noted as left: in a busy frame (its creation time spent) that
        // was about a thousand slots at once, which vk_exec_draw.c pool_sync_entries took for an area load, several
        // times a second in some places, and each time lifted the count budget and the frame's creation time.
        else if (!slot_storage_readable(s)) e = NULL;
        else if (!create_budget && !(s->cwant && want_take())) create_deferred = 1;
        else {
            e = entry_of_mode(&s->t, private_output, installed_generation);
            if (create_budget > 0) create_budget--;
        }
        if (e) s->cwant = 0;
    }
    if (e && e->retiring) {   // retired by disuse: the pool refresh gets the stand-in, any other lookup takes it back
        if (pool_ctx) e = NULL, resolve_held = 1;
        else retire_cancel(e);
    }
    // A followed texture is another descriptor at the same storage: its image holds the content, but sampling takes the
    // slot descriptor's swizzle. The UI renders text into RGBA8 and samples it through a (A,A,A,A) descriptor; with the
    // render target's RGBA swizzle the text blur saw R = 1 everywhere and drew solid boxes behind tips and labels.
    slot_result_view(s, e, view, has_view);
    return e;
}

// Ordinary bindings use the source's own authority revision, not every unrelated writer in the scene. The memory
// observation still refreshes once per submit, and a newly overlapping producer or crossed write boundary refuses.
static int source_binding_ordered(const Tex *e) {
    TextureSourceAuthority content = rc_registry_source_access_content(source_access_anchor(e));
    return !e->source_blocked && (content.ordered.handle.id || content.legacy.handle.id);
}
static TextureBindingProof source_binding_proof(Tex *e, RcRegistryPosition position, int kind) {
    TextureBindingProof key = {.position = position, .kind = (uint8_t)kind, .image = e->pub.image,
        .wgen = e->wgen, .writes = e->wt_n, .authority = rc_registry_ordered_epoch(rc_registry_runtime()),
        .mapping = mem_mapping_serial(), .protection = mem_protection_serial()};
    if (kind == 1 || kind == 3) {
        RcRegistryReadObservation permission = source_latest_read(e);
        const RcRegistryReadObservation *o = &permission;
        key.handle = o->handle; key.range = o->range; key.revision = o->revision;
        key.content_revision = o->content_revision; key.guard = o->guard; key.scope = o->scope;
        key.origin = o->position; key.edge = o->next_write; key.stamp = e->source_stamp;
        key.sealed_through = o->sealed_through;
        key.topology_revision = o->topology_revision;
    } else {
        const RcRegistryBindingObservation *o = &e->compatibility_receipt.observation;
        key.handle = o->handle; key.range = o->range; key.revision = o->revision;
        key.guard = o->guard; key.scope = o->scope; key.origin = o->position; key.edge = o->next_read;
        key.stamp.mapping = e->compatibility_mapping; key.stamp.protection = e->compatibility_protection;
        key.provenance = o->provenance; key.writer_kinds = o->writer_kinds;
        key.representation = o->image_binding;
        key.sealed_through = o->sealed_through;
        key.topology_revision = o->topology_revision;
        key.next_producer = o->next_producer;
    }
    return key;
}
static int source_binding_proof_same(const TextureBindingProof *a, const TextureBindingProof *b) {
    return a->authority && a->kind == b->kind && a->authority == b->authority &&
        a->mapping == b->mapping && a->protection == b->protection &&
        a->position.scene == b->position.scene && a->position.ordinal == b->position.ordinal &&
        a->origin.scene == b->origin.scene && a->origin.ordinal == b->origin.ordinal &&
        a->handle.id == b->handle.id && a->handle.index == b->handle.index &&
        a->range.backing == b->range.backing && a->range.offset == b->range.offset && a->range.size == b->range.size &&
        a->revision == b->revision && a->content_revision == b->content_revision &&
        a->topology_revision == b->topology_revision &&
        a->guard == b->guard && a->scope == b->scope &&
        a->edge.scene == b->edge.scene && a->edge.ordinal == b->edge.ordinal &&
        a->sealed_through.scene == b->sealed_through.scene && a->sealed_through.ordinal == b->sealed_through.ordinal &&
        a->next_producer.scene == b->next_producer.scene && a->next_producer.ordinal == b->next_producer.ordinal &&
        source_stamp_equal(&a->stamp, &b->stamp) && a->image == b->image && a->wgen == b->wgen &&
        a->writes == b->writes && a->provenance == b->provenance && a->writer_kinds == b->writer_kinds &&
        a->representation.image == b->representation.image &&
        a->representation.hold.id == b->representation.hold.id &&
        a->representation.hold.index == b->representation.hold.index;
}
static int source_binding_proof_stable(const TextureBindingProof *key) {
    return key->authority && key->authority == rc_registry_ordered_epoch(rc_registry_runtime()) &&
        key->mapping == mem_mapping_serial() && key->protection == mem_protection_serial();
}

static RcRegistryResult source_binding_mapped_permission(Tex *e, RcRegistryPosition position) {
    TextureSourceMapping *mapping = e->source_mapping;
    if (!mapping || !mem_backing_read_hold(mapping->lease)) return RC_REGISTRY_STALE;
    RcRegistryResult result = RC_REGISTRY_STALE;
    if (mem_mapping_range_unchanged(e->pub.addr, e->t.L.size, e->source_stamp.mapping)) {
        result = rc_registry_source_access_read_extents(rc_registry_runtime(), mapping->access, mapping->count,
                                                       submit_epoch, position, &e->source_vector_read);
        if (result == RC_REGISTRY_OK &&
            !mem_protection_range_unchanged(e->pub.addr, e->t.L.size, e->source_stamp.protection))
            result = RC_REGISTRY_STALE;
    }
    mem_read_release();
    return result;
}

static int source_binding_mapped_current(Tex *e, RcRegistryPosition position, int needs_version,
                                         const TextureBindingProof *before) {
    int refresh = e->checked != submit_epoch;
    uint64_t freshness_epoch = refresh ? rc_registry_authority_epoch(rc_registry_runtime()) : 0;
    int fresh = !refresh || pool_deps_certificate(e);
    if (fresh && needs_version) content_version(e, e->material);
    RcRegistryResult result = source_binding_mapped_permission(e, position);
    if (result != RC_REGISTRY_OK) {
        ordinary_path.registry++;
        source_note_refusal(e, SOURCE_REFUSAL_PERMISSION, result);
        return 0;
    }
    if (!fresh || (needs_version && !e->material_version.id)) {
        if (fresh) ordinary_path.material++;
        else ordinary_path.unchecked++;
        source_note_refusal(e, SOURCE_REFUSAL_PERMISSION, RC_REGISTRY_STALE);
        return 0;
    }
    if (refresh) {
        e->checked = submit_epoch;
        e->checked_authority = freshness_epoch;
    }
    TextureBindingProof renewed = source_binding_proof(e, position, 1);
    // An unrelated writer may advance the global epoch during the scoped read. Only reuse this memo
    // under the epochs sampled before validation. A later consumer rechecks the actual ranges.
    renewed.authority = before->authority;
    renewed.mapping = before->mapping;
    renewed.protection = before->protection;
    e->binding_proof = renewed;
    return 1;
}

static int source_binding_current(Tex *e) {
    RcRegistryPosition position = vk_exec_resource_position();
    if (!source_binding_ordered(e)) { ordinary_path.unordered++; return 0; }
    if (!rc_registry_position_valid(position)) { ordinary_path.position++; return 0; }
    if (!texture_source_stamp_valid(&e->source_stamp)) { ordinary_path.stamp++; return 0; }
    if (!source_effects_read_allowed(e)) { ordinary_path.feedback++; return 0; }
    if (e->material && (!e->material->ready || e->material->resident.image != e->pub.image ||
        (rc_input_exact(&e->material->input) && e->material_version.id &&
        !rc_input_equal(&e->material_version.input, &e->material->input)))) { ordinary_path.material++; return 0; }
    int needs_version = e->material && rc_input_exact(&e->material->input) && !e->material_version.id;
    TextureBindingProof key = source_binding_proof(e, position, 1);
    if (!needs_version && e->checked == submit_epoch && key.scope == submit_epoch && source_binding_proof_same(&key, &e->binding_proof) &&
        source_binding_proof_stable(&key)) return 1;
    if (e->source_canonical) return source_binding_mapped_current(e, position, needs_version, &key);
    if (!mem_mapping_range_unchanged(e->pub.addr, e->t.L.size, e->source_stamp.mapping)) { ordinary_path.mapping++; return 0; }
    if (!mem_protection_range_unchanged(e->pub.addr, e->t.L.size, e->source_stamp.protection)) { ordinary_path.protection++; return 0; }
    RcRegistryReadObservation prior = source_latest_read(e);
    if (!source_permission_at(e, position, NULL)) {
        if (prior.scope != submit_epoch) ordinary_path.scope++;
        else if (rc_registry_position_compare(position, prior.position) < 0) ordinary_path.backwards++;
        else ordinary_path.registry++;
        return 0;
    }
    if (!source_binding_proof_stable(&key)) { ordinary_path.race++; return 0; }
    // Carry the dependency owner's already-observed CPU freshness into this binding. Dirty, unobserved,
    // remapped or untracked sources still require actual preparation; a new submit alone does not.
    if (e->checked != submit_epoch) {
        if (!pool_deps_certificate(e)) { ordinary_path.unchecked++; return 0; }
        if (!source_binding_proof_stable(&key)) { ordinary_path.race++; return 0; }
        e->checked = submit_epoch;
        e->checked_authority = rc_registry_authority_epoch(rc_registry_runtime());
    }
    if (needs_version) {
        // Positionless preparation may install exact owned bytes before an ordered consumer exists. Acquire
        // that consumer's version from the already validated material instead of resolving/uploading it again.
        content_version(e, e->material);
        if (!e->material_version.id) { ordinary_path.material++; return 0; }
    }
    TextureBindingProof renewed = source_binding_proof(e, position, 1);
    if (!source_binding_proof_stable(&key)) { ordinary_path.race++; return 0; }
    e->binding_proof = renewed;
    return 1;
}

static int source_binding_compat_receipt(Tex *e, RcRegistryPosition *next_read) {
    compatibility_path.uses++;
    const RcRegistryBindingObservation *o = &e->compatibility_receipt.observation;
    if (!o->handle.id) { compatibility_path.use_empty++; return 0; }
    RcRegistryPosition position = vk_exec_resource_position();
    if (!rc_registry_position_valid(position)) { compatibility_path.use_position++; return 0; }
    // The receipt's scope proves actual preparation in this submit. A notification-ring overflow may clear the
    // unrelated legacy checked field; overlapping changes still invalidate the receipt's own registry revision.
    if (!e->uploaded || e->up_retry || e->compatibility_image != e->pub.image ||
        e->compatibility_wgen != e->wgen || e->compatibility_writes != e->wt_n) {
        compatibility_path.use_identity++; return 0;
    }
    if (o->image_binding.image && (o->image_binding.image != (uint64_t)(uintptr_t)e->pub.image ||
        o->image_binding.hold.id != e->image_authority.id ||
        o->image_binding.hold.index != e->image_authority.index)) {
        compatibility_path.use_identity++; return 0;
    }
    if (!vk_exec_effects_read_allowed(e->pub.addr, e->t.L.size)) { compatibility_path.use_feedback++; return 0; }
    TextureBindingProof key = source_binding_proof(e, position, 2);
    if (key.scope == submit_epoch && source_binding_proof_same(&key, &e->binding_proof) &&
        source_binding_proof_stable(&key)) {
        if (next_read) *next_read = o->next_read;
        compatibility_path.use_ready++;
        return 1;
    }
    if (!mem_mapping_range_unchanged(e->pub.addr, e->t.L.size, e->compatibility_mapping)) {
        compatibility_path.use_mapping++; return 0;
    }
    if (!mem_protection_range_unchanged(e->pub.addr, e->t.L.size, e->compatibility_protection)) {
        compatibility_path.use_protection++; return 0;
    }
    if (o->scope != submit_epoch) { compatibility_path.use_epoch++; return 0; }
    if (position.scene != o->position.scene) { compatibility_path.use_scope++; return 0; }
    if (rc_registry_position_compare(position, o->position) < 0) { compatibility_path.use_backwards++; return 0; }
    RcRegistryPosition sealed = rc_registry_sealed_deadline(o->sealed_through);
    int renew = rc_registry_position_valid(sealed) && rc_registry_position_compare(position, sealed) >= 0 &&
        !rc_registry_position_compare(o->next_read, sealed);
    if (!renew && rc_registry_position_valid(o->next_read) && rc_registry_position_compare(position, o->next_read) >= 0) {
        compatibility_path.use_edge++; return 0;
    }
    RcRegistryBindingReceipt fresh;
    RcRegistryResult result = renew ?
        rc_registry_binding_renew(rc_registry_runtime(), &e->compatibility_receipt, submit_epoch, position, &fresh) :
        rc_registry_binding_revalidate(rc_registry_runtime(), &e->compatibility_receipt, submit_epoch, position, &fresh);
    if (result != RC_REGISTRY_OK) { compatibility_path.use_registry++; return 0; }
    if (!source_binding_proof_stable(&key)) { compatibility_path.use_registry++; return 0; }
    e->compatibility_receipt = fresh;
    TextureBindingProof renewed = source_binding_proof(e, position, 2);
    if (!source_binding_proof_stable(&key)) { compatibility_path.use_registry++; return 0; }
    e->binding_proof = renewed;
    if (next_read) *next_read = fresh.observation.next_read;
    compatibility_path.use_ready++;
    return 1;
}

static int source_binding_receipt(Tex *e, RcRegistryPosition *next_write) {
    if (!source_binding_current(e)) { binding_path.ordinary_refused++; return 0; }
    RcRegistryPosition edge = source_latest_read(e).next_write;
    // An aggregate ends before the next producer's read phase, where writable view checks run.
    if (rc_registry_position_valid(edge)) {
        if (edge.ordinal <= 1) { binding_path.ordinary_refused++; return 0; }
        edge.ordinal--;
    }
    RcRegistryPosition sealed = rc_registry_sealed_deadline(source_latest_read(e).sealed_through);
    if (!rc_registry_position_valid(sealed)) { binding_path.ordinary_refused++; return 0; }
    if (!rc_registry_position_valid(edge) || rc_registry_position_compare(sealed, edge) < 0) edge = sealed;
    if (next_write) *next_write = edge;
    binding_path.ordinary++;
    return VK_TEXTURE_BINDING_SOURCE;
}

static Tex *texture_binding_entry(const TexSlot *slot, int native_slot) {
    Tex *source = texture_registration_source(slot);
    if (source) return source;
    return slot->ce && slot->cgen == agen[sinfo[native_slot] & 0xffff] ? slot->ce : NULL;
}

static VkTextureSampleGeometryResult sample_general_current(const Tex *e, RcRegistryPosition read) {
    if (!e->sample_general_revision) return VK_TEXTURE_SAMPLE_GEOMETRY_LAYOUT_UNOBSERVED;
    if (e->sample_general_upload) {
        uint64_t submitted;
        vk_upload_progress(&submitted, NULL);
        return e->sample_general_upload <= submitted ? VK_TEXTURE_SAMPLE_GEOMETRY_READY :
            VK_TEXTURE_SAMPLE_GEOMETRY_LAYOUT_UNORDERED;
    }
    const RcRegistryPosition initialized = e->sample_general_inline;
    if (!rc_registry_position_valid(initialized)) return VK_TEXTURE_SAMPLE_GEOMETRY_LAYOUT_UNOBSERVED;
    if (rc_registry_position_compare(initialized, read) >= 0) return VK_TEXTURE_SAMPLE_GEOMETRY_LAYOUT_UNORDERED;
    // Same-scene initialization precedes the original read. An earlier scene must have handed its
    // final part to the graphics queue. A stopped recording never supplies a new geometry receipt.
    return initialized.scene == read.scene ||
           (initialized.scene <= vk_sync_issued() && initialized.scene <= vk_sync_handed_fence()) ?
        VK_TEXTURE_SAMPLE_GEOMETRY_READY : VK_TEXTURE_SAMPLE_GEOMETRY_LAYOUT_UNORDERED;
}

static int sample_geometry_view(const tex_t *descriptor, const VkTexImage *image, const view_t *view,
                                int has_view, VkImageSubresourceRange *planes) {
    uint32_t level = 0, levels = image->levels;
    if (has_view) {
        if ((view->set_format && view->format != descriptor->d.format) ||
            (view->set_target && view->target != NVN_TEXTURE_TARGET_2D) || view->set_dsmode ||
            (view->set_layers && (view->min_layer || view->nlayers > 1))) return 0;
        if (view->set_levels) {
            level = view->base_level;
            if (level >= levels) return 0;
            levels -= level;
            if (view->nlevels) {
                if (view->nlevels > levels) return 0;
                levels = view->nlevels;
            }
        }
    }
    *planes = (VkImageSubresourceRange){image->aspect, level, levels, 0, 1};
    return 1;
}

static int sample_geometry_mapping(const Tex *e, RcInterval *mapping) {
    uint32_t count;
    const RcInterval *intervals = image_backing_intervals(e, &count);
    if (!intervals || count != 1 || !intervals->mapping || !rc_range_valid(intervals->range) ||
        intervals->address != e->pub.addr || intervals->range.size != e->t.L.size) return 0;
    if (e->image_private_mapping_count) {
        if (!image_alias_guest_mapping_current(e->pub.addr, e->t.L.size, intervals, count)) return 0;
    } else if (!e->image_host_backing || !mem_backing_current(e->image_host_backing)) {
        return 0;
    }
    *mapping = *intervals;
    return 1;
}

VkTextureSampleGeometryResult vk_texture_sample_geometry_report_locked(int logical, VkTextureSample *out,
    VkTextureSampleGeometry *geometry) {
    *out = (VkTextureSample){.native_slot = -1};
    *geometry = (VkTextureSampleGeometry){0};
    const VkTextureRegistrationScope *scope = vk_exec_texture_registration_scope();
    const RcRegistryPosition read = vk_exec_resource_position();
    const uint64_t pool = vk_exec_texture_pool();
    const uint64_t publication = vk_texture_registration_scope_publication(scope);
    if (!rc_registry_position_valid(read) || (read.ordinal & 1) || vk_sync_stopping() ||
        vk_device_is_lost() || vk_exec_recording_failed()) return VK_TEXTURE_SAMPLE_GEOMETRY_ORDER;
    if (!scope || !pool || !publication) return VK_TEXTURE_SAMPLE_GEOMETRY_REGISTRATION;
    const TextureRegistration *record;
    int native;
    if (texture_registration_resolve(logical, &record, &native) != VK_TEXTURE_REGISTRATION_CURRENT ||
        native < 0 || native >= ntslots) return VK_TEXTURE_SAMPLE_GEOMETRY_REGISTRATION;
    const TexSlot *slot = &tslots[native];
    record = slot->registration;
    if (!slot->used || slot->finalized || slot->pool_owner != pool || slot->logical_id != logical ||
        !record || !record->handle.id || record->publication > publication) return VK_TEXTURE_SAMPLE_GEOMETRY_REGISTRATION;
    const tex_t *descriptor = &record->descriptor;
    const Tex *entry = texture_binding_entry(slot, native);
    if (!entry || !descriptor->mem || !descriptor->serial || !descriptor->L.size ||
        entry->t.serial != descriptor->serial || entry->t.L.size != descriptor->L.size ||
        !entry->alloc || entry->bound_to || entry->image_device_count || entry->released || entry->retiring ||
        entry->superseded || entry->overwritten || entry->pin_detached || entry->pending_write) return VK_TEXTURE_SAMPLE_GEOMETRY_PROVIDER;
    const VkTexImage *image = &entry->pub;
    const TexVkFormat *format = &entry->f;
    if (!image->image || image->gone || image->bound) return VK_TEXTURE_SAMPLE_GEOMETRY_PROVIDER;
    if (image->fb_learned || image->scale != 1 ||
        image->skip || image->block_views || !(image->usage & VK_IMAGE_USAGE_SAMPLED_BIT) ||
        descriptor->d.target != NVN_TEXTURE_TARGET_2D || descriptor->d.samples > 1 ||
        image->type != VK_IMAGE_TYPE_2D || image->view_type != VK_IMAGE_VIEW_TYPE_2D ||
        image->samples != 1 || image->depth != 1 || image->layers != 1 || descriptor->L.layers != 1 ||
        !image->levels || image->levels > 32 || image->levels != (uint32_t)descriptor->d.levels ||
        !image->width || !image->height || image->width != (uint32_t)descriptor->d.width ||
        image->height != (uint32_t)descriptor->d.height || image->addr != (uintptr_t)descriptor->mem ||
        image->format != format->vk || format->vk != format->ideal || format->stencil ||
        format->expand_rgb || format->astc_bw || format->astc_bc ||
        (format->depth ? (descriptor->d.format != NVN_FORMAT_DEPTH32F || image->format != VK_FORMAT_D32_SFLOAT ||
                          image->aspect != VK_IMAGE_ASPECT_DEPTH_BIT) : image->aspect != VK_IMAGE_ASPECT_COLOR_BIT))
        return VK_TEXTURE_SAMPLE_GEOMETRY_SHAPE;
    TexKey key;
    make_key(descriptor, &key);
    if (memcmp(&entry->key, &key, sizeof key)) return VK_TEXTURE_SAMPLE_GEOMETRY_PROVIDER;
    view_t view = slot->cview;
    int has_view = slot->chas_view;
    if (texture_registration_source(slot)) slot_result_view(slot, entry, &view, &has_view);
    VkImageSubresourceRange planes, registered;
    RcInterval mapping;
    if (!sample_geometry_view(descriptor, image, &record->view, record->has_view, &registered) ||
        !sample_geometry_view(descriptor, image, &view, has_view, &planes) ||
        planes.baseMipLevel != registered.baseMipLevel || planes.levelCount != registered.levelCount)
        return VK_TEXTURE_SAMPLE_GEOMETRY_VIEW;
    if (!sample_geometry_mapping(entry, &mapping)) return VK_TEXTURE_SAMPLE_GEOMETRY_MAPPING;
    const VkTextureSampleGeometryResult layout = sample_general_current(entry, read);
    if (layout != VK_TEXTURE_SAMPLE_GEOMETRY_READY) return layout;
    *out = (VkTextureSample){.image = image, .view = view, .has_view = has_view,
        .registration = record->handle.id, .native_slot = native};
    *geometry = (VkTextureSampleGeometry){.scope = scope, .read = read, .pool = pool, .publication = publication,
        .registration = record->handle.id, .material = entry->t.serial, .layout_revision = entry->sample_general_revision,
        .image = image->image, .allocation = entry->alloc, .mapping = mapping, .planes = planes,
        .extent = {umax(image->width >> planes.baseMipLevel, 1), umax(image->height >> planes.baseMipLevel, 1)},
        .format = image->format, .native_slot = native};
    return VK_TEXTURE_SAMPLE_GEOMETRY_READY;
}

static VkTextureSampleGeometryResult sample_registered_geometry_mapping(const tex_t *descriptor, RcInterval *mapping) {
    const uint64_t address = (uintptr_t)descriptor->mem, bytes = descriptor->L.size;
    RcInterval *device = NULL;
    MemBackingCapture *host = NULL;
    const RcInterval *intervals;
    uint32_t count;
    if (nvn_gpu_only(address)) {
        VkMemSpan span;
        if (!vk_mem_lookup(address, bytes, &span) || span.cls != VK_MCLS_DEVICE)
            return VK_TEXTURE_SAMPLE_GEOMETRY_MAPPING;
        count = vk_mem_device_intervals(&span, address, bytes, &device);
        intervals = device;
    } else {
        const uint64_t mapping_serial = mem_mapping_serial(), protection = mem_protection_serial();
        MemBackingCapturePlan plan;
        const RcBackingResult result = mem_backing_capture_plan(address, bytes, &plan);
        if (result == RC_BACKING_ABSENT && mem_mapping_range_unchanged(address, bytes, mapping_serial) &&
            mem_protection_range_unchanged(address, bytes, protection)) return VK_TEXTURE_SAMPLE_GEOMETRY_UNBACKED;
        if (result != RC_BACKING_OK || plan.count != 1 ||
            mem_backing_capture_bounded(&plan, &host) != RC_BACKING_OK) return VK_TEXTURE_SAMPLE_GEOMETRY_MAPPING;
        intervals = mem_backing_intervals(host, &count);
    }
    const int exact = count == 1 && intervals && intervals->address == address && intervals->mapping &&
        intervals->range.size == bytes && rc_range_valid(intervals->range) && (!host || mem_backing_current(host));
    if (exact) *mapping = *intervals;
    free(device);
    mem_backing_release(&host);
    return exact ? VK_TEXTURE_SAMPLE_GEOMETRY_READY : VK_TEXTURE_SAMPLE_GEOMETRY_MAPPING;
}

static int sample_geometry_exact_format(const nvn_texdesc *descriptor, const TexVkFormat *format) {
    return format->vk == format->ideal && !format->expand_rgb && !format->astc_bw && !format->astc_bc &&
        !format->stencil && vk_format_shader_numeric_type(format->vk) == GFX_TYPE_FLOAT &&
        (!format->depth || (descriptor->format == NVN_FORMAT_DEPTH32F && format->vk == VK_FORMAT_D32_SFLOAT));
}

static int sample_geometry_effective_equal(const VkTexImage *a, const VkImageSubresourceRange *a_view,
    const VkTexImage *b, const VkImageSubresourceRange *b_view) {
    return a->format == b->format && a->aspect == b->aspect && a->type == b->type &&
        a->view_type == b->view_type && a->samples == b->samples && a->layers == b->layers && a->depth == b->depth &&
        !memcmp(a_view, b_view, sizeof *a_view) &&
        umax(a->width >> a_view->baseMipLevel, 1) == umax(b->width >> b_view->baseMipLevel, 1) &&
        umax(a->height >> a_view->baseMipLevel, 1) == umax(b->height >> b_view->baseMipLevel, 1);
}

static int sample_geometry_native_shape(const VkTexImage *image, const nvn_texdesc *descriptor,
    const TexVkFormat *format) {
    return image->image && !image->gone && !image->skip && !image->block_views &&
        (image->usage & VK_IMAGE_USAGE_SAMPLED_BIT) && image->type == VK_IMAGE_TYPE_2D &&
        image->view_type == VK_IMAGE_VIEW_TYPE_2D && image->depth == 1 && image->layers == 1 &&
        image->samples == 1 && image->width && image->height && image->levels && image->levels <= 32 &&
        image->format == format->vk && image->aspect == aspect_of(format) &&
        sample_geometry_exact_format(descriptor, format);
}

static int sample_association_view_locked(const TexSlot *slot, const Tex *entry, int cached,
    VkImageSubresourceRange *planes) {
    const VkTexImage *image = &entry->pub;
    if (entry->released || entry->retiring || entry->superseded || entry->overwritten || entry->pin_detached ||
        entry->pending_write || !sample_geometry_native_shape(image, &entry->t.d, &entry->f)) return 0;
    view_t view = slot->cview;
    int has_view = slot->chas_view;
    if (!cached || texture_registration_source(slot)) slot_result_view(slot, entry, &view, &has_view);
    return sample_geometry_view(&entry->t, image, &view, has_view, planes);
}

static int sample_association_agrees(const TexSlot *slot, const Tex *entry, int cached,
    const VkTexImage *shape, const VkImageSubresourceRange *planes) {
    if (!entry) return 1;
    VkImageSubresourceRange view;
    return sample_association_view_locked(slot, entry, cached, &view) &&
        sample_geometry_effective_equal(shape, planes, &entry->pub, &view);
}

static int sample_registered_geometry_candidates(const TexSlot *slot, int native, const tex_t *descriptor,
    const VkTexImage *shape, const VkImageSubresourceRange *planes, int allow_agreement) {
    const Tex *cached = texture_binding_entry(slot, native);
    TexKey key;
    make_key(descriptor, &key);
    const Tex *own = nvn_hm_get(&by_key, &key);
    if ((cached && (!allow_agreement || !sample_association_agrees(slot, cached, 1, shape, planes))) ||
        (own && own != cached && (!allow_agreement || !sample_association_agrees(slot, own, 0, shape, planes)))) return 0;
    const int cpu = tex_mirrored(descriptor);
    for (const Tex *peer = nvn_hm_get(&by_addr, &key.addr); peer; peer = peer->next_at) {
        if (peer == cached || peer == own || peer->released || peer->key.d.target != key.d.target) continue;
        const int gpu_possible = peer->pub.gpu_owned && (!peer->pub.mirrored || peer->gpu_dirty);
        if ((same_but_swizzle(&peer->key, &key) || ((!cpu || gpu_possible) && follow_size_matches(peer, &key))) &&
            (!allow_agreement || !sample_association_agrees(slot, peer, 0, shape, planes))) return 0;
    }
    return 1;
}

static int sample_association_mapping(const Tex *entry, const RcInterval *registered, RcInterval *mapping) {
    if (entry->bound_to) {
        if (entry->image_device_count != 1 || !entry->image_device_intervals ||
            !vk_mem_image_alias_current(entry->pub.image, entry->pub.addr, entry->image_device_size, entry->bound_to,
                                        entry->image_device_intervals, entry->image_device_count) ||
            sample_registered_geometry_mapping(&entry->t, mapping) != VK_TEXTURE_SAMPLE_GEOMETRY_READY)
            return 0;
        const RcInterval *owned = entry->image_device_intervals;
        if (owned->address != mapping->address || owned->mapping != mapping->mapping ||
            owned->range.backing != mapping->range.backing || owned->range.offset != mapping->range.offset ||
            owned->range.size < mapping->range.size) return 0;
    } else if (!entry->alloc || !sample_geometry_mapping(entry, mapping)) {
        return 0;
    }
    return mapping->address == registered->address && mapping->mapping == registered->mapping &&
        mapping->range.backing == registered->range.backing && mapping->range.offset == registered->range.offset;
}

static VkTextureSampleGeometryResult sample_registered_geometry_locked(int logical, const VkTextureSample *selected,
    int allow_agreement, VkTextureSample *out, VkTextureSampleGeometry *geometry) {
    *out = (VkTextureSample){.native_slot = -1};
    *geometry = (VkTextureSampleGeometry){0};
    const VkTextureRegistrationScope *scope = vk_exec_texture_registration_scope();
    const RcRegistryPosition read = vk_exec_resource_position();
    const uint64_t pool = vk_exec_texture_pool();
    const uint64_t publication = vk_texture_registration_scope_publication(scope);
    if (!rc_registry_position_valid(read) || (read.ordinal & 1) || vk_sync_stopping() || vk_device_is_lost() ||
        vk_exec_recording_failed() || !rc_registry_position_open(rc_registry_runtime(), read))
        return VK_TEXTURE_SAMPLE_GEOMETRY_ORDER;
    if (!scope || !pool || !publication) return VK_TEXTURE_SAMPLE_GEOMETRY_REGISTRATION;
    const TextureRegistration *record;
    int native;
    const int registration_status = texture_registration_resolve(logical, &record, &native);
    if (registration_status == VK_TEXTURE_REGISTRATION_GONE) return VK_TEXTURE_SAMPLE_GEOMETRY_GONE;
    if (registration_status != VK_TEXTURE_REGISTRATION_CURRENT || native < 0 || native >= ntslots)
        return VK_TEXTURE_SAMPLE_GEOMETRY_REGISTRATION;
    const TexSlot *slot = &tslots[native];
    record = slot->registration;
    if (!slot->used || slot->finalized || slot->pool_owner != pool || slot->logical_id != logical ||
        !record || !record->handle.id || record->publication > publication) return VK_TEXTURE_SAMPLE_GEOMETRY_REGISTRATION;
    const tex_t *descriptor = &record->descriptor;
    const nvn_texdesc *d = &descriptor->d;
    if (!descriptor->mem || !descriptor->serial || !descriptor->L.size || d->target != NVN_TEXTURE_TARGET_2D ||
        d->width <= 0 || d->height <= 0 || d->depth != 1 || d->levels <= 0 || d->samples > 1 ||
        descriptor->L.layers != 1) return VK_TEXTURE_SAMPLE_GEOMETRY_SHAPE;
    VkTexImage shape;
    VkImageSubresourceRange planes;
    const Tex *entry = NULL;
    if (selected) {
        entry = texture_binding_entry(slot, native);
        if (!entry || !selected->image || selected->image->image != entry->pub.image || selected->historical ||
            selected->registration != record->handle.id || selected->native_slot != native ||
            !vk_texture_binding_receipt_locked(native, entry->pub.image, NULL)) return VK_TEXTURE_SAMPLE_GEOMETRY_PROVIDER;
        VkImageSubresourceRange supplied, registered;
        if (!sample_association_view_locked(slot, entry, 1, &planes) ||
            !sample_geometry_view(&entry->t, selected->image, &selected->view, selected->has_view, &supplied) ||
            !sample_geometry_view(&entry->t, &entry->pub, &record->view, record->has_view, &registered) ||
            !sample_geometry_effective_equal(&entry->pub, &planes, selected->image, &supplied) ||
            memcmp(&planes, &registered, sizeof planes)) return VK_TEXTURE_SAMPLE_GEOMETRY_VIEW;
        shape = entry->pub;
    } else {
        const uint32_t max_levels = 32u - (uint32_t)__builtin_clz(umax(d->width, d->height));
        int block_width, block_height;
        TexVkFormat format;
        if ((uint32_t)d->levels > max_levels || nvn_fmt_bpb(d->format, &block_width, &block_height) <= 0 ||
            block_width != 1 || block_height != 1 || !tex_vk_format(d->format, &format) ||
            !sample_geometry_exact_format(d, &format) || shader_metadata_cold(descriptor, &shape) != 1)
            return VK_TEXTURE_SAMPLE_GEOMETRY_SHAPE;
        shape.aspect = aspect_of(&format);
        if (!sample_geometry_view(descriptor, &shape, &record->view, record->has_view, &planes))
            return VK_TEXTURE_SAMPLE_GEOMETRY_VIEW;
        if (!sample_registered_geometry_candidates(slot, native, descriptor, &shape, &planes, allow_agreement))
            return VK_TEXTURE_SAMPLE_GEOMETRY_ALTERNATE;
    }
    RcInterval mapping;
    const VkTextureSampleGeometryResult mapped = sample_registered_geometry_mapping(descriptor, &mapping);
    if (mapped != VK_TEXTURE_SAMPLE_GEOMETRY_READY) return mapped;
    if (entry) {
        RcInterval actual;
        if (!sample_association_mapping(entry, &mapping, &actual)) return VK_TEXTURE_SAMPLE_GEOMETRY_MAPPING;
        mapping = actual;
    }
    *out = (VkTextureSample){.image = entry ? &entry->pub : NULL,
        .registration = record->handle.id, .native_slot = native, .has_view = 1,
        .view = {.set_levels = 1, .base_level = planes.baseMipLevel, .nlevels = planes.levelCount,
                 .set_layers = 1, .min_layer = 0, .nlayers = 1}};
    *geometry = (VkTextureSampleGeometry){.scope = scope, .read = read, .pool = pool, .publication = publication,
        .registration = record->handle.id, .material = entry ? entry->t.serial : descriptor->serial,
        .image = shape.image, .allocation = entry ? (entry->bound_to ? entry->bound_to : entry->alloc) : NULL,
        .mapping = mapping, .planes = planes,
        .extent = {umax(shape.width >> planes.baseMipLevel, 1), umax(shape.height >> planes.baseMipLevel, 1)},
        .format = shape.format, .native_slot = native, .registration_only = !allow_agreement, .association_only = allow_agreement};
    return VK_TEXTURE_SAMPLE_GEOMETRY_READY;
}

VkTextureSampleGeometryResult vk_texture_sample_registered_geometry_locked(int logical, VkTextureSample *out,
    VkTextureSampleGeometry *geometry) {
    return sample_registered_geometry_locked(logical, NULL, 0, out, geometry);
}

VkTextureSampleGeometryResult vk_texture_sample_associated_geometry_locked(int logical, const VkTextureSample *selected,
    VkTextureSample *out, VkTextureSampleGeometry *geometry) {
    return sample_registered_geometry_locked(logical, selected, 1, out, geometry);
}

VkTextureSampleGeometryResult vk_texture_sample_historical_geometry_locked(int logical, VkTextureSample *out,
    VkTextureSampleGeometry *geometry) {
    *out = (VkTextureSample){.native_slot = -1};
    *geometry = (VkTextureSampleGeometry){0};
    const VkTextureRegistrationScope *scope = vk_exec_texture_registration_scope();
    const RcRegistryPosition read = vk_exec_resource_position();
    const uint64_t pool = vk_exec_texture_pool();
    const uint64_t publication = vk_texture_registration_scope_publication(scope);
    if (!rc_registry_position_valid(read) || (read.ordinal & 1) || vk_sync_stopping() || vk_device_is_lost() ||
        vk_exec_recording_failed() || !rc_registry_position_open(rc_registry_runtime(), read))
        return VK_TEXTURE_SAMPLE_GEOMETRY_ORDER;
    if (!scope || !scope->horizon.id || !pool || !publication) return VK_TEXTURE_SAMPLE_GEOMETRY_REGISTRATION;
    const TextureRegistration *record;
    const int status = texture_registration_resolve(logical, &record, NULL);
    if (status == VK_TEXTURE_REGISTRATION_GONE) return VK_TEXTURE_SAMPLE_GEOMETRY_GONE;
    if (status != VK_TEXTURE_REGISTRATION_EXACT || !record || !record->handle.id || record->publication > publication)
        return VK_TEXTURE_SAMPLE_GEOMETRY_REGISTRATION;
    const RcRegistryCapture *held = &record->retained_record;
    if (!held->id || held->record.handle.id != record->handle.id || held->record.handle.index != record->handle.index ||
        held->record.interpretation != (uintptr_t)record || !record->exact_instance)
        return VK_TEXTURE_SAMPLE_GEOMETRY_GONE;
    const tex_t *descriptor = &record->descriptor;
    const VkTexImage *shape = &record->exact;
    TexVkFormat format;
    if (descriptor->d.target != NVN_TEXTURE_TARGET_2D || !tex_vk_format(descriptor->d.format, &format) ||
        !sample_geometry_native_shape(shape, &descriptor->d, &format)) return VK_TEXTURE_SAMPLE_GEOMETRY_SHAPE;
    VkImageSubresourceRange planes;
    if (!sample_geometry_view(descriptor, shape, &record->exact_view, record->has_exact_view, &planes))
        return VK_TEXTURE_SAMPLE_GEOMETRY_VIEW;
    *out = (VkTextureSample){.registration = record->handle.id, .native_slot = -1, .historical = VK_TEXTURE_REGISTRATION_EXACT,
        .has_view = 1, .view = {.set_levels = 1, .base_level = planes.baseMipLevel, .nlevels = planes.levelCount,
                               .set_layers = 1, .min_layer = 0, .nlayers = 1}};
    *geometry = (VkTextureSampleGeometry){.scope = scope, .read = read, .history_scope = scope->horizon,
        .history_capture = held->id, .pool = pool, .publication = publication, .registration = record->handle.id,
        .material = record->exact_instance, .planes = planes,
        .extent = {umax(shape->width >> planes.baseMipLevel, 1), umax(shape->height >> planes.baseMipLevel, 1)},
        .format = shape->format, .native_slot = -1};
    return VK_TEXTURE_SAMPLE_GEOMETRY_READY;
}

int vk_texture_sample_geometry_locked(int logical, VkTextureSample *out, VkTextureSampleGeometry *geometry) {
    return vk_texture_sample_geometry_report_locked(logical, out, geometry) == VK_TEXTURE_SAMPLE_GEOMETRY_READY;
}

const char *vk_texture_sample_geometry_status_name(VkTextureSampleGeometryResult result) {
    switch (result) {
    case VK_TEXTURE_SAMPLE_GEOMETRY_READY: return "ready";
    case VK_TEXTURE_SAMPLE_GEOMETRY_ORDER: return "read-order";
    case VK_TEXTURE_SAMPLE_GEOMETRY_REGISTRATION: return "registration";
    case VK_TEXTURE_SAMPLE_GEOMETRY_PROVIDER: return "provider";
    case VK_TEXTURE_SAMPLE_GEOMETRY_SHAPE: return "shape";
    case VK_TEXTURE_SAMPLE_GEOMETRY_VIEW: return "view";
    case VK_TEXTURE_SAMPLE_GEOMETRY_MAPPING: return "mapping";
    case VK_TEXTURE_SAMPLE_GEOMETRY_LAYOUT_UNOBSERVED: return "layout-init-unobserved";
    case VK_TEXTURE_SAMPLE_GEOMETRY_LAYOUT_UNORDERED: return "layout-init-unordered";
    case VK_TEXTURE_SAMPLE_GEOMETRY_GONE: return "registration-gone";
    case VK_TEXTURE_SAMPLE_GEOMETRY_UNBACKED: return "registered-storage-hole";
    case VK_TEXTURE_SAMPLE_GEOMETRY_ALTERNATE: return "registered-alternate-image";
    }
    return "unknown";
}

int vk_texture_sample_geometry_current_locked(int logical, const VkTextureSample *captured, const VkTexImage *exact,
    const VkTextureSampleGeometry *geometry, const RcInterval **ranges, uint32_t *count) {
    if (ranges) *ranges = NULL;
    if (count) *count = 0;
    if (!captured || !exact || !geometry || geometry->registration_only || geometry->association_only ||
        geometry->history_capture || !geometry->image ||
        geometry->scope != vk_exec_texture_registration_scope() || geometry->pool != vk_exec_texture_pool() ||
        rc_registry_position_compare(geometry->read, vk_exec_resource_position())) return 0;
    VkTextureSample sample;
    VkTextureSampleGeometry current;
    if (!vk_texture_sample_geometry_locked(logical, &sample, &current) ||
        current.publication != geometry->publication || current.registration != geometry->registration ||
        current.material != geometry->material || current.layout_revision != geometry->layout_revision ||
        current.image != geometry->image || current.allocation != geometry->allocation || current.format != geometry->format ||
        current.native_slot != geometry->native_slot || current.mapping.address != geometry->mapping.address ||
        current.mapping.mapping != geometry->mapping.mapping ||
        !rc_range_equal(current.mapping.range, geometry->mapping.range) ||
        memcmp(&current.planes, &geometry->planes, sizeof current.planes) ||
        current.extent.width != geometry->extent.width || current.extent.height != geometry->extent.height ||
        sample.registration != captured->registration || sample.native_slot != captured->native_slot ||
        sample.has_view != captured->has_view || (sample.has_view && memcmp(&sample.view, &captured->view, sizeof sample.view)) ||
        sample.image->image != exact->image || sample.image->format != exact->format ||
        sample.image->width != exact->width || sample.image->height != exact->height ||
        sample.image->levels != exact->levels || sample.image->layers != exact->layers ||
        sample.image->type != exact->type || sample.image->view_type != exact->view_type || sample.image->aspect != exact->aspect ||
        sample.image->samples != exact->samples || sample.image->depth != exact->depth) return 0;
    if (ranges) *ranges = &geometry->mapping;
    if (count) *count = 1;
    return 1;
}

struct VkTextureQueryImage {
    VkTextureSample original;
    VkTextureSampleGeometry geometry;
    VkTexImage source;
    VkDevice device;
    VmaAllocator allocator;
    VmaAllocation allocation;
    VkImage image;
    VkImageView view;
    VkCommandBuffer cb;
    RcBudgetTicket metadata;
    uint32_t refs;
    int logical;
};

static void query_image_drop(void *opaque) {
    VkTextureQueryImage *query = opaque;
    if (__atomic_sub_fetch(&query->refs, 1, __ATOMIC_ACQ_REL)) return;
    vkDestroyImageView(query->device, query->view, NULL);
    resource_core_vma_destroy_image(query->allocator, query->image, query->allocation);
    RcBudgetTicket metadata = query->metadata;
    vk_replay_metadata_free(query, &metadata);
}

static void query_image_cancel(void *opaque, int may_have_executed) {
    (void)may_have_executed; // The completion queue disposes handed work only after native retirement or drain.
    query_image_drop(opaque);
}

static int query_image_private_memory(VmaAllocator allocator, VmaAllocation allocation, VmaAllocation source) {
    if (!allocation || allocation == source) return 0;
    VmaAllocationInfo2 placed;
    vmaGetAllocationInfo2(allocator, allocation, &placed);
    const VmaAllocationInfo *owned = &placed.allocationInfo;
    // The whole native block belongs to this image. The allocation is never exported, shared or rebound.
    if (!placed.dedicatedMemory || !owned->deviceMemory || !owned->size || owned->offset ||
        owned->size != placed.blockSize) return 0;
    if (!source) return 1;
    VmaAllocationInfo peer;
    vmaGetAllocationInfo(allocator, source, &peer);
    return peer.deviceMemory && peer.deviceMemory != owned->deviceMemory && peer.size && peer.offset <= UINT64_MAX - peer.size;
}

static int query_image_geometry_current_locked(int logical, const VkTextureSample *original,
    const VkTextureSampleGeometry *geometry) {
    if (!original || !geometry || !rc_registry_position_open(rc_registry_runtime(), geometry->read)) return 0;
    const int history = geometry->history_capture != 0;
    if (!geometry->registration_only && !geometry->association_only && !history)
        return vk_texture_sample_geometry_current_locked(logical, original, original->image, geometry, NULL, NULL);
    const int native_association = geometry->image != VK_NULL_HANDLE;
    if ((geometry->registration_only && (geometry->association_only || native_association)) ||
        (history && (geometry->registration_only || geometry->association_only || native_association)) ||
        native_association != (original->image != NULL) || native_association != (geometry->allocation != NULL) ||
        original->historical != (history ? VK_TEXTURE_REGISTRATION_EXACT : VK_TEXTURE_REGISTRATION_CURRENT) ||
        original->canonical || original->projected || geometry->layout_revision) return 0;
    VkTextureSample sample;
    VkTextureSampleGeometry current;
    VkTextureSampleGeometryResult result;
    if (history) {
        result = vk_texture_sample_historical_geometry_locked(logical, &sample, &current);
    } else if (geometry->association_only) {
        result = vk_texture_sample_associated_geometry_locked(logical, native_association ? original : NULL, &sample, &current);
    } else {
        result = vk_texture_sample_registered_geometry_locked(logical, &sample, &current);
    }
    return result == VK_TEXTURE_SAMPLE_GEOMETRY_READY &&
        current.scope == geometry->scope && !rc_registry_position_compare(current.read, geometry->read) &&
        current.pool == geometry->pool && current.publication == geometry->publication &&
        current.registration == geometry->registration && current.material == geometry->material &&
        current.history_scope.id == geometry->history_scope.id && current.history_scope.index == geometry->history_scope.index &&
        current.history_capture == geometry->history_capture &&
        current.native_slot == geometry->native_slot && current.format == geometry->format &&
        current.image == geometry->image && current.allocation == geometry->allocation &&
        current.mapping.address == geometry->mapping.address && current.mapping.mapping == geometry->mapping.mapping &&
        rc_range_equal(current.mapping.range, geometry->mapping.range) &&
        !memcmp(&current.planes, &geometry->planes, sizeof current.planes) &&
        current.extent.width == geometry->extent.width && current.extent.height == geometry->extent.height &&
        sample.registration == original->registration && sample.native_slot == original->native_slot &&
        sample.has_view == original->has_view && !memcmp(&sample.view, &original->view, sizeof sample.view);
}

VkResult vk_texture_query_image_create_locked(int logical, const VkTextureSample *original,
    const VkTextureSampleGeometry *geometry, VkTextureQueryImage **out) {
    VkCtx *ctx = vk_ctx();
    if (!out || *out || !ctx || !query_image_geometry_current_locked(logical, original, geometry))
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkTexImage *source = original->image;
    if (vk_format_shader_numeric_type(geometry->format) != GFX_TYPE_FLOAT ||
        !(features_of(geometry->format) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    const VkImageCreateInfo image = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = geometry->format,
        .extent = {geometry->extent.width, geometry->extent.height, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkImageFormatProperties limits;
    VkResult result = vkGetPhysicalDeviceImageFormatProperties(ctx->phys, image.format, image.imageType,
        image.tiling, image.usage, image.flags, &limits);
    if (result != VK_SUCCESS) return result;
    if (!(limits.sampleCounts & image.samples) || !limits.maxMipLevels || !limits.maxArrayLayers ||
        limits.maxExtent.width < image.extent.width || limits.maxExtent.height < image.extent.height ||
        !limits.maxExtent.depth) return VK_ERROR_FORMAT_NOT_SUPPORTED;

    RcBudgetTicket metadata = {0};
    const RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .host_bytes = sizeof(VkTextureQueryImage),
        .host_ticket = &metadata};
    const VmaAllocationCreateInfo placement = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT};
    VkImage native = VK_NULL_HANDLE;
    VmaAllocation allocation = NULL;
    result = resource_core_vma_create_image(&request, ctx->vma, &image, &placement, &native, &allocation, NULL, NULL);
    if (result != VK_SUCCESS) {
        vk_device_lost_check(result, "allocating a private query image");
        return result;
    }
    VkImageView view = VK_NULL_HANDLE;
    VkTextureQueryImage *query = NULL;
    if (native == geometry->image || !query_image_private_memory(ctx->vma, allocation, geometry->allocation)) {
        result = VK_ERROR_FEATURE_NOT_PRESENT;
    } else {
        const VkImageViewCreateInfo create = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = native, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = image.format,
            .subresourceRange = {geometry->planes.aspectMask, 0, 1, 0, 1}};
        result = vkCreateImageView(ctx->device, &create, NULL, &view);
        if (result == VK_SUCCESS && !(query = malloc(sizeof *query))) result = VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    if (result != VK_SUCCESS) {
        if (view) vkDestroyImageView(ctx->device, view, NULL);
        resource_core_vma_destroy_image(ctx->vma, native, allocation);
        if (resource_core_budget_cancel(&metadata) != RC_ADMISSION_OK)
            rt_fatal("vk: private query image metadata cancellation failed");
        vk_device_lost_check(result, "creating a private query image view");
        return result;
    }
    const RcAdmissionVector cost = {.amount = {[RC_BUDGET_RAM] = sizeof *query, [RC_BUDGET_COMMIT] = sizeof *query}};
    if (!rc_admission_accounted(resource_core_budget_materialize(&metadata, &cost)))
        rt_fatal("vk: private query image metadata settlement failed");
    *query = (VkTextureQueryImage){.original = *original, .geometry = *geometry,
        .device = ctx->device, .allocator = ctx->vma, .allocation = allocation, .image = native, .view = view,
        .metadata = metadata, .refs = 1, .logical = logical};
    if (source) {
        query->source = *source;
        query->original.image = &query->source;
    }
    *out = query;
    return VK_SUCCESS;
}

int vk_texture_query_image_current_locked(const VkTextureQueryImage *query) {
    return query && query_image_geometry_current_locked(query->logical, &query->original, &query->geometry);
}

static int query_image_recorder_current(const VkExec *ex, const VkTextureQueryImage *query) {
    return query && ex && ex->cb && ex->fence == query->geometry.read.scene &&
        vk_exec_recording_fence() == ex->fence && !vk_sync_stopping() && !vk_device_is_lost() &&
        !vk_exec_recording_failed() && !rc_registry_position_compare(vk_exec_resource_position(), query->geometry.read);
}

VkImageView vk_texture_query_image_view(const VkExec *ex, const VkTextureQueryImage *query, VkImage *native_image) {
    if (native_image) *native_image = VK_NULL_HANDLE;
    if (!query_image_recorder_current(ex, query) || query->cb != ex->cb) return VK_NULL_HANDLE;
    if (native_image) *native_image = query->image;
    return query->view;
}

int vk_texture_query_image_record_locked(VkExec *ex, VkTextureQueryImage *query) {
    if (!query_image_recorder_current(ex, query) || ex->in_pass || !vk_texture_query_image_current_locked(query)) return 0;
    if (query->cb) return query->cb == ex->cb;

    const VkImageMemoryBarrier2 transition = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_NONE, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = query->image,
        .subresourceRange = {query->geometry.planes.aspectMask, 0, 1, 0, 1}};
    const VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &transition};
    __atomic_add_fetch(&query->refs, 1, __ATOMIC_RELAXED);
    vk_completion_add_owned(ex->fence, query_image_drop, query_image_cancel, query);
    vkCmdPipelineBarrier2(ex->cb, &dependency);
    query->cb = ex->cb;
    return 1;
}

void vk_texture_query_image_release(VkTextureQueryImage **owned) {
    if (!owned || !*owned) return;
    VkTextureQueryImage *query = *owned;
    *owned = NULL;
    query_image_drop(query);
}

int vk_texture_binding_receipt_locked(int id, VkImage expected, RcRegistryPosition *next_write) {
    binding_path.calls++;
    if (next_write) *next_write = (RcRegistryPosition){0};
    if (id < 0 || id >= ntslots || !tslots[id].used) {
        if (expected == VK_NULL_HANDLE) { binding_path.absent++; return 1; }
        binding_path.invalid_slot++; return 0;
    }
    const TexSlot *s = &tslots[id];
    // A retained raw image is insufficient identity: aliases may share it while their current sources differ.
    Tex *e = texture_binding_entry(s, id);
    if (!e) { binding_path.stale_slot++; return 0; }
    if (expected && expected != e->pub.image && !e->pub.gone) {
        RcRegistryPosition position = vk_exec_resource_position();
        for (const TextureFlat3D *copy = e->flat3d; copy; copy = copy->next) {
            if (copy->image.image != expected || !flat3d_current(e, copy, position, 0)) continue;
            view_t view = s->cview;
            int has_view = s->chas_view;
            if (texture_registration_source(s)) slot_result_view(s, e, &view, &has_view);
            uint32_t layer = has_view && view.set_layers ? view.min_layer : 0;
            if (copy->layer != layer) continue;
            int ordered = e->pub.gpu_owned || e->content_revision || e->material_writable || !from_storage(e);
            if (ordered && position.ordinal == UINT64_MAX) { binding_path.not_ready++; return 0; }
            RcRegistryPosition edge = {0};
            // The underlying source receipt records this query's single outcome.
            binding_path.calls--;
            int proof = vk_texture_binding_receipt_locked(id, e->pub.image, &edge);
            if (!proof) return 0;
            if (ordered) {
                RcRegistryPosition operation_end = {position.scene, position.ordinal + 1};
                if (!edge.scene || rc_registry_position_compare(operation_end, edge) < 0) edge = operation_end;
            }
            if (next_write) *next_write = edge;
            return VK_TEXTURE_BINDING_SOURCE | (proof & VK_TEXTURE_BINDING_LEGACY);
        }
    }
    if (!expected || e->pub.image != expected || e->pub.gone) { binding_path.image_mismatch++; return 0; }
    if (s->finalized && e->released) { // Exact captured contents do not require a current guest source.
        binding_path.finalized++; return 1;
    }
    if (e->retiring || e->up_retry || !preserve_pool_contents_current(e)) {
        binding_path.not_ready++;
        return 0;
    }
    int direct = !from_storage(e) || e->pub.gpu_owned;
    // slot_resolve may retain a released GPU-only slot's own image. The current bucket generation proves this
    // association was selected after release; a CPU slot still requires its finalized exact-content path above.
    if (e->released && (tex_mirrored(&s->t) || e->superseded || !direct)) {
        binding_path.not_ready++; return 0;
    }
    // Direct/bound and GPU-authored images have no guest-to-image upload to certify. Their contents follow the
    // existing GPU command/barrier path; requiring a CPU-source receipt here would retry a nonexistent operation.
    if (direct) { binding_path.direct_gpu++; return 1; }
    if (!e->uploaded) { binding_path.not_ready++; return 0; }
    if (source_binding_ordered(e)) return source_binding_receipt(e, next_write);
    if (e->source_canonical) return 0;
    if (source_binding_compat_receipt(e, next_write)) { binding_path.compatibility++; return VK_TEXTURE_BINDING_SOURCE; }
    // Failed/unsupported interval preparation retains only its exact operation, never an unchecked epoch-wide hit.
    RcRegistryPosition now = vk_exec_resource_position();
    uint64_t authority = rc_registry_authority_epoch(rc_registry_runtime());
    if (e->checked != submit_epoch || !authority || e->checked_authority != authority ||
        !rc_registry_position_valid(now) || rc_registry_position_compare(now, e->compatibility_position)) {
        binding_path.compatibility_refused++; return 0;
    }
    if (next_write && rc_registry_position_valid(now))
        *next_write = (RcRegistryPosition){now.scene, now.ordinal + 1};
    binding_path.same_operation++;
    return VK_TEXTURE_BINDING_SOURCE | VK_TEXTURE_BINDING_LEGACY;
}
int vk_texture_binding_current_locked(int id, VkImage expected) {
    return vk_texture_binding_receipt_locked(id, expected, NULL) != 0;
}

static const TexSlot *texture_read_key_slot(VkTextureReadKey key) {
    if (!key.registration || key.native_slot < 0 || key.native_slot >= ntslots) return NULL;
    const TexSlot *slot = &tslots[key.native_slot];
    return slot->used && !slot->finalized && slot->pool_owner == vk_exec_texture_pool() && slot->registration &&
        slot->registration->handle.id == key.registration &&
        slot->registration->publication <= vk_texture_registration_publication() ? slot : NULL;
}

static Tex *image_alias_sample_entry_locked(const TexSlot *slot, int native);
static int image_alias_sample_entry_stale(const Tex *entry, const TextureRegistration *record);

static int texture_projected_single_plane_current(Tex *entry, const TextureRegistration *record,
    const view_t *view, int has_view, RcRegistryPosition read) {
    const tex_t *descriptor = &record->descriptor;
    const VkTexImage *image = &entry->pub;
    const int array = descriptor->d.target == NVN_TEXTURE_TARGET_2D_ARRAY;
    const view_t *registered = &record->view;
    if ((!array && descriptor->d.target != NVN_TEXTURE_TARGET_2D) ||
        image->view_type != (array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D) ||
        descriptor->d.samples > 1 || image->levels != (uint32_t)descriptor->d.levels ||
        image->layers != descriptor->L.layers || image->format != entry->f.vk ||
        !record->has_view || !has_view || !registered->set_levels || registered->nlevels != 1 ||
        !registered->set_layers || registered->nlayers != 1 || registered->set_dsmode ||
        (registered->set_format && registered->format != descriptor->d.format) ||
        (registered->set_target && registered->target != descriptor->d.target) ||
        !view->set_levels || view->nlevels != 1 || view->base_level != registered->base_level ||
        !view->set_layers || view->nlayers != 1 || view->min_layer != registered->min_layer ||
        view->set_dsmode || (view->set_format && view->format != descriptor->d.format) ||
        (view->set_target && view->target != descriptor->d.target)) return 0;
    const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, view->base_level, 1, view->min_layer, 1};
    uint32_t count;
    const RcInterval *demand = image_alias_plane_demand(entry, &range, &count);
    return demand && rc_registry_native_image_covers(rc_registry_runtime(), (uint64_t)(uintptr_t)image->image,
                                                     demand, count, read);
}

static const Tex *texture_projected_sample_report_locked(const TexSlot *slot, int native, VkImage expected,
    VkTextureSample *sample, RcRegistryPosition *next_read, const char **depth_gate) {
    const TextureRegistration *record = slot->registration;
    if (!record || slot->finalized) return NULL;
    const int report_depth = depth_gate && alias_depth_format(record->descriptor.d.format) != VK_FORMAT_UNDEFINED;
    if (report_depth) *depth_gate = "depth-material";
    Tex *entry = image_alias_sample_entry_locked(slot, native);
    if (!entry || (expected && entry->pub.image != expected) || !entry->pub.gpu_owned ||
        image_alias_sample_entry_stale(entry, record) || !(entry->pub.usage & VK_IMAGE_USAGE_SAMPLED_BIT)) return NULL;
    const tex_t *descriptor = &record->descriptor;
    const VkTexImage *image = &entry->pub;
    const int depth = image->aspect == VK_IMAGE_ASPECT_DEPTH_BIT;
    if (report_depth) *depth_gate = "depth-native-shape";
    if ((!depth && (image->aspect != VK_IMAGE_ASPECT_COLOR_BIT || !image_alias_source_current(entry))) ||
        image->type != VK_IMAGE_TYPE_2D || image->depth != 1 || image->samples != 1 || image->skip ||
        image->width != (uint32_t)descriptor->d.width || image->height != (uint32_t)descriptor->d.height) return NULL;
    TexKey receiver;
    make_key(descriptor, &receiver);
    if (!same_but_swizzle(&receiver, &entry->key) || entry->t.L.size != descriptor->L.size) return NULL;
    view_t view;
    int has_view;
    slot_result_view(slot, entry, &view, &has_view);
    const RcRegistryPosition read = vk_exec_resource_position();
    if (report_depth) *depth_gate = "depth-original-read";
    if (!rc_registry_position_valid(read) || read.ordinal == UINT64_MAX) return NULL;
    if (report_depth) *depth_gate = "depth-sampled-view";
    if (image->levels == 1 && image->layers == 1) {
        if (descriptor->d.target != NVN_TEXTURE_TARGET_2D || image->view_type != VK_IMAGE_VIEW_TYPE_2D ||
            (has_view && ((view.set_format && view.format != descriptor->d.format) ||
             (view.set_target && view.target != descriptor->d.target) ||
             (view.set_levels && (view.base_level || view.nlevels > 1)) ||
             (view.set_layers && (view.min_layer || view.nlayers > 1)) ||
             (view.set_dsmode && (!depth || view.dsmode != NVN_TEXTURE_DEPTH_STENCIL_MODE_DEPTH))))) return NULL;
        if (depth) {
            const VkFormat format = alias_depth_format(descriptor->d.format);
            const VkImageSubresourceRange plane = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
            if (format == VK_FORMAT_UNDEFINED || image->format != format || image->scale > 1 ||
                descriptor->d.levels != 1 || descriptor->L.layers != 1 || descriptor->d.samples > 1 ||
                (record->has_view && record->view.set_dsmode &&
                    record->view.dsmode != NVN_TEXTURE_DEPTH_STENCIL_MODE_DEPTH)) return NULL;
            if (!image_alias_load_current(entry, &plane, read)) {
                if (report_depth) *depth_gate = entry->bound_to ? "depth-bound-plane" :
                    image_alias_source_current(entry) ? "depth-private-plane" : "depth-native-placement";
                return NULL;
            }
        } else if (!entry->alias_full_count ||
                   !rc_registry_native_image_covers(rc_registry_runtime(), (uint64_t)(uintptr_t)image->image,
                                                    entry->alias_full_demand, entry->alias_full_count, read)) return NULL;
    } else if (depth || !texture_projected_single_plane_current(entry, record, &view, has_view, read)) {
        return NULL;
    }
    if (report_depth) *depth_gate = NULL;
    if (sample) *sample = (VkTextureSample){.image = image, .view = view, .has_view = has_view,
        .registration = record->handle.id, .native_slot = native, .projected = 1};
    if (next_read) *next_read = (RcRegistryPosition){read.scene, read.ordinal + 1};
    return entry;
}

static const Tex *texture_projected_sample_locked(const TexSlot *slot, int native, VkImage expected,
    VkTextureSample *sample, RcRegistryPosition *next_read) {
    return texture_projected_sample_report_locked(slot, native, expected, sample, next_read, NULL);
}

int vk_texture_projected_sample_receipt_locked(VkTextureReadKey key, VkImage expected, VkTextureSample *sample) {
    const TexSlot *slot = key.projected ? texture_read_key_slot(key) : NULL;
    return slot && expected && texture_projected_sample_locked(slot, key.native_slot, expected, sample, NULL);
}

static Tex *texture_read_key_source(const TexSlot *slot, VkImage expected) {
    Tex *e = texture_registration_source(slot);
    if (!e || !expected || e->pub.image != expected || !source_private_sample(e) || !e->source_canonical ||
        e->t.serial != slot->registration->descriptor.serial || e->released || e->retiring ||
        e->up_retry || !e->uploaded) return NULL;
    return e;
}

static int texture_read_derived_current(const TexSlot *slot, const Tex *source, VkImage expected) {
    if (!expected || !source->flat3d) return 0;
    view_t view;
    int has_view;
    slot_result_view(slot, source, &view, &has_view);
    uint32_t layer = has_view && view.set_layers ? view.min_layer : 0;
    RcRegistryPosition position = vk_exec_resource_position();
    for (const TextureFlat3D *copy = source->flat3d; copy; copy = copy->next)
        if (copy->material && copy->image.image == expected && copy->layer == layer)
            return flat3d_current(source, copy, position, 1);
    return 0;
}

int vk_texture_flat3d_selected_current_locked(VkTextureReadKey key, VkImage child) {
    const TexSlot *slot = key.canonical ? texture_read_key_slot(key) : NULL;
    Tex *source = slot ? texture_registration_source(slot) : NULL;
    return source && texture_read_key_source(slot, source->pub.image) && texture_read_derived_current(slot, source, child);
}

static Tex *texture_read_key_image(const TexSlot *slot, VkImage expected) {
    Tex *source = texture_registration_source(slot);
    return source && texture_read_key_source(slot, source->pub.image) &&
        (source->pub.image == expected || texture_read_derived_current(slot, source, expected)) ? source : NULL;
}

const RcInterval *vk_texture_selected_sample_intervals_locked(VkTextureReadKey key, VkImage expected,
    uint32_t *count) {
    *count = 0;
    const TexSlot *slot = texture_read_key_slot(key);
    if (comparison_probe.enabled)
        comparison_probe.source = !key.registration ? "missing-key-registration" : !slot ? "key-slot-not-current" : !expected ? "image-missing" : "entry-unvalidated";
    if (!slot || !expected) return NULL;
    if (comparison_probe.enabled) comparison_probe.registration_serial = slot->registration->descriptor.serial;
    if (key.projected) {
        const Tex *entry = texture_projected_sample_locked(slot, key.native_slot, expected, NULL, NULL);
        if (comparison_probe.enabled) comparison_probe.source = entry ? "projected-vector" : "projected-entry-missing";
        return entry ? image_backing_intervals(entry, count) : NULL;
    }
    const Tex *entry = key.canonical ? texture_read_key_image(slot, expected) : texture_binding_entry(slot, key.native_slot);
    if (comparison_probe.enabled && entry) {
        TexKey requested;
        make_key(&slot->registration->descriptor,&requested);
        comparison_probe.key_relation = !memcmp(&requested,&entry->key,sizeof requested) ? 1 :
            same_but_swizzle(&requested,&entry->key) ? 2 : 3;
        comparison_probe.selected_serial = entry->t.serial;
    }
    if (!entry || entry->t.serial != slot->registration->descriptor.serial ||
        (!key.canonical && entry->pub.image != expected)) {
        if (comparison_probe.enabled)
            comparison_probe.source = !entry ? "actual-entry-missing" :
                entry->t.serial != slot->registration->descriptor.serial ? "requested-serial-mismatch" : "selected-image-mismatch";
        return NULL;
    }
    const TextureSourceMapping *source = entry->source_mapping;
    if (source && mem_backing_current(source->lease) && source_mapping_domain_current(entry)) {
        if (comparison_probe.enabled) comparison_probe.source = "source-lease";
        return mem_backing_intervals(source->lease, count);
    }
    if (image_alias_source_current(entry) || (entry->image_host_backing && mem_backing_current(entry->image_host_backing))) {
        if (comparison_probe.enabled) comparison_probe.source = "alias-or-host-vector";
        return image_backing_intervals(entry, count);
    }
    if (entry->image_device_count && image_alias_guest_mapping_current(entry->pub.addr, entry->t.L.size,
            entry->image_device_intervals, entry->image_device_count)) {
        if (comparison_probe.enabled) comparison_probe.source = "physical-device-vector";
        return image_backing_intervals(entry, count);
    }
    if (comparison_probe.enabled) comparison_probe.source = "current-entry-without-accepted-vector";
    return NULL;
}

static int texture_read_key_compatibility(const TexSlot *slot, int native_slot) {
    const Tex *e = texture_binding_entry(slot, native_slot);
    return e && e->t.serial == slot->registration->descriptor.serial;
}

int vk_texture_resolved_receipt_locked(VkTextureReadKey key, VkImage expected, RcRegistryPosition *next_write) {
    const TexSlot *slot = texture_read_key_slot(key);
    if (!slot) return 0;
    if (key.projected)
        return expected && texture_projected_sample_locked(slot, key.native_slot, expected, NULL, next_write) ?
            VK_TEXTURE_BINDING_SOURCE : 0;
    if (!key.canonical)
        return texture_read_key_compatibility(slot, key.native_slot) ?
            vk_texture_binding_receipt_locked(key.native_slot, expected, next_write) : 0;
    Tex *e = texture_read_key_image(slot, expected);
    if (!e) return 0;
    binding_path.calls++;
    if (next_write) *next_write = (RcRegistryPosition){0};
    return source_binding_receipt(e, next_write);
}

static uint64_t texture_slot_registration(int native) {
    const TextureRegistration *record = tslots[native].registration;
    return record ? record->handle.id : 0;
}

int vk_texture_pool_note_selected_locked(const VkTextureSample *sample, uint32_t *ent, VkTextureReadKey *key) {
    *ent = 0;
    const int native = sample->native_slot;
    if (sample->historical || !sample->image || !sample->image->image || native < 0 || native >= ntslots)
        return 0;
    const TexSlot *slot = &tslots[native];
    const TextureRegistration *record = slot->registration;
    if (!slot->used || slot->finalized || slot->pool_owner != vk_exec_texture_pool() ||
        !record || record->publication > vk_texture_registration_publication() ||
        (sample->registration && sample->registration != record->handle.id))
        return 0;
    Tex *entry = texture_registration_source(slot);
    if (!entry || &entry->pub != sample->image)
        entry = slot->cgen == agen[sinfo[native] & 0xffff] ? slot->ce : NULL;
    if (!entry || &entry->pub != sample->image) return 0;

    // The PRef is activity accounting. The indexed native descriptor must take its own physical hold.
    content_use(entry);
    *ent = pool_ref(entry);
    if (pref[*ent - 1].refs) pool_list(entry);
    key->registration = record->handle.id;
    return 1;
}

// Installed bindless tables subscribe to schedule changes and bracket publication with the legacy topology
// epoch. Their certificate may therefore end at the actual producer instead of every unrelated declaration
// prefix. The inner source proof stays finite; other consumers must not use this certificate without that
// subscription, the aggregate open-position gate, and independent native descriptor lifetime ownership.
static int texture_binding_schedule(Tex *e, VkImage expected, RcRegistryPosition *next_read, int proof) {
    if (!from_storage(e) || e->pub.gpu_owned) return proof; // A flat-3D physical copy keeps its operation boundary.
    RcRegistryPosition position = vk_exec_resource_position();
    int kind = source_binding_ordered(e) ? 3 : 4;
    TextureBindingProof key = source_binding_proof(e, position, kind);
    key.authority = rc_registry_authority_epoch(rc_registry_runtime());
    RcRegistryPosition edge = {0};
    if (key.authority && source_binding_proof_same(&key, &e->pool_binding_proof) &&
        key.authority == rc_registry_authority_epoch(rc_registry_runtime()) &&
        key.mapping == mem_mapping_serial() && key.protection == mem_protection_serial()) {
        edge = e->pool_schedule_edge;
    } else {
        uint64_t epoch;
        if (kind == 3) {
            RcRegistryReadSchedule schedule;
            TextureSourceMapping *mapped=e->source_mapping;
            RcRegistryResult scheduled=mapped?rc_registry_source_access_schedule_extents(rc_registry_runtime(),
                mapped->access,mapped->count,submit_epoch,position,&schedule):rc_registry_source_access_schedule(
                    rc_registry_runtime(),&e->source_access,submit_epoch,position,&schedule);
            if (scheduled!=RC_REGISTRY_OK) return 0;
            // Schedule discovery is a consumer query; retain the independently anchored finite permission.
            edge = schedule.next_read; epoch = schedule.epoch;
        } else {
            RcRegistryBindingSchedule schedule;
            if (rc_registry_binding_schedule(rc_registry_runtime(), &e->compatibility_receipt,
                submit_epoch, position, &schedule) != RC_REGISTRY_OK) return 0;
            e->compatibility_receipt = schedule.receipt;
            edge = schedule.next_read; epoch = schedule.epoch;
        }
        TextureBindingProof renewed = source_binding_proof(e, position, kind);
        renewed.authority = epoch;
        if (!epoch || key.authority != epoch || epoch != rc_registry_authority_epoch(rc_registry_runtime()) ||
            key.mapping != mem_mapping_serial() || key.protection != mem_protection_serial()) return 0;
        e->pool_binding_proof = renewed;
        e->pool_schedule_edge = edge;
    }
    if (expected != e->pub.image && (e->content_revision || e->material_writable)) {
        if (position.ordinal == UINT64_MAX) return 0;
        RcRegistryPosition operation_end = {position.scene, position.ordinal + 1};
        if (!edge.scene || rc_registry_position_compare(operation_end, edge) < 0) edge = operation_end;
    }
    if (next_read) *next_read = edge;
    return proof;
}

int vk_texture_binding_schedule_locked(int id, VkImage expected, RcRegistryPosition *next_read) {
    int proof = vk_texture_binding_receipt_locked(id, expected, next_read);
    if (proof != VK_TEXTURE_BINDING_SOURCE) return proof;
    return texture_binding_schedule(texture_binding_entry(&tslots[id], id), expected, next_read, proof);
}

int vk_texture_resolved_schedule_locked(VkTextureReadKey key, VkImage expected, RcRegistryPosition *next_read) {
    const TexSlot *slot = texture_read_key_slot(key);
    if (!slot) return 0;
    if (key.projected)
        return expected && texture_projected_sample_locked(slot, key.native_slot, expected, NULL, next_read) ?
            VK_TEXTURE_BINDING_SOURCE : 0;
    if (!key.canonical)
        return texture_read_key_compatibility(slot, key.native_slot) ?
            vk_texture_binding_schedule_locked(key.native_slot, expected, next_read) : 0;
    Tex *e = texture_read_key_image(slot, expected);
    if (!e) return 0;
    binding_path.calls++;
    if (!source_binding_receipt(e, next_read)) return 0;
    return texture_binding_schedule(e, expected, next_read, VK_TEXTURE_BINDING_SOURCE);
}

static int source_binding_compat_current(Tex *e) {
    if (e->source_canonical) return 0;
    RcRegistryPosition position = vk_exec_resource_position();
    if (source_binding_compat_receipt(e, NULL)) return 1;
    uint64_t authority = rc_registry_authority_epoch(rc_registry_runtime());
    return authority && e->checked_authority == authority &&
        (!rc_registry_position_valid(position) ||
         (rc_registry_position_valid(e->compatibility_position) &&
          !rc_registry_position_compare(position, e->compatibility_position)));
}

int vk_texture_published_sample_schedule_locked(const TextureImagePublication *set_images, uint32_t descriptor,
                                               VkTextureReadKey key, VkImage expected, RcRegistryPosition *next_read) {
    if (next_read) *next_read = (RcRegistryPosition){0};
    if (!key.canonical || !rc_registry_position_valid(vk_exec_resource_position())) return 0;
    const TexSlot *slot = texture_read_key_slot(key);
    if (!slot || slot->finalized) return 0;
    Tex *e = texture_registration_source(slot);
    if (!e || !e->material || e->released || e->retiring || e->superseded ||
        e->t.serial != slot->registration->descriptor.serial || !e->source_canonical ||
        !source_private_sample(e) || !source_effects_read_allowed(e)) return 0;
    const TextureMaterialInstance *installed = texture_publication_image_locked(set_images, descriptor, expected);
    TextureMaterial *material = e->material;
    if (!installed || installed->material != material || !material->ready || material->retired ||
        !material->provider || !rc_input_exact(&material->input)) return 0;
    if (e->pub.image == expected) return vk_texture_resolved_schedule_locked(key, expected, next_read);

    // The indexed descriptor retains its native image independently from its material's resident slot.
    // Renew only the same immutable content when the live registration's exact bytes are still clean.
    TextureSourceObservation observation;
    if (source_observe(e, &e->source_stamp, &observation) != TEX_SOURCE_CLEAN) return 0;
    source_commit(e, &observation.stamp, 1);
    if (!texture_source_stamp_valid(&e->source_stamp) || !source_permission_current(e)) return 0;
    return texture_binding_schedule(e, expected, next_read, VK_TEXTURE_BINDING_SOURCE);
}

int vk_texture_published_alias_schedule_locked(const TextureImagePublication *images, uint32_t descriptor,
    int logical, VkTextureReadKey receiver, VkImage expected, const VkTexImage **source, view_t *view,
    int *has_view, RcRegistryPosition *next_read) {
    RcRegistryPosition read = vk_exec_resource_position();
    if (receiver.canonical || !rc_registry_position_valid(read) || read.ordinal == UINT64_MAX) return 0;
    const TexSlot *slot = texture_read_key_slot(receiver);
    if (!slot) return 0;
    const TextureRegistration *history, *record = slot->registration;
    int native;
    if (texture_registration_resolve(logical, &history, &native) != VK_TEXTURE_REGISTRATION_CURRENT ||
        native != receiver.native_slot || !texture_registration_ordinary(&record->descriptor)) return 0;
    Tex *entry = texture_binding_entry(slot, native);
    if (!entry || entry != slot->ce || !expected || entry->pub.image != expected || entry->released ||
        entry->retiring || entry->superseded || !entry->source_canonical || !source_private_sample(entry) ||
        !entry->uploaded || entry->up_retry || !texture_registration_ordinary(&entry->t) ||
        entry->t.serial == record->descriptor.serial || entry->t.L.size != record->descriptor.L.size) return 0;
    TexKey receiver_key;
    make_key(&record->descriptor, &receiver_key);
    if (!same_but_swizzle(&receiver_key, &entry->key)) return 0;
    const TextureMaterialInstance *installed = texture_publication_image_locked(images, descriptor, expected);
    const TextureMaterial *material = entry->material;
    if (!installed || !material || installed != material->resident.instance || installed->material != material ||
        !material->ready || material->retired || !material->provider || !rc_input_exact(&material->input)) return 0;

    RcRegistryPosition edge = {0};
    if (vk_texture_binding_receipt_locked(native, expected, &edge) != VK_TEXTURE_BINDING_SOURCE) return 0;
    // Receiver membership does not subscribe to the supplying entry's future topology. This receipt authorizes
    // only the current read. The source proof above can still end earlier or refuse for an overlapping writer.
    RcRegistryPosition until = {read.scene, read.ordinal + 1};
    if (edge.scene && rc_registry_position_compare(edge, until) < 0) until = edge;
    if (rc_registry_position_compare(read, until) >= 0) return 0;
    slot_result_view(slot, entry, view, has_view);
    *source = &entry->pub;
    *next_read = until;
    return 1;
}

int vk_texture_pool_current_view_locked(const TextureImagePublication *set, uint32_t descriptor,
    int logical, VkImage expected, VkTexImage *image, view_t *view, int *has_view) {
    const TextureRegistration *history;
    int native;
    if (texture_registration_resolve(logical, &history, &native) != VK_TEXTURE_REGISTRATION_CURRENT || native < 0)
        return 0;
    const TexSlot *slot = &tslots[native];
    const Tex *entry = texture_binding_entry(slot, native);
    if (!slot->registration || slot->finalized || !entry || entry->pub.gone ||
        entry->retiring || entry->overwritten || entry->pub.skip) return 0;
    if (entry->pub.image != expected) {
        // Exact detached material can remain owned by this physical descriptor. No other resident
        // image, same-address replacement or different material may supply the requested view.
        const TextureMaterialInstance *installed = texture_publication_image_locked(set, descriptor, expected);
        const TextureMaterial *material = entry->material;
        if (!installed || !material || installed->material != material || !material->ready || material->retired ||
            !material->provider || !rc_input_exact(&material->input) || texture_registration_source(slot) != entry)
            return 0;
    }
    *image = entry->pub;
    image->image = expected;
    slot_result_view(slot, entry, view, has_view);
    return 1;
}

VkImage vk_texture_alias_probe_receiver_image(const tex_t *texture) {
    TexKey key;
    make_key(texture, &key);
    lock();
    const Tex *entry = nvn_hm_get(&by_key, &key);
    VkImage image = entry && entry->t.serial == texture->serial ? entry->pub.image : VK_NULL_HANDLE;
    unlock();
    return image;
}

static Tex *image_alias_sample_entry_locked(const TexSlot *slot, int native) {
    Tex *entry = texture_binding_entry(slot, native);
    if (entry || !slot->registration) return entry;
    // A newly seen registration can have an exact independently placed image before descriptor lookup
    // cached the slot. Select that immutable registration's own descriptor and serial without mutating it.
    const tex_t *descriptor = &slot->registration->descriptor;
    TexKey key;
    make_key(descriptor, &key);
    entry = nvn_hm_get(&by_key, &key);
    return entry && entry->t.serial == descriptor->serial ? entry : NULL;
}

static int image_alias_sample_depth_exact(const TextureRegistration *record, const TexVkFormat *format) {
    const VkFormat depth = alias_depth_format(record->descriptor.d.format);
    return format->depth && !format->stencil && depth != VK_FORMAT_UNDEFINED && format->vk == depth &&
        (!record->has_view || !record->view.set_dsmode || record->view.dsmode == NVN_TEXTURE_DEPTH_STENCIL_MODE_DEPTH);
}

static const char *image_alias_sample_recipe(const TextureRegistration *record, ImageAliasReceiver *receiver) {
    const tex_t *t = &record->descriptor;
    const nvn_texdesc *d = &t->d;
    TexVkFormat f;
    if (d->target != NVN_TEXTURE_TARGET_2D && d->target != NVN_TEXTURE_TARGET_2D_ARRAY) return "texture-target";
    const int reinterpreted = record->has_view && record->view.set_format && record->view.format != d->format;
    const int linear_rgba8 = reinterpreted && receiver->allow_rgba8_linear_view &&
        d->target == NVN_TEXTURE_TARGET_2D && d->format == NVN_FORMAT_RGBA8_SRGB &&
        record->view.format == NVN_FORMAT_RGBA8 &&
        (!record->view.set_target || record->view.target == NVN_TEXTURE_TARGET_2D);
    if (reinterpreted && !linear_rgba8) return "registered-view-format";
    if (!tex_vk_format(d->format, &f)) return "guest-format";
    if (f.stencil || (f.depth && !image_alias_sample_depth_exact(record, &f))) return "depth-stencil-format";
    if (f.vk != f.ideal || f.expand_rgb || f.astc_bw || f.astc_bc) return "converted-format";
    if (shader_metadata_cold(t, &receiver->image) != 1) return "native-format";
    if (receiver->image.samples != 1) return "multisample";
    make_key(t, &receiver->key);
    VkTexImage *image = &receiver->image;
    image->addr = receiver->key.addr;
    image->scale = 1;
    image->aspect = f.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    image->usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    texture_image_components(d, &f, image);
    const VkImageCreateFlags flags = linear_rgba8 ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
    if (linear_rgba8) {
        const VkImageCreateInfo create = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = flags,
            .format = image->format, .imageType = image->type, .extent = {image->width, image->height, image->depth},
            .mipLevels = image->levels, .arrayLayers = image->layers, .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = image->usage, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        if (!rgba8_linear_view_supported(&create)) return "linear-view-format-capability";
        image->rgba8_linear_view = 1;
    }
    receiver->placement = (ImgKey){.flags = flags, .type = image->type, .format = image->format, .w = image->width,
        .h = image->height, .d = image->depth, .levels = image->levels, .layers = image->layers, .samples = 1,
        .usage = image->usage};
    receiver->texture = t;
    receiver->view = record->has_view ? &record->view : NULL;
    return NULL;
}

static int image_alias_sample_prospective_locked(const TextureRegistration *record, int logical, int native,
    RcRegistryPosition read, VkTextureAliasRead **alias, VkTextureSample *sample, VkTexImage *shape,
    unsigned options, VkTextureAliasFailure *failure) {
    const tex_t *t = &record->descriptor;
    const uint64_t address = (uintptr_t)t->mem;
    if (!address || !nvn_gpu_only(address) || !t->serial || !t->L.size) return 0;
    if (!rc_registry_position_valid(read) || rc_registry_position_compare(read, vk_exec_resource_position())) return 0;
    VkMemSpan span;
    RcInterval *mapping = NULL;
    uint32_t count = vk_mem_lookup(address, t->L.size, &span) ?
        vk_mem_device_intervals(&span, address, t->L.size, &mapping) : 0;
    int status = 0;
    if (count) {
        ImageAliasReceiver receiver = {.mapping = mapping, .mapping_count = count,
            .allow_rgba8_linear_view = !!(options & VK_TEXTURE_ALIAS_SAMPLE_LINEAR_RGBA8_VIEW),
            .allow_submitted_raw = alias && !(options & VK_TEXTURE_ALIAS_SAMPLE_ONLY)};
        const char *gate = t->L.size <= VK_TEXTURE_ALIAS_MAX_BYTES ? image_alias_sample_recipe(record, &receiver) : NULL;
        if (t->L.size > VK_TEXTURE_ALIAS_MAX_BYTES) {
            if (rc_registry_native_image_has_prior_projection(rc_registry_runtime(), mapping, count, read))
                status = image_alias_refuse(failure, VK_TEXTURE_ALIAS_CAPACITY, RC_REGISTRY_CAPACITY, mapping[0]);
        } else if (gate) {
            if (rc_registry_native_image_has_prior_projection(rc_registry_runtime(), mapping, count, read))
                status = image_alias_refuse_layout(failure, mapping[0], gate);
        } else if (alias || rc_registry_native_image_has_prior_projection(rc_registry_runtime(), mapping, count, read)) {
            status = image_alias_read_prepare_locked(&receiver, NULL, alias, shape, 1, 0, failure);
        }
    }
    free(mapping);
    if (status > 0 && alias) {
        (*alias)->receiver_registration = record->handle.id;
        (*alias)->receiver_pool = vk_exec_texture_pool();
        (*alias)->receiver_logical = logical;
        (*alias)->receiver_native = native;
        *sample = (VkTextureSample){.registration = record->handle.id, .native_slot = native,
            .view = record->view, .has_view = record->has_view};
    }
    return status;
}

static int image_alias_sample_entry_stale(const Tex *entry, const TextureRegistration *record) {
    return entry->t.serial != record->descriptor.serial || !entry->pub.image || entry->pub.gone ||
        entry->released || entry->retiring || entry->superseded || entry->overwritten;
}

void vk_texture_alias_sample_report_layout_locked(int logical, const VkTextureAliasFailure *failure) {
    if (!failure->layout_gate) return;
    const TextureRegistration *record;
    int native;
    if (texture_registration_resolve(logical, &record, &native) != VK_TEXTURE_REGISTRATION_CURRENT || native < 0)
        return;
    const TexSlot *slot = &tslots[native];
    record = slot->registration;
    if (!record || (failure->registration && failure->registration != record->handle.id)) return;
    const Tex *entry = image_alias_sample_entry_locked(slot, native);
    VkTexImage cold = {0};
    shader_metadata_cold(&record->descriptor, &cold);
    const VkTexImage *image = entry ? &entry->pub : &cold;
    const RcRegistryPosition read = vk_exec_resource_position();
    const tex_t *t = &record->descriptor;
    const nvn_texdesc *d = &t->d;
    const view_t *view = &record->view;
    TexVkFormat format = {0};
    tex_vk_format(d->format, &format);
    rt_log("vk: required sampled image layout read=%llu/%llu slot=%d gate=%s registration=%llu material=%llu "
        "address=%p bytes=0x%llx target=%d guest-format=%d extent=%dx%dx%d mips=%d layers=%d samples=%d flags=%#x "
        "image=%p resident=%d actual-format=%u ideal-format=%u aspect=%#x native-target=%u native-usage=%#x "
        "native-extent=%ux%ux%u native-mips=%u native-layers=%u native-samples=%u "
        "view=%d view-target=%d view-format=%d view-mips=%u/%u view-layers=%u/%u view-ds=%d",
        (unsigned long long)read.scene, (unsigned long long)read.ordinal, logical, failure->layout_gate,
        (unsigned long long)record->handle.id, (unsigned long long)t->serial, t->mem, (unsigned long long)t->L.size,
        d->target, d->format, d->width, d->height, d->depth, d->levels, t->L.layers, d->samples, (unsigned)d->flags,
        (void *)image->image, entry && !image_alias_sample_entry_stale(entry, record), image->format, format.ideal,
        (unsigned)image->aspect, (unsigned)image->view_type, (unsigned)image->usage, image->width, image->height,
        image->depth, image->levels, image->layers, image->samples, (int)record->has_view,
        record->has_view && view->set_target ? view->target : -1, record->has_view && view->set_format ? view->format : -1,
        record->has_view && view->set_levels ? view->base_level : UINT32_MAX, (unsigned)view->nlevels,
        record->has_view && view->set_layers ? view->min_layer : UINT32_MAX, (unsigned)view->nlayers,
        record->has_view && view->set_dsmode ? view->dsmode : -1);
}

static int image_alias_sample_select_locked(int logical, int native, RcRegistryPosition read, VkTextureAliasRead **alias,
    VkTextureSample *sample, VkTexImage *shape, unsigned options, VkTextureAliasFailure *failure) {
    const int force = !!(options & VK_TEXTURE_ALIAS_SAMPLE_FORCE);
    if (failure) *failure = (VkTextureAliasFailure){0};
    if (native < 0) {
        const TextureRegistration *history;
        if (texture_registration_resolve(logical, &history, &native) != VK_TEXTURE_REGISTRATION_CURRENT || native < 0)
            return 0;
    }
    const TexSlot *slot = &tslots[native];
    const TextureRegistration *record = slot->registration;
    if (!record || slot->finalized) return 0;
    const Tex *entry = image_alias_sample_entry_locked(slot, native);
    if (failure) {
        failure->registration = record->handle.id;
        failure->material_serial = entry ? entry->t.serial : record->descriptor.serial;
        if (entry) failure->image = entry->pub.image;
    }
    const RcInterval mapped = entry && entry->image_private_mapping_count ? entry->image_private_mapping[0] : (RcInterval){0};
    if (rc_registry_position_compare(read, vk_exec_resource_position()))
        return image_alias_refuse(failure, VK_TEXTURE_ALIAS_ORDER, RC_REGISTRY_STALE, mapped);
    if (!entry || (!entry->alias_fragment_owner && !entry->pub.preserve_pool_bytes &&
                   alias && !(options & VK_TEXTURE_ALIAS_SAMPLE_ONLY)))
        return image_alias_sample_prospective_locked(record, logical, native, read, alias, sample, shape, options, failure);
    if (!entry->alias_fragment_owner && !entry->pub.preserve_pool_bytes) return 0;
    if (image_alias_sample_entry_stale(entry, record)) {
        // The registration can remain current after its old cached image stops being
        // a valid receiver. Reconstruct at the same read using the registered recipe.
        // The old image can contribute only as an independently qualified producer.
        if (failure && alias && rt_knob("GRAPHICS_PREP_TRACE", "0")) {
            static uint32_t observed;
            if (__atomic_fetch_add(&observed, 1, __ATOMIC_RELAXED) < 24) {
                TexKey key;
                make_key(&record->descriptor, &key);
                const Tex *current = nvn_hm_get(&by_key, &key);
                rt_log("vk: image selected owner stale read %llu/%llu logical %d native %d registration %llu "
                       "registered material %llu selected %llu current %llu VkImage %p current-image %p "
                       "released %u retiring %u superseded %u overwritten %u gone %u owned %u preserve %u projection %u "
                       "recorded output %llu/%llu mapping %llu backing %llu offset %#llx size %#llx",
                       (unsigned long long)read.scene, (unsigned long long)read.ordinal, logical, native,
                       (unsigned long long)record->handle.id, (unsigned long long)record->descriptor.serial,
                       (unsigned long long)entry->t.serial, (unsigned long long)(current ? current->t.serial : 0),
                       (void *)entry->pub.image, (void *)(current ? current->pub.image : VK_NULL_HANDLE),
                       entry->released, entry->retiring, entry->superseded, entry->overwritten, entry->pub.gone,
                       entry->pub.gpu_owned, entry->pub.preserve_pool_bytes, entry->alias_fragment_owner,
                       (unsigned long long)entry->native_write.scene, (unsigned long long)entry->native_write.ordinal,
                       (unsigned long long)mapped.mapping, (unsigned long long)mapped.range.backing,
                       (unsigned long long)mapped.range.offset, (unsigned long long)mapped.range.size);
            }
        }
        int recovered = image_alias_sample_prospective_locked(record, logical, native, read, alias, sample, shape, options, failure);
        if (recovered) return recovered;
        return image_alias_refuse(failure, VK_TEXTURE_ALIAS_OWNER, RC_REGISTRY_STALE, mapped);
    }
    TexKey receiver;
    make_key(&record->descriptor, &receiver);
    if (!same_but_swizzle(&receiver, &entry->key) || entry->t.L.size != record->descriptor.L.size ||
        !(entry->pub.usage & VK_IMAGE_USAGE_SAMPLED_BIT))
        return image_alias_refuse_layout(failure, mapped, "resident-identity");
    if (!force && entry->alias_full_count && image_alias_source_current(entry) &&
        rc_registry_native_image_covers(rc_registry_runtime(), (uint64_t)(uintptr_t)entry->pub.image,
                                       entry->alias_full_demand, entry->alias_full_count, read)) return 0;
    int status = image_alias_read_capture_locked(&entry->t, entry, alias, shape, force, 0, NULL, NULL, failure);
    if (status <= 0 || !alias) return status;
    (*alias)->receiver_registration = record->handle.id;
    *sample = (VkTextureSample){.registration = record->handle.id, .native_slot = native};
    slot_result_view(slot, entry, &sample->view, &sample->has_view);
    return 1;
}

int vk_texture_alias_sample_inspect_locked(int logical, RcRegistryPosition read, int force, VkTextureAliasFailure *failure) {
    return image_alias_sample_select_locked(logical, -1, read, NULL, NULL, NULL,
        force ? VK_TEXTURE_ALIAS_SAMPLE_FORCE : 0, failure);
}

static int image_alias_sample_receiver_locked(int logical, const VkTextureAliasRead *alias) {
    const TextureRegistration *history;
    int native;
    if (texture_registration_resolve(logical, &history, &native) != VK_TEXTURE_REGISTRATION_CURRENT || native < 0)
        return 0;
    const TexSlot *slot = &tslots[native];
    if (!slot->registration || slot->finalized || slot->registration->handle.id != alias->receiver_registration) return 0;
    if (alias->registration_only)
        return logical == alias->receiver_logical && native == alias->receiver_native &&
            vk_exec_texture_pool() == alias->receiver_pool &&
            slot->registration->descriptor.serial == alias->receiver->serial;
    const Tex *entry = image_alias_sample_entry_locked(slot, native);
    return entry && entry->t.serial == alias->receiver->serial;
}

int vk_texture_alias_sample_current_locked(int logical, VkTextureAliasRead *alias) {
    return image_alias_sample_receiver_locked(logical, alias) && vk_texture_alias_read_current(alias);
}

int vk_texture_alias_sample_selection_current_locked(int logical, VkTextureAliasRead *alias) {
    if (!alias->raw_upload) return vk_texture_alias_sample_current_locked(logical, alias);
    uint64_t upload;
    return logical == alias->receiver_logical &&
        vk_texture_alias_read_raw_progress(alias, vk_exec_resource_position(), &upload);
}

static void image_alias_pool_member_locked(uint64_t pool, int native, VkAliasPoolMember visit, void *opaque) {
    const int logical = vk_texture_pool_logical_locked(pool, native);
    if (logical < 0) return;
    const TextureRegistration *history;
    int selected;
    if (texture_registration_resolve(logical, &history, &selected) != VK_TEXTURE_REGISTRATION_CURRENT ||
        selected != native) return;
    const TexSlot *slot = &tslots[native];
    if (!slot->registration || slot->finalized) return;
    const Tex *entry = image_alias_sample_entry_locked(slot, native);
    VkTextureSample sample = {.registration = slot->registration->handle.id, .native_slot = native};
    ImageAliasReceiver receiver = {0};
    if (entry && !entry->alias_fragment_owner && !entry->pub.preserve_pool_bytes) return;
    if (entry && !image_alias_sample_entry_stale(entry, slot->registration)) {
        sample.image = &entry->pub;
        slot_result_view(slot, entry, &sample.view, &sample.has_view);
    } else {
        if (image_alias_sample_recipe(slot->registration, &receiver) || !nvn_gpu_only(receiver.image.addr)) return;
        sample.image = &receiver.image;
        sample.view = slot->registration->view;
        sample.has_view = slot->registration->has_view;
    }
    visit(logical, &sample, opaque);
}

void vk_texture_alias_pool_members_locked(uint64_t pool, VkAliasPoolMember visit, void *opaque) {
    if (!slot_next || !alias_fragment_owners.n) return;
    uint64_t visited[AGEN_N / 64] = {0};
    for (uint32_t i = 0; i < alias_fragment_owners.cap; ++i) {
        const NativeTextureOutput *owner = alias_fragment_owners.vals[i];
        if (!owner) continue;
        const uint32_t bucket = agen_idx(owner->entry ? owner->entry->pub.addr : owner->image.addr);
        const uint64_t bit = UINT64_C(1) << (bucket % 64);
        if (visited[bucket / 64] & bit) continue;
        visited[bucket / 64] |= bit;
        for (int native = bucket_head[bucket]; native >= 0; native = slot_next[native])
            image_alias_pool_member_locked(pool, native, visit, opaque);
        for (int group = bucket_ghead[bucket]; group >= 0; group = grp[group].gnext)
            for (int native = grp[group].pub.head; native >= 0; native = slot_next[native])
                image_alias_pool_member_locked(pool, native, visit, opaque);
    }
}

int vk_texture_alias_published_current_locked(int logical, VkTextureAliasRead *alias, RcRegistryPosition read) {
    return image_alias_sample_receiver_locked(logical, alias) &&
        rc_registry_position_compare(read, alias->read) >= 0 && image_alias_read_current_at(alias, read);
}

int vk_texture_alias_published_inspect_locked(int logical, const VkTextureAliasRead *alias, RcRegistryPosition read) {
    if (!image_alias_sample_receiver_locked(logical, alias) || rc_registry_position_compare(read, alias->read) < 0) return 0;
    RcRegistryNativeImageSnapshotFragment *scratch = malloc(alias->fragment_count * sizeof *scratch);
    if (!scratch) return 0;
    int current = image_alias_read_current_with(alias, read, scratch, alias->fragment_count);
    free(scratch);
    return current;
}

int vk_texture_pool_gpu_sample_locked(int logical, VkImage expected, VkTextureSample *sample) {
    if (!expected) return 0;
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read) || read.ordinal == UINT64_MAX) return 0;
    const TextureRegistration *history;
    int native;
    if (texture_registration_resolve(logical, &history, &native) != VK_TEXTURE_REGISTRATION_CURRENT || native < 0)
        return 0;
    const TexSlot *slot = &tslots[native];
    const TextureRegistration *record = slot->registration;
    const Tex *entry = texture_binding_entry(slot, native);
    if (!record || slot->finalized || !entry || entry->pub.image != expected || !entry->pub.gpu_owned ||
        entry->material || from_storage(entry)) return 0;
    if (entry->t.L.size != record->descriptor.L.size || entry->pub.gone || entry->released ||
        entry->retiring || entry->superseded || entry->overwritten ||
        !(entry->pub.usage & VK_IMAGE_USAGE_SAMPLED_BIT) || entry->pub.skip ||
        (entry->image_host_backing && !mem_backing_current(entry->image_host_backing))) return -1;
    TexKey receiver;
    make_key(&record->descriptor, &receiver);
    // The receiver and supplying Tex need not be the same registration. Use the current cached
    // receiver-to-image binding only when their byte layout agrees. The caller checks the exact native view.
    if (!same_but_swizzle(&receiver, &entry->key) ||
        (entry->t.serial != record->descriptor.serial && entry != slot->ce)) return -1;
    RcRegistryPosition producer = entry->native_write;
    if (!rc_registry_position_valid(producer) || rc_registry_position_compare(producer, read) >= 0 ||
        (producer.scene != read.scene && !rc_registry_position_handed(rc_registry_runtime(), producer))) return -1;
    if (entry->bound_to) {
        if (producer.ordinal & 1) return -1;
        producer.ordinal++;
        if (!entry->image_device_count || entry->image_mapped_hold_count != entry->image_device_count ||
            !vk_mem_image_alias_current(expected, entry->pub.addr, entry->image_device_size, entry->bound_to,
                                        entry->image_device_intervals, entry->image_device_count) ||
            !rc_registry_native_image_read_current(rc_registry_runtime(), (uint64_t)(uintptr_t)expected,
                entry->image_device_intervals, entry->image_mapped_holds, entry->image_device_count, producer, read))
            return -1;
    } else if (!entry->alloc || entry->image_device_count) return -1;
    *sample = (VkTextureSample){.image = &entry->pub, .registration = record->handle.id, .native_slot = native};
    slot_result_view(slot, entry, &sample->view, &sample->has_view);
    return 1;
}

int vk_texture_pool_gpu_hold_locked(TextureImagePublication *images, uint32_t descriptor, const VkTextureSample *sample) {
    return sample->image && texture_publication_native_retain_locked(images, descriptor, sample->image->image);
}

int vk_texture_pool_gpu_layout_current(const TextureImagePublication *images, const VkImage *feedback, uint32_t count) {
    lock();
    int current = 1;
    for (const TextureNativeUse *p = images ? images->native : NULL; current && p; p = p->next)
        for (uint32_t i = 0; i < count; ++i) if (feedback[i] == p->image) { current = 0; break; }
    unlock();
    return current;
}

static int source_binding_ready(Tex *e) {
    if (!from_storage(e) || e->pub.gpu_owned || (e->sfill && e->released)) return 1;
    return source_binding_ordered(e) ? source_binding_current(e) : source_binding_compat_current(e);
}

// RESOURCE_SAMPLE_BEGIN: the host fixture compiles the same query/preparation decisions with controlled producers.
static int sample_slot_eligible(const TexSlot *s) {
    return s->used && !s->finalized && tex_mirrored(s->registration ? &s->registration->descriptor : &s->t);
}

static int sample_entry_eligible(const Tex *e) {
    return e && (!e->source_blocked || e->source_canonical) && e->pub.mirrored && !e->pub.gpu_owned && !e->pub.gone && !e->sfill &&
           !e->superseded && !e->overwritten;
}

static int sample_entry_matches(const Tex *e, const tex_t *descriptor) {
    TexKey key;
    make_key(descriptor, &key);
    return !memcmp(&e->key, &key, sizeof key);
}

static void sample_result(int native, const Tex *e, VkTextureSample *out) {
    const TexSlot *s = &tslots[native];
    out->image = &e->pub;
    out->native_slot = native;
    out->registration = texture_slot_registration(native);
    out->canonical = out->registration && texture_registration_source(s) == e;
    if (out->canonical) {
        slot_result_view(s, e, &out->view, &out->has_view);
        resource_bridge.canonical_ready++;
    } else {
        out->view = s->cview;
        out->has_view = s->chas_view;
    }
}

VkTextureSampleStatus vk_texture_sample_query_locked(int id, VkTextureSample *out) {
    *out = (VkTextureSample){0};
    resource_path.queries++;
    if (id < 0 || id >= ntslots || !sample_slot_eligible(&tslots[id])) {
        resource_path.fallback++;
        return VK_TEXTURE_SAMPLE_FALLBACK;
    }
    const TexSlot *s = &tslots[id];
    Tex *owned = texture_registration_source(s);
    // Legacy pointers are valid only while their address generation still agrees.
    if (!owned && (!s->sample_owned || !s->ce || s->cgen != agen[sinfo[id] & 0xffff]))
        return VK_TEXTURE_SAMPLE_PREPARE;
    Tex *e = owned ? owned : s->ce;
    const tex_t *descriptor = s->registration ? &s->registration->descriptor : &s->t;
    if (e->t.serial != descriptor->serial) return VK_TEXTURE_SAMPLE_PREPARE;
    if (!owned && e->source_canonical && source_private_sample(e)) return VK_TEXTURE_SAMPLE_PREPARE;
    if (!sample_entry_eligible(e)) {
        resource_path.fallback++;
        return VK_TEXTURE_SAMPLE_FALLBACK;
    }
    if (e->released || e->retiring || !e->uploaded || !e->pub.image || e->up_retry ||
        e->checked != submit_epoch || (!owned && s->cepoch != submit_epoch) || source_mapping_due(e))
        return VK_TEXTURE_SAMPLE_PREPARE;
    if (source_binding_ordered(e)) {
        if (!source_binding_current(e)) return VK_TEXTURE_SAMPLE_PREPARE;
    } else if (!source_binding_compat_current(e))
        return VK_TEXTURE_SAMPLE_PREPARE;
    sample_result(id, e, out);
    resource_path.ready++;
    return VK_TEXTURE_SAMPLE_READY;
}

VkTextureSampleStatus vk_texture_select_sample_locked(int logical, unsigned flags, VkTextureSample *out) {
    int native;
    int historical = texture_history_sample_locked(logical, out, &native, 0);
    if (historical == VK_TEXTURE_REGISTRATION_EXACT) return VK_TEXTURE_SAMPLE_READY;
    VkTextureSampleStatus status = VK_TEXTURE_SAMPLE_FALLBACK;
    *out = (VkTextureSample){.native_slot = native, .historical = historical};
    if (historical == VK_TEXTURE_REGISTRATION_GONE) return VK_TEXTURE_SAMPLE_GONE;
    if (historical == VK_TEXTURE_REGISTRATION_ABSENT || (!historical && native < 0)) return VK_TEXTURE_SAMPLE_ABSENT;
    if (!historical && !(flags & VK_TEXTURE_READ_FORCE_COMPAT)) {
        if (!(flags & VK_TEXTURE_READ_EXACT_DETAIL)) status = vk_texture_sample_query_locked(native, out);
        if (status == VK_TEXTURE_SAMPLE_FALLBACK &&
            texture_projected_sample_locked(&tslots[native], native, VK_NULL_HANDLE, out, NULL))
            status = VK_TEXTURE_SAMPLE_READY;
        out->native_slot = native;
    }
    return status;
}

static int sample_storage_hole_current(const TexSlot *slot, const tex_t *descriptor) {
    const uint64_t address = (uint64_t)(uintptr_t)descriptor->mem;
    const uint64_t size = descriptor->L.size;
    MemBackingCapturePlan plan;
    // Unreadable mapped storage can still have an ordered producer or permission dependency.
    return mem_backing_capture_plan(address, size, &plan) == RC_BACKING_ABSENT &&
        mem_mapping_range_unchanged(address, size, slot->absent_mapping) &&
        mem_protection_range_unchanged(address, size, slot->absent_protection);
}

static int sample_storage_unbacked(TexSlot *slot, const tex_t *descriptor, uint32_t generation) {
    if (!slot_absence_valid(slot, generation)) {
        slot->absent_mapping = slot->absent_protection = 0;
        if (slot_storage_readable(slot) || !slot->absent_mapping) return 0;
    }
    if (!sample_storage_hole_current(slot, descriptor)) {
        slot->absent_mapping = slot->absent_protection = 0;
        return 0;
    }
    slot->ce = NULL;
    slot->sample_owned = 0;
    slot->cgen = generation;
    return 1;
}

int vk_texture_sample_unbacked_current_locked(VkTextureReadKey key) {
    const TexSlot *slot = texture_read_key_slot(key);
    return slot && key.unbacked && sample_slot_eligible(slot) && !texture_registration_source(slot) &&
        slot_absence_valid(slot, agen[sinfo[key.native_slot] & 0xffff]) &&
        sample_storage_hole_current(slot, &slot->registration->descriptor);
}

static const char *texture_source_refusal_name(unsigned stage) {
    static const char *const names[] = {"unrecorded", "mapping-acquisition", "operation-effects",
        "registry-authority", "host-write-tracking", "observation-race", "snapshot-capacity",
        "snapshot-mapping", "snapshot-changed", "snapshot-commit", "no-snapshot", "material-restore",
        "binding-permission", "upload-unavailable"};
    return stage < sizeof names / sizeof names[0] ? names[stage] : "unrecorded";
}

static void sample_mapping_refusal_report(const TexSlot *slot, const Tex *entry, RcRegistryPosition read) {
    const SampleMappingRefusal *m = &sample_mapping_refusal;
    if (m->entry != entry || !m->step || rc_registry_position_compare(m->read, read)) return;
    static unsigned reports; // Under the existing texture lock.
    if (reports >= 32) return;
    ++reports;
    const VkMemCanonicalSourceQualification *n = &m->native;
    rt_log("vk: sampled mapping refusal read %llu/%llu step %s format %#x target %d size %#llx at %#llx "
           "registration %llu attached %d material %llu version %llu retained %u pins %u current %d "
           "generation retained/start/qualify/finish %llu/%llu/%llu/%llu capture %d qualification %d",
           (unsigned long long)m->read.scene, (unsigned long long)m->read.ordinal, m->step, entry->t.d.format,
           entry->t.d.target, (unsigned long long)entry->t.L.size, (unsigned long long)entry->pub.addr,
           (unsigned long long)(slot->registration ? slot->registration->handle.id : 0),
           texture_registration_source(slot) == entry, (unsigned long long)entry->t.serial,
           (unsigned long long)entry->material_version.id, m->retained_count, m->pins, m->retained_current,
           (unsigned long long)m->retained_generation, (unsigned long long)m->start_generation,
           (unsigned long long)m->passed_generation, (unsigned long long)m->final_generation,
           m->captured, m->qualification);
    rt_log("vk: sampled mapping proof read %llu/%llu retained source %llu/%u span %llu %llu:%#llx+%#llx at %#llx, "
           "new %u span %llu %llu:%#llx+%#llx at %#llx; provider step %d kind %d pub %llu envelope %#llx+%#llx cutoff %llu "
           "first comparison %#llx counts %u/%u source %llu %llu:%#llx provider %llu %llu:%#llx",
           (unsigned long long)m->read.scene, (unsigned long long)m->read.ordinal,
           (unsigned long long)m->retained_source.id, m->retained_source.index,
           (unsigned long long)m->retained.mapping, (unsigned long long)m->retained.range.backing,
           (unsigned long long)m->retained.range.offset, (unsigned long long)m->retained.range.size,
           (unsigned long long)m->retained.address, m->opened_count,
           (unsigned long long)m->opened.mapping, (unsigned long long)m->opened.range.backing,
           (unsigned long long)m->opened.range.offset, (unsigned long long)m->opened.range.size,
           (unsigned long long)m->opened.address, n->stage, n->provider_kind,
           (unsigned long long)n->provider_publication, (unsigned long long)n->provider_address,
           (unsigned long long)n->provider_bytes, (unsigned long long)n->provider_mapping_cutoff,
           (unsigned long long)n->mismatch_address, n->source_count, n->provider_count,
           (unsigned long long)n->source_interval.mapping, (unsigned long long)n->source_interval.range.backing,
           (unsigned long long)n->source_interval.range.offset, (unsigned long long)n->provider_interval.mapping,
           (unsigned long long)n->provider_interval.range.backing, (unsigned long long)n->provider_interval.range.offset);
    sample_mapping_refusal.entry = NULL;
}

static void sample_refusal_record(VkTextureSampleRefusal *refused, const TexSlot *slot,
                                  const Tex *entry, const char *fallback) {
    if (!refused) return;
    const tex_t *descriptor = slot->registration ? &slot->registration->descriptor : &slot->t;
    *refused = (VkTextureSampleRefusal){.stage = fallback,
        .registration = slot->registration ? slot->registration->handle.id : 0,
        .address = (uintptr_t)descriptor->mem, .bytes = descriptor->L.size};
    if (!entry) return;
    refused->material = entry->t.serial;
    refused->image = entry->pub.image;
    refused->material_shape = entry->pub;
    // These are bytes retained by the attempted source. They are not a fresh mapping observation.
    if (entry->source_mapping && entry->source_mapping->count)
        refused->mapped_source = entry->source_mapping->intervals[0];
    refused->uploaded = !!entry->uploaded;
    refused->upload_retry = entry->up_retry;
    if (entry->source_refusal && rc_registry_position_valid(entry->source_refusal_position) &&
        !rc_registry_position_compare(entry->source_refusal_position,
                                                               vk_exec_resource_position())) {
        refused->stage = texture_source_refusal_name(entry->source_refusal);
        refused->position = entry->source_refusal_position;
        refused->result = entry->source_refusal_result;
        refused->recorded = 1;
        if (entry->source_refusal == SOURCE_REFUSAL_WATCH) {
            refused->tracking_failure = entry->source_tracking_failure;
            refused->material_version = entry->material_version.id;
            const TextureMaterial *material = entry->material;
            if (material && rc_input_exact(&material->input)) {
                refused->material_payload = material->input.payload;
                refused->material_provider = material->provider != NULL;
            }
            if (entry->source_copy && rc_input_exact(&entry->source_copy_version.input))
                refused->source_copy_version = entry->source_copy_version.id;
        }
        if (entry->source_refusal == SOURCE_REFUSAL_ACQUIRE && refused->result == RC_REGISTRY_STALE)
            sample_mapping_refusal_report(slot, entry, refused->position);
    }
}

static VkTextureSampleStatus texture_sample_prepare_locked(int id, VkTextureSample *out, int budgeted,
                                                           VkTextureSampleRefusal *refused) {
    *out = (VkTextureSample){0};
    if (id < 0 || id >= ntslots || !sample_slot_eligible(&tslots[id])) {
        resource_path.fallback++;
        return VK_TEXTURE_SAMPLE_FALLBACK;
    }
    TexSlot *s = &tslots[id];
    const tex_t *descriptor = s->registration ? &s->registration->descriptor : &s->t;
    Tex *e = texture_registration_source(s);
    int own_identity = e != NULL;
    if (!e && s->ce && s->cgen == agen[sinfo[id] & 0xffff]) {
        e = s->ce;
        own_identity = s->sample_owned;
    }
    if (!e) {
        TexKey key;
        make_key(descriptor, &key);
        e = nvn_hm_get(&by_key, &key);
        // Aliased GPU content requires the existing target/view resolution rules, even for a CPU-accessible pool.
        // Cold ordinary textures still enter preparation here; absence is not itself a fallback condition.
        for (Tex *p = nvn_hm_get(&by_addr, &key.addr); p; p = p->next_at)
            if (p->pub.gpu_owned || alias_has_gpu_content(p) || (!e && !p->released)) {
                resource_path.fallback++;
                return VK_TEXTURE_SAMPLE_FALLBACK;
            }
    }
    if (e && (!sample_entry_eligible(e) || (!own_identity && !sample_entry_matches(e, descriptor)))) {
        resource_path.fallback++;
        return VK_TEXTURE_SAMPLE_FALLBACK;
    }
    if (!e && sample_storage_unbacked(s, descriptor, agen[sinfo[id] & 0xffff])) {
        out->native_slot = id;
        out->registration = texture_slot_registration(id);
        return VK_TEXTURE_SAMPLE_UNBACKED;
    }
    resource_path.prepared++;
    if (budgeted && e && (e->retiring || (e->material && !e->pub.image))) return VK_TEXTURE_SAMPLE_PREPARE;
    if (!e || e->released || e->retiring || e->t.serial != descriptor->serial) {
        if (budgeted && !create_budget && !(s->cwant && want_take())) {
            create_deferred = 1;
            return VK_TEXTURE_SAMPLE_PREPARE;
        }
        // Allocation/revival is an explicit preparation operation. No pool-refresh mode or speculative creation
        // budget is consulted here: this is a demanded sampled resource, ordered at the replay's current position.
        // The compatibility identity owner may restore a bucket's earlier generation on revival. Preparation,
        // like the old resolver, must invalidate a remembered state whose finalized-slot relationship changes.
        int prior_lookup = in_lookup;
        in_lookup = 1;
        e = entry_of(descriptor);
        in_lookup = prior_lookup;
        if (budgeted && create_budget > 0) create_budget--;
        if (!e) {
            if (vk_texture_deferred()) {
                resource_path.deferred++;
                return VK_TEXTURE_SAMPLE_DEFERRED;
            }
            resource_path.unavailable++;
            sample_refusal_record(refused, s, NULL, "no-provider");
            return VK_TEXTURE_SAMPLE_UNAVAILABLE;
        }
        if (!sample_entry_eligible(e)) {
            resource_path.fallback++;
            return VK_TEXTURE_SAMPLE_FALLBACK;
        }
    }
    if (e->material && !e->pub.image && !content_require_resident(e)) {
        if (vk_texture_deferred()) return resource_path.deferred++, VK_TEXTURE_SAMPLE_DEFERRED;
        resource_path.unavailable++;
        source_note_refusal(e, SOURCE_REFUSAL_RESTORE, RC_REGISTRY_UNSUPPORTED);
        sample_refusal_record(refused, s, e, "material-restore");
        return e->source_canonical ? VK_TEXTURE_SAMPLE_CANONICAL_REFUSED : VK_TEXTURE_SAMPLE_UNAVAILABLE;
    }
    uint64_t authority = rc_registry_authority_epoch(rc_registry_runtime());
    int current = source_binding_ordered(e) ? source_binding_current(e) :
        source_binding_compat_current(e);
    if (!e->uploaded || e->checked != submit_epoch || !current || source_mapping_due(e)) {
        if (!current || source_mapping_due(e) || !pool_deps_certificate(e)) make_fresh_snap(e);
        if (vk_texture_deferred()) {
            resource_path.deferred++;
            return VK_TEXTURE_SAMPLE_DEFERRED;
        }
        e->checked = submit_epoch;
        e->checked_authority = authority;
    }
    if (e->source_canonical && (e->source_blocked || !source_permission_current(e))) {
        resource_path.unavailable++;
        source_note_refusal(e, SOURCE_REFUSAL_PERMISSION, RC_REGISTRY_BLOCKED);
        sample_refusal_record(refused, s, e, "binding-permission");
        return VK_TEXTURE_SAMPLE_CANONICAL_REFUSED;
    }
    if (e->source_blocked) {
        resource_path.fallback++;
        return VK_TEXTURE_SAMPLE_FALLBACK;
    }
    if (!e->uploaded || e->up_retry) {
        // Failed uploads have an explicit later retry. An allocated but unpopulated image is not ready data.
        resource_path.unavailable++;
        source_note_refusal(e, SOURCE_REFUSAL_UPLOAD, RC_REGISTRY_UNSUPPORTED);
        sample_refusal_record(refused, s, e, "upload-unavailable");
        return e->source_canonical ? VK_TEXTURE_SAMPLE_CANONICAL_REFUSED : VK_TEXTURE_SAMPLE_UNAVAILABLE;
    }
    // The image can change during upload (for example an opaque ASTC image selecting its final format), so publish
    // the address generation after preparation, never the value observed before allocation/conversion.
    if (s->cepoch != submit_epoch) round_checks++;
    if (texture_registration_source_attach(s, e)) {
        s->ce = NULL;
        s->sample_owned = 0;
    } else {
        s->ce = e;
        s->sample_owned = 1;
        s->cgen = agen[sinfo[id] & 0xffff];
        int has_view;
        slot_result_view(s, e, &s->cview, &has_view);
        s->chas_view = (uint8_t)has_view;
    }
    s->cepoch = submit_epoch;
    s->cheld = 0;
    s->cwant = 0;
    s->absent_mapping = s->absent_protection = 0;
    sample_result(id, e, out);
    return VK_TEXTURE_SAMPLE_READY;
}

VkTextureSampleStatus vk_texture_sample_prepare_locked(int id, VkTextureSample *out) {
    return texture_sample_prepare_locked(id, out, 0, NULL);
}

void vk_texture_sample_use_locked(const VkTextureSample *sample) {
    if (!sample || !sample->image) return;
    touch((Tex *)sample->image);
    resource_path.used++;
    const Tex *e = (const Tex *)sample->image;
    resource_path.material_used += e->material != NULL;
    resource_path.versioned_used += e->material && e->material_version.id;
}
// RESOURCE_SAMPLE_END

VkTextureSampleStatus vk_texture_ordered_sample_select_locked(int logical, RcRegistryPosition read, unsigned flags,
    unsigned alias_options, VkTextureSample *sample, VkTextureAliasRead **alias, VkTexImage *shape,
    VkTextureAliasFailure *failure) {
    if (failure) *failure = (VkTextureAliasFailure){0};
    const int alias_only = !!(alias_options & VK_TEXTURE_ALIAS_SAMPLE_ONLY);
    const int ordered = rc_registry_position_valid(read);
    if (ordered && rc_registry_position_compare(read, vk_exec_resource_position())) {
        *sample = (VkTextureSample){.native_slot = -1};
        image_alias_refuse(failure, VK_TEXTURE_ALIAS_ORDER, RC_REGISTRY_STALE, (RcInterval){0});
        return VK_TEXTURE_SAMPLE_UNAVAILABLE;
    }
    VkTextureSampleStatus status = VK_TEXTURE_SAMPLE_FALLBACK;
    int native = -1;
    if (!alias_only) {
        status = vk_texture_select_sample_locked(logical, flags, sample);
        if (!ordered || !alias || status == VK_TEXTURE_SAMPLE_ABSENT || sample->historical ||
            (status == VK_TEXTURE_SAMPLE_READY && (sample->canonical || sample->projected))) return status;
        native = sample->native_slot;
    } else {
        *sample = (VkTextureSample){.native_slot = -1};
        if (!ordered || !alias) return status;
    }
    if (flags & VK_TEXTURE_READ_LINEAR_RGBA8_VIEW) alias_options |= VK_TEXTURE_ALIAS_SAMPLE_LINEAR_RGBA8_VIEW;
    const int composed = image_alias_sample_select_locked(logical, native, read, alias, sample, shape, alias_options, failure);
    if (composed < 0) return VK_TEXTURE_SAMPLE_UNAVAILABLE;
    return composed > 0 ? VK_TEXTURE_SAMPLE_READY : status;
}

VkTextureSampleStatus vk_texture_comparison_alias_capture_locked(int logical, RcRegistryPosition read,
    VkTextureSample *sample, VkTextureAliasRead **alias, VkTexImage *shape, VkTextureAliasFailure *failure) {
    *sample = (VkTextureSample){.native_slot = -1};
    *alias = NULL;
    const int selected = image_alias_sample_select_locked(logical, -1, read, alias, sample, shape,
                                                           VK_TEXTURE_ALIAS_SAMPLE_FORCE, failure);
    return selected < 0 ? VK_TEXTURE_SAMPLE_UNAVAILABLE : selected ? VK_TEXTURE_SAMPLE_READY : VK_TEXTURE_SAMPLE_FALLBACK;
}

int vk_texture_sample_restore_plan_locked(int logical, VkTextureRestoreShape *shape, VkTextureRestore **out) {
    if (out) *out = NULL;
    const TextureRegistration *record;
    int native;
    if (texture_registration_resolve(logical, &record, &native) != VK_TEXTURE_REGISTRATION_CURRENT ||
        native < 0 || native >= ntslots || !sample_slot_eligible(&tslots[native])) return 0;
    const TexSlot *slot = &tslots[native];
    Tex *e = texture_registration_source(slot);
    RcRegistryPosition read = vk_exec_resource_position();
    if (!slot->registration || !rc_registry_position_valid(read) || !sample_entry_eligible(e) ||
        !source_private_sample(e)) return 0;
    TextureRecoveryCopy copy;
    TextureSourceStamp stamp;
    if (!restore_plan_locked(e, slot->registration->descriptor.serial, &copy, &stamp)) return 0;
    if (shape) {
        const MaterialSource *source = e->material->provider;
        shape->image = source->representation;
        slot_result_view(slot, e, &shape->view, &shape->has_view);
    }
    if (out) {
        VkTextureRestore *restore = restore_take_plan_locked(e, &copy, &stamp);
        restore->sample_read = read;
        restore->sample_logical = logical;
        restore->sample_native = native;
        restore->sample_registration = texture_slot_registration(native);
        *out = restore;
    }
    return 1;
}

VkTextureRestore *vk_texture_sample_restore_capture_locked(int logical) {
    VkTextureRestore *restore;
    vk_texture_sample_restore_plan_locked(logical, NULL, &restore);
    return restore;
}

static Tex *sample_restore_current_locked(VkTextureRestore *restore, TextureSourceStamp *latest) {
    if (rc_registry_position_compare(vk_exec_resource_position(), restore->sample_read)) return NULL;
    const TextureRegistration *record;
    int native;
    if (texture_registration_resolve(restore->sample_logical, &record, &native) != VK_TEXTURE_REGISTRATION_CURRENT ||
        native != restore->sample_native) return NULL;
    VkTextureReadKey key = {.registration = restore->sample_registration, .native_slot = native, .canonical = 1};
    const TexSlot *slot = texture_read_key_slot(key);
    if (!slot || slot->finalized) return NULL;
    Tex *e = texture_registration_source(slot);
    if (!sample_entry_eligible(e) || e->released || e->retiring || e->material != restore->material ||
        e->t.serial != slot->registration->descriptor.serial || !e->source_canonical || !source_private_sample(e)) return NULL;
    TextureSourceObservation observation;
    if (source_observe(e, &restore->sample_stamp, &observation) != TEX_SOURCE_CLEAN) return NULL;
    if (latest) *latest = observation.stamp;
    return e;
}

int vk_texture_sample_restore_current(void *context) {
    VkTextureRestore *restore = context;
    lock();
    int current = sample_restore_current_locked(restore, NULL) != NULL;
    unlock();
    return current;
}

VkTextureSampleStatus vk_texture_sample_restore_install_locked(VkTextureRestore *restore, VkTextureSample *out) {
    *out = (VkTextureSample){0};
    TextureSourceStamp latest;
    Tex *e = sample_restore_current_locked(restore, &latest);
    TextureMaterial *m = restore->material;
    if (!e || !restore->use.instance || m->resident.instance != restore->use.instance) return VK_TEXTURE_SAMPLE_CANONICAL_REFUSED;
    if (!e->pub.image && !content_adopt_residency(e, m, &latest)) return VK_TEXTURE_SAMPLE_CANONICAL_REFUSED;
    if (e->pub.image != restore->picture.image || !source_permission_current(e)) return VK_TEXTURE_SAMPLE_CANONICAL_REFUSED;
    unsigned native = restore->sample_native;
    TexSlot *slot = &tslots[native];
    e->checked = submit_epoch;
    e->checked_authority = rc_registry_authority_epoch(rc_registry_runtime());
    if (slot->cepoch != submit_epoch) round_checks++;
    slot->cepoch = submit_epoch;
    slot->cheld = slot->cwant = 0;
    slot->absent_mapping = slot->absent_protection = 0;
    sample_result(native, e, out);
    return VK_TEXTURE_SAMPLE_READY;
}


struct VkTextureHistorical3D {
    VkTextureRegistrationScope *scope;
    RcRegistryHandle registration;
    RcRegistryPosition read;
    TextureUseNode source_use;
    VkTexImage source;
    VkImageCreateInfo recipe;
    TextureFlat3D *output;
    uint32_t layer;
    int logical;
};

static int flat3d_history_ready(const TextureRegistration *record, const TextureMaterialInstance *source,
                                RcRegistryPosition read) {
    const TextureFlat3D *copy = record->flat3d;
    if (!copy || !copy->material || copy->image.gone || copy->source_instance != source->value.id ||
        copy->source != record->exact.image || copy->layer != texture_registration_exact_layer(record) ||
        !rc_registry_position_valid(read) || rc_registry_position_compare(copy->position, read) > 0) return 0;
    return copy->position.scene == read.scene || rc_registry_position_handed(rc_registry_runtime(), copy->position);
}

VkTextureSampleStatus vk_texture_history_flat3d_locked(int logical, const VkTexImage **image,
                                                       VkTextureHistorical3D **plan) {
    if (image) *image = NULL;
    const TextureRegistration *record;
    const TextureUseNode *owner;
    int history = texture_registration_resolve_owner(logical, &record, NULL, &owner);
    if (history == VK_TEXTURE_REGISTRATION_CURRENT) return VK_TEXTURE_SAMPLE_FALLBACK;
    if (history == VK_TEXTURE_REGISTRATION_ABSENT) return VK_TEXTURE_SAMPLE_ABSENT;
    if (history != VK_TEXTURE_REGISTRATION_EXACT) return VK_TEXTURE_SAMPLE_GONE;
    uint32_t layer = texture_registration_exact_layer(record);
    VkImageCreateInfo recipe;
    if (!(record->exact.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || !flat3d_recipe(&record->exact, layer, &recipe))
        return VK_TEXTURE_SAMPLE_GONE;
    TextureMaterialInstance *source = owner->use.instance;
    RcRegistryPosition read = vk_exec_resource_position();
    if (flat3d_history_ready(record, source, read)) {
        if (image) *image = &record->flat3d->image;
        return VK_TEXTURE_SAMPLE_READY;
    }
    if (!plan || !rc_registry_position_valid(read)) return VK_TEXTURE_SAMPLE_PREPARE;
    VkTextureHistorical3D *input = calloc(1, sizeof *input);
    if (!input || !(input->output = calloc(1, sizeof *input->output))) {
        free(input);
        return VK_TEXTURE_SAMPLE_UNAVAILABLE;
    }
    input->scope = vk_texture_registration_scope_retain(vk_exec_texture_registration_scope());
    input->registration = record->handle;
    input->read = read;
    input->source = record->exact;
    input->recipe = recipe;
    input->layer = layer;
    input->logical = logical;
    if (texture_use_retain_instance(&input->source_use, source, &owner->use) != RC_LIFETIME_OK) {
        vk_texture_history_flat3d_cancel(input);
        return VK_TEXTURE_SAMPLE_GONE;
    }
    *plan = input;
    return VK_TEXTURE_SAMPLE_PREPARE;
}

int vk_texture_history_flat3d_installed_locked(int logical, const TextureImagePublication *set_images,
                                              uint32_t descriptor, VkImage expected) {
    const TextureRegistration *record;
    if (texture_registration_resolve(logical, &record, NULL) != VK_TEXTURE_REGISTRATION_EXACT) return 0;
    const TextureFlat3D *copy = record->flat3d;
    const TextureMaterialInstance *installed = texture_publication_image_locked(set_images, descriptor, expected);
    return copy && !copy->image.gone && copy->image.image == expected && copy->material &&
        installed && installed == copy->material->resident.instance;
}

static TextureRegistration *flat3d_history_record(const VkTextureHistorical3D *plan) {
    const TextureRegistration *record;
    const TextureUseNode *owner;
    if (plan->scope != vk_exec_texture_registration_scope() ||
        rc_registry_position_compare(plan->read, vk_exec_resource_position()) ||
        texture_registration_resolve_owner(plan->logical, &record, NULL, &owner) != VK_TEXTURE_REGISTRATION_EXACT ||
        record->handle.id != plan->registration.id || record->handle.index != plan->registration.index ||
        record->exact.image != plan->source.image || owner->use.instance != plan->source_use.use.instance) return NULL;
    return (TextureRegistration *)record;
}

int vk_texture_history_flat3d_current(void *opaque) {
    const VkTextureHistorical3D *plan = opaque;
    lock();
    int current = flat3d_history_record(plan) != NULL;
    unlock();
    return current;
}

VkResult vk_texture_history_flat3d_prepare(void *opaque, RcVmaDependency *dependency) {
    VkTextureHistorical3D *plan = opaque;
    TextureFlat3D *copy = plan->output;
    if (copy->image.image) return VK_SUCCESS;
    copy->image = plan->source;
    copy->image.image = VK_NULL_HANDLE;
    RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = 1, .dependency = dependency};
    VmaAllocationCreateInfo placement = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    return resource_core_vma_create_image(&request, vk_ctx()->vma, &plan->recipe, &placement, &copy->image.image,
                                         &copy->allocation, NULL, NULL);
}

int vk_texture_history_flat3d_record_locked(VkTextureHistorical3D *plan, VkCommandBuffer cb) {
    TextureRegistration *record = flat3d_history_record(plan);
    TextureMaterialInstance *source = plan->source_use.use.instance;
    if (!record || !cb) return 0;
    if (flat3d_history_ready(record, source, plan->read)) return 1;
    TextureFlat3D *copy = plan->output;
    if (!copy || !copy->image.image || !flat3d_material_attach(source->value.id, copy, &plan->recipe)) return 0;
    texture_use_scene_material_locked(source, &plan->source_use.use);
    texture_use_scene_material_locked(copy->material->resident.instance, NULL);
    flat3d_record(&plan->source, copy, &plan->recipe, plan->layer, cb, plan->read);
    if (record->flat3d) flat3d_retire(record->flat3d);
    record->flat3d = copy;
    plan->output = NULL;
    return 1;
}

void vk_texture_history_flat3d_cancel(VkTextureHistorical3D *plan) {
    if (!plan) return;
    if (plan->output) {
        if (plan->output->image.image)
            resource_core_vma_destroy_image(vk_ctx()->vma, plan->output->image.image, plan->output->allocation);
        free(plan->output);
    }
    lock();
    TextureMaterialInstance *source = plan->source_use.use.instance;
    if (source) {
        texture_use_unlink(&plan->source_use);
        texture_material_require(texture_material_use_cancel(&plan->source_use.use));
        texture_uses.nodes--;
        content_defer_instance(source);
    }
    vk_texture_registration_scope_end(plan->scope);
    unlock();
    free(plan);
}

typedef struct {
    TexSlot *slot;
    Tex *entry;
    int associated;
} TextureSlotSelection;

static TextureSlotSelection texture_slot_select_locked(int native, int private_output);
static void texture_slot_selected_view(const TextureSlotSelection *, view_t *, int *has_view);
static const VkTexImage *texture_slot_refresh_locked(TextureSlotSelection, view_t *, int *,
    VkTextureSampleStatus *, VkTextureSampleRefusal *);
static TextureSlotSelection texture_storage_select_locked(int native, int exact, int private_output,
                                                           int refresh, view_t *, int *has_view);

static const VkTexImage *texture_by_slot_locked(int id, view_t *view, int *has_view, VkTextureSampleStatus *status,
                                                 VkTextureSampleRefusal *refused);

VkTextureSampleStatus vk_texture_resolve_sample_report_locked(int logical, unsigned flags, VkTextureSample *out,
                                                               VkTextureSampleRefusal *refused) {
    *out = (VkTextureSample){.native_slot = -1};
    if (refused) *refused = (VkTextureSampleRefusal){0};
    int native;
    int historical = texture_history_sample_locked(logical, out, &native, 1);
    if (historical) {
        out->historical = historical;
        if (historical == VK_TEXTURE_REGISTRATION_EXACT) return VK_TEXTURE_SAMPLE_READY;
        if (historical == VK_TEXTURE_REGISTRATION_GONE) return VK_TEXTURE_SAMPLE_GONE;
        return VK_TEXTURE_SAMPLE_ABSENT;
    }
    if (native < 0) return VK_TEXTURE_SAMPLE_ABSENT;
    VkTextureSampleStatus result = VK_TEXTURE_SAMPLE_FALLBACK;
    const unsigned legacy = flags & (VK_TEXTURE_READ_FORCE_COMPAT | VK_TEXTURE_READ_EXACT_DETAIL);
    if (!legacy) {
        result = vk_texture_sample_query_locked(native, out);
        if (result == VK_TEXTURE_SAMPLE_PREPARE)
            result = texture_sample_prepare_locked(native, out, !(flags & VK_TEXTURE_READ_REQUIRED), refused);
        if (result == VK_TEXTURE_SAMPLE_READY) {
            vk_texture_sample_use_locked(out);
        }
    }
    const char *depth_gate = NULL;
    if (result == VK_TEXTURE_SAMPLE_FALLBACK && (flags & VK_TEXTURE_READ_REQUIRED) &&
        !(flags & VK_TEXTURE_READ_FORCE_COMPAT) &&
        texture_projected_sample_report_locked(&tslots[native], native, VK_NULL_HANDLE, out, NULL,
                                                refused ? &depth_gate : NULL))
        return VK_TEXTURE_SAMPLE_READY;
    if (result == VK_TEXTURE_SAMPLE_FALLBACK) {
        out->image = texture_by_slot_locked(native, &out->view, &out->has_view, &result, refused);
        if (result == VK_TEXTURE_SAMPLE_READY) out->registration = texture_slot_registration(native);
        out->canonical = out->registration && out->image && out->image->image &&
                         !legacy && texture_registration_source_attach(&tslots[native], (Tex *)out->image);
        if (refused && depth_gate && result != VK_TEXTURE_SAMPLE_READY && !refused->stage) {
            sample_refusal_record(refused, &tslots[native], (const Tex *)out->image, depth_gate);
            refused->position = vk_exec_resource_position();
        }
    }
    out->native_slot = native;
    return result;
}

VkTextureSampleStatus vk_texture_resolve_sample_locked(int logical, unsigned flags, VkTextureSample *out) {
    return vk_texture_resolve_sample_report_locked(logical, flags, out, NULL);
}

int vk_texture_sample_wait_gpa_locked(VkExec *ex, int logical) {
    if (tex_deferred) return 0;
    const TextureRegistration *history;
    int native;
    if (texture_registration_resolve(logical, &history, &native) != VK_TEXTURE_REGISTRATION_CURRENT) return 0;
    const Tex *e = texture_source_entry_locked(native);
    if (!e || !tslots[native].registration || e->source_refusal != SOURCE_REFUSAL_AUTHORITY ||
        e->source_refusal_result != RC_REGISTRY_BLOCKED || !source_private_sample(e) ||
        !source_mapping_domain_current(e) || !mem_backing_current(e->source_mapping->lease)) return 0;
    RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read) || rc_registry_position_compare(read, e->source_refusal_position)) return 0;
    const TextureSourceMapping *mapped = e->source_mapping;
    for (uint32_t i = 0; i < mapped->count; i++) {
        RcRegistryReadBlocker blocker;
        const RcInterval *interval = &mapped->intervals[i];
        if (!rc_registry_diagnose_read_blocker(rc_registry_runtime(), interval->range, read, &blocker)) continue;
        if (blocker.guard_reason != RC_REGISTRY_GUARD_GPA_PROJECTION ||
            blocker.reason != RC_REGISTRY_DIAG_SOURCE_PENDING_BUFFER ||
            !vk_exec_request_gpa_prefix(ex, blocker.sample.writer, blocker.sample.position, read, *interval)) return 0;
        tex_deferred = 1;
        return 1;
    }
    return 0;
}

void vk_texture_lock(void) { lock(); }
void vk_texture_unlock(void) { unlock(); }
uint32_t vk_texture_slots_gen(void) { return slots_gen; }
uint64_t vk_texture_same_regs(void) { return __atomic_load_n(&n_same_regs, __ATOMIC_RELAXED); }

// Diagnosis for the texture pool log: address-generation bumps since the last call, the slots of the fullest buckets
// and the bumps those buckets took. Texture lock held by none: takes it.
void vk_texture_bucket_stats(char *out, size_t n) {
    lock();
    static uint32_t occ[AGEN_N];
    memset(occ, 0, sizeof occ);
    for (int i = 0; i < ntslots && sinfo; i++)
        if (tslots[i].used) occ[sinfo[i] & 0xffff]++;
    int top[4] = {-1, -1, -1, -1};
    for (int b = 0; b < AGEN_N; b++)
        for (int k = 0; k < 4; k++)
            if (top[k] < 0 || occ[b] > occ[top[k]]) {
                for (int j = 3; j > k; j--) top[j] = top[j - 1];
                top[k] = b;
                break;
            }
    uint64_t hot = 0;   // bumps weighted by the slots they invalidate
    for (int b = 0; b < AGEN_N; b++) hot += (uint64_t)bump_count[b] * occ[b];
    snprintf(out, n, "%llu new generations (destroy %llu, create %llu, take-back %llu, release %llu; %llu releases and "
             "take-backs went back to a generation their state had), %llu slot invalidations; fullest buckets %u/%u/%u/%u slots, bumped %u/%u/%u/%u",
             (unsigned long long)n_bumps, (unsigned long long)n_site[0], (unsigned long long)n_site[1],
             (unsigned long long)n_site[2], (unsigned long long)n_site[3], (unsigned long long)n_undone,
             (unsigned long long)hot, occ[top[0]], occ[top[1]], occ[top[2]], occ[top[3]],
             bump_count[top[0]], bump_count[top[1]], bump_count[top[2]], bump_count[top[3]]);
    size_t used = strlen(out);
    if (used < n)
        snprintf(out + used, n - used, "; pool freshness check: %llu entries checked, %llu passed by their regions (missed: "
                 "%llu not uploaded, %llu a region without a snapshot yet, %llu untracked, %llu written since, %llu "
                 "nothing to check; %llu snapshot queries of NX2NAVI_POOL_PRESNAP)",
                 (unsigned long long)n_pool_checks, (unsigned long long)n_pool_skips,
                 (unsigned long long)n_pool_miss[0], (unsigned long long)n_pool_miss[1],
                 (unsigned long long)n_pool_miss[2], (unsigned long long)n_pool_miss[3],
                 (unsigned long long)n_pool_miss[4], (unsigned long long)n_presnap_q);
    used = strlen(out);
    if (used < n)
        snprintf(out + used, n - used, "; %d slot groups holding %llu slots", ngrp_live, (unsigned long long)n_grouped);
    int held = 0, gown = 0;
    for (int i = 0; i < npref; i++)
        if (pref[i].refs && pref[i].e) held++, gown += pref[i].gown;
    used = strlen(out);
    if (used < n)
        snprintf(out + used, n - used, "; pool slots hold %d entries, %d of them GPU-owned (stamped in each submission "
                 "checked by list)", held, gown);
    n_bumps = n_undone = n_pool_checks = n_pool_skips = n_presnap_q = 0;
    memset(n_pool_miss, 0, sizeof n_pool_miss);
    memset(n_site, 0, sizeof n_site);
    memset(bump_count, 0, sizeof bump_count);
    unlock();
}

int vk_texture_image_live_locked(const VkTexImage *captured) {
    if (!captured || !captured->image) return 0;
    for (const Tex *e = nvn_hm_get(&by_addr, &captured->addr); e; e = e->next_at)
        if (e->pub.image == captured->image && !e->pub.gone) return 1;
    return 0;
}

int vk_texture_effect_sample(int id, int exact, VkTexImage *out, view_t *view, int *has_view, uint64_t *source_size) {
    *out = (VkTexImage){0}; *view = (view_t){0}; *has_view = 0; *source_size = 0;
    lock();
    const VkTexImage *img = NULL;
    int historical=vk_texture_registration_image_locked(id,&img,view,has_view,source_size);
    if (historical) {
        if (historical>0) *out=*img;
        unlock();
        return historical>0;
    }
    id = vk_texture_pool_slot_locked(vk_exec_texture_pool(), id);
    img = vk_texture_by_id_locked(id, view, has_view);
    if (img && img->skip && exact) img = vk_texture_exact_by_id_locked(id, view, has_view);
    int result = tex_deferred ? -1 : img && img->image && !img->gone ? 1 : 0;
    if (result == 1) {
        Tex *e = (Tex *)img;
        if (from_storage(e) && !e->pub.gpu_owned && (!e->uploaded || e->up_retry)) result = 0;
        else {
            *out = *img; *source_size = e->t.L.size;
            touch(e);
            // Preserve the exact read instance through this scene without converting it to writable ownership.
            // Nonmaterial images retain the backend's recording-fence deferral, as in writable capture below.
            vk_texture_use_images(&img->image, 1);
        }
    }
    unlock();
    return result;
}

struct VkTextureStorageTarget {
    TexKey key, registration_key;
    RcRegistryPosition read;
    VkImage image;
    VkMemoryImageHold *hold;
    const tex_t *host_pin;
    uint64_t host_layout;
    uint64_t pool, registration, serial, revision, registration_serial, size;
    int logical, native, has_view;
    view_t view;
    VkImageSubresourceRange volume_mip;
    VkTextureBoundRelocation *bound_plan;
    uint8_t bound_relocated;
    uint32_t mapping_count;
    RcInterval mapping[];
};

static int storage_target_shape(const Tex *e) {
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkTextureAliasLayout layout;
    return e && !e->pin_owned && !e->material && !e->pub.mirrored && !e->pub.skip &&
        (e->pub.type == VK_IMAGE_TYPE_2D || storage_volume_shape(e)) && e->pub.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
        (e->pub.usage & usage) == usage && nvn_gpu_only(e->pub.addr) && image_alias_material_layout(e, &layout);
}

static int storage_target_volume_view(const Tex *entry, const view_t *view, int has_view, VkImageSubresourceRange *range) {
    if (entry->pub.type != VK_IMAGE_TYPE_3D) return 1;
    if (has_view && (view->set_layers || view->set_dsmode ||
        (view->set_target && view->target != NVN_TEXTURE_TARGET_3D) ||
        (view->set_format && view->format != entry->t.d.format))) return 0;
    const uint32_t mip = has_view && view->set_levels ? view->base_level : 0;
    *range = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, 0, 1};
    return storage_volume_mip(&entry->pub, range);
}

static int storage_target_identity_current(const Tex *e) {
    return e && !e->released && !e->retiring && !e->superseded && !e->overwritten && !e->pub.gone && e->pub.image;
}

// The initialized ordinary image contains its own native texels. The host
// backing is its write and visibility obligation, not a GPU raw recipe.
static int storage_host_initialized(const Tex *entry, RcRegistryPosition read) {
    if (!entry->host_storage_init || !entry->sample_general_revision) return 0;
    // Ordinary replay flushes this exact preceding upload before handing off the
    // part (including a split part). This is ordering, not transfer completion.
    if (entry->sample_general_upload)
        return entry->sample_general_upload <= vk_upload_dependency();
    const RcRegistryPosition initialized = entry->sample_general_inline;
    const TextureUsePartDisposition *part = entry->host_storage_init_part;
    if (!part || !rc_registry_position_valid(initialized) || rc_registry_position_compare(initialized, read) >= 0)
        return 0;
    const uint32_t state = __atomic_load_n(&part->handover, __ATOMIC_ACQUIRE);
    if (state == TEXTURE_BATCH_HANDED) return 1;
    if (state != TEXTURE_BATCH_RECORDING || initialized.scene != read.scene) return 0;
    const TextureUseBatch *active = texture_use_active(read.scene, 0);
    return active && active->part == part;
}

static const RcInterval *storage_host_mapping(const Tex *entry, uint32_t *count) {
    *count = 0;
    if (!entry->alloc || entry->material || entry->bound_to || entry->pub.bound || entry->pin_detached ||
        entry->pending_write || entry->image_device_count || entry->image_private_mapping_count ||
        !mem_backing_current(entry->image_host_backing)) return NULL;
    return mem_backing_intervals(entry->image_host_backing, count);
}

static int storage_host_shape(const Tex *entry, const view_t *view, int has_view, VkImageSubresourceRange *plane) {
    const VkTexImage *image = &entry->pub;
    const nvn_texdesc *desc = &entry->t.d;
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (image->aspect != VK_IMAGE_ASPECT_COLOR_BIT || image->format != entry->f.ideal ||
        image->format != entry->f.vk || entry->f.expand_rgb || entry->f.astc_bw || format_compressed(image->format) ||
        image->skip || image->block_views || image->scale > 1 || image->samples != 1 || image->layers != 1 ||
        image->preserve_pool_bytes || image->fb_learned || (image->usage & usage) != usage ||
        !image->width || !image->height || !image->levels || nvn_tex_is_linear(desc)) return 0;
    if (image->type == VK_IMAGE_TYPE_3D)
        return storage_volume_shape(entry) && storage_target_volume_view(entry, view, has_view, plane);
    if (image->type != VK_IMAGE_TYPE_2D || image->view_type != VK_IMAGE_VIEW_TYPE_2D ||
        desc->target != NVN_TEXTURE_TARGET_2D || image->depth != 1 || entry->t.L.layers != 1 ||
        image->width != (uint32_t)desc->width || image->height != (uint32_t)desc->height ||
        image->levels != (uint32_t)desc->levels) return 0;
    if (has_view && (view->set_dsmode || (view->set_target && view->target != desc->target) ||
        (view->set_format && view->format != desc->format) ||
        (view->set_layers && (view->min_layer || view->nlayers > 1)))) return 0;
    const uint32_t mip = has_view && view->set_levels ? view->base_level : 0;
    if (mip >= image->levels) return 0;
    *plane = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, 0, 1};
    return 1;
}

static int storage_host_planes_current(const Tex *entry, const VkTextureStorageTarget *target,
    const VkImageSubresourceRange *planes) {
    VkImageSubresourceRange current = {0};
    return target->host_layout && target->host_layout == entry->sample_general_revision &&
        storage_host_initialized(entry, target->read) &&
        storage_host_shape(entry, &target->view, target->has_view, &current) && planes &&
        !memcmp(planes, &current, sizeof current);
}

static const char *storage_target_shape_refusal(const Tex *entry) {
    if (entry->pin_owned) return "storage-target-pinned";
    if (entry->material) return "storage-target-material";
    if (entry->bound_to || entry->pub.bound) return "storage-target-bound";
    return storage_target_shape(entry) ? NULL : "storage-target-layout";
}

static int write_target_storage_current_locked(const VkTextureWriteTarget *target) {
    const TextureWriteStorageSelection *choice = &target->storage;
    Tex *entry = target->entry;
    if (choice->pool != vk_exec_texture_pool() || rc_registry_position_compare(choice->read, vk_exec_resource_position()) ||
        !storage_target_identity_current(entry) || entry->pin_detached || entry->pub.image != target->selected ||
        !mem_backing_current(entry->image_host_backing)) return 0;
    const TextureRegistration *history;
    int native;
    if (texture_registration_resolve(choice->logical, &history, &native) != VK_TEXTURE_REGISTRATION_CURRENT ||
        native != choice->native) return 0;
    TexSlot *slot = &tslots[native];
    const TextureRegistration *record = slot->registration;
    if (!record || slot->finalized || record->handle.id != choice->registration ||
        record->descriptor.serial != entry->t.serial || record->descriptor.L.size != entry->t.L.size) return 0;
    TexKey key;
    make_key(&record->descriptor, &key);
    if (memcmp(&key, &entry->key, sizeof key) || nvn_hm_get(&by_key, &key) != entry) return 0;
    if (target->source_use.instance && (!source_mapping_domain_current(entry) ||
        !source_permission_at(entry, choice->read, NULL))) return 0;
    if (target->cpu_seed && (!source_mapping_domain_current(entry) ||
        !rc_registry_source_proofs_current(rc_registry_runtime(), target->cpu_seed->proofs,
                                          target->cpu_seed->proof_count, choice->read))) return 0;
    Tex *owned = texture_registration_source(slot);
    // Adoption changes the placement and bumps this slot's cache generation under the texture lock.
    // Later use in the same operation keeps the already-adopted entry and validates the retained view.
    Tex *current = entry->pending_write == target ? texture_binding_entry(slot, native) : (owned ? owned : slot->ce);
    if (current != entry) return 0;
    view_t view;
    int has_view;
    const TextureSlotSelection selection = {.slot = slot, .entry = entry, .associated = owned != NULL};
    texture_slot_selected_view(&selection, &view, &has_view);
    return has_view == choice->has_view && (!has_view || !memcmp(&view, &choice->view, offsetof(view_t, pad1)));
}

// The caller has already made the only logical slot selection. A private replacement is legal only
// when the current physical image can supply all of its earlier meaningful contents.
static int storage_target_capture_bound_locked(int logical, int native, const TextureRegistration *record,
    const TextureSlotSelection *selected, const TexKey *registration_key, const view_t *view, int has_view,
    VkTextureStorageTarget **out, const char **reason) {
    const RcRegistryPosition read = vk_exec_resource_position();
    Tex *entry = selected->entry;
    const VkTexImage *image = &entry->pub;
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    *reason = "storage-target-bound-layout";
    if (!entry->bound_to || !image->bound || !nvn_gpu_only(image->addr) || !storage_target_identity_current(entry) ||
        entry->pin_owned || entry->material || image->mirrored || image->skip || image->fb_learned ||
        image->aspect != VK_IMAGE_ASPECT_COLOR_BIT || (image->usage & usage) != usage ||
        (image->type != VK_IMAGE_TYPE_2D && image->type != VK_IMAGE_TYPE_3D))
        return VK_TEXTURE_STORAGE_CAPTURE_UNSUPPORTED;
    VkImageSubresourceRange volume_mip = {0};
    if (!storage_target_volume_view(entry, view, has_view, &volume_mip) ||
        (image->type == VK_IMAGE_TYPE_3D && (image->view_type != VK_IMAGE_VIEW_TYPE_3D ||
         entry->t.d.target != NVN_TEXTURE_TARGET_3D || nvn_tex_is_linear(&entry->t.d) ||
         image->depth != entry->t.d.depth || image->layers != 1 || entry->t.L.layers != 1)))
        return VK_TEXTURE_STORAGE_CAPTURE_UNSUPPORTED;

    *reason = "storage-target-bound-original-contents";
    const uint32_t count = entry->image_device_count;
    if (!entry->bound_alias_whole || !count || count != entry->image_mapped_hold_count ||
        entry->image_device_size != entry->t.L.size)
        return VK_TEXTURE_STORAGE_CAPTURE_UNSUPPORTED;
    *reason = "storage-target-bound-placement";
    if (selected->slot->ce != entry || texture_binding_entry(selected->slot, native) != entry ||
        nvn_hm_get(&by_key, &entry->key) != entry ||
        !image_alias_guest_mapping_current(image->addr, entry->t.L.size, entry->image_device_intervals, count))
        return VK_TEXTURE_STORAGE_CAPTURE_INVALIDATED;

    *reason = "storage-target-bound-capacity";
    if ((size_t)count > (SIZE_MAX - sizeof(VkTextureStorageTarget)) / sizeof(RcInterval))
        return VK_TEXTURE_STORAGE_CAPTURE_INVALIDATED;
    VkTextureStorageTarget *target = calloc(1, sizeof *target + count * sizeof *target->mapping);
    VkTextureBoundRelocation *plan = calloc(1, sizeof *plan);
    if (!target || !plan) {
        free(target);
        free(plan);
        return VK_TEXTURE_STORAGE_CAPTURE_INVALIDATED;
    }
    plan->read = read;
    plan->destination = image->addr;
    plan->destination_size = entry->t.L.size;
    plan->owners = plan->count = 1;
    plan->destination_count = count;
    plan->destination_intervals = malloc(count * sizeof *plan->destination_intervals);
    if (plan->destination_intervals)
        memcpy(plan->destination_intervals, entry->image_device_intervals, count * sizeof *plan->destination_intervals);
    if (!plan->destination_intervals || !bound_relocation_capture_one(&plan->images[0], entry) ||
        !bound_relocation_current_locked(plan)) {
        bound_relocation_release(plan);
        free(target);
        *reason = "storage-target-bound-producer-unavailable";
        return VK_TEXTURE_STORAGE_CAPTURE_INVALIDATED;
    }
    *target = (VkTextureStorageTarget){.key = entry->key, .registration_key = *registration_key,
        .read = read, .image = image->image, .hold = vk_mem_image_hold(image->image), .pool = vk_exec_texture_pool(),
        .registration = record->handle.id, .serial = entry->t.serial, .revision = entry->content_revision,
        .registration_serial = record->descriptor.serial, .size = record->descriptor.L.size,
        .logical = logical, .native = native, .has_view = has_view, .view = *view, .volume_mip = volume_mip,
        .bound_plan = plan, .mapping_count = count};
    if (!target->hold) {
        bound_relocation_release(plan);
        free(target);
        return VK_TEXTURE_STORAGE_CAPTURE_INVALIDATED;
    }
    memcpy(target->mapping, entry->image_device_intervals, count * sizeof *target->mapping);
    *out = target;
    *reason = NULL;
    return VK_TEXTURE_STORAGE_CAPTURE_BOUND;
}

typedef struct {
    RcRegistryPosition read;
    uint64_t pool, registration, serial;
    VkImage image;
    int logical;
} TextureStorageRefusalKey;

typedef struct {
    TextureStorageRefusalKey key;
    VkTexImage image;
    uint64_t registration_serial, registration_addr, registration_bytes, bytes, revision;
    int native, associated, has_view, key_relation, material, pinned, detached, pending, bound;
    int uploaded, released, retiring, superseded, overwritten, host_init;
    const char *refresh_stage, *refresh_state;
    VkTextureSampleRefusal refresh_source;
    uint64_t effective_registration, effective_serial, effective_revision;
    VkImage effective_image, returned_image;
    view_t effective_descriptor_view;
    int returned_selected, effective, effective_view, effective_key_relation, effective_material, effective_uploaded,
        effective_gpu_owned, effective_host_init;
} TextureStorageRefusal;

static int storage_trace_key_relation(const TexKey *registration, const TexKey *selected) {
    if (!memcmp(registration, selected, sizeof *registration)) return 1;
    return same_but_swizzle(registration, selected) ? 2 : 0;
}

static void storage_trace_refresh_result(TextureStorageRefusal *trace, const char *stage,
    const VkTexImage *expected, const VkTexImage *refreshed, int deferred) {
    trace->refresh_stage = stage;
    trace->returned_selected = !deferred && refreshed && refreshed == expected;
    trace->refresh_state = deferred ? "deferred" : !refreshed ? "refused" :
        refreshed != expected ? "different-entry" : "returned";
}

static void storage_trace_effective(TextureStorageRefusal *trace, uint64_t registration, const TexKey *key,
    const Tex *entry, const view_t *view, int has_view) {
    trace->effective = 1;
    trace->effective_registration = registration;
    trace->effective_serial = entry->t.serial;
    trace->effective_revision = entry->content_revision;
    trace->effective_image = entry->pub.image;
    trace->effective_view = has_view;
    if (has_view) trace->effective_descriptor_view = *view;
    trace->effective_key_relation = storage_trace_key_relation(key, &entry->key);
    trace->effective_material = !!entry->material;
    trace->effective_uploaded = entry->uploaded;
    trace->effective_gpu_owned = entry->pub.gpu_owned;
    trace->effective_host_init = entry->host_storage_init;
}

// The texture lock protects deduplication, including repeated attempts at the same original read.
static void storage_target_trace_refusal(const TextureStorageRefusal *t, int result, const char *reason) {
    static TextureStorageRefusalKey seen[128];
    static unsigned count;
    if (count == sizeof seen / sizeof *seen) return;
    const TextureStorageRefusalKey *key = &t->key;
    for (unsigned i = 0; i < count; ++i) {
        const TextureStorageRefusalKey *prior = &seen[i];
        if (!rc_registry_position_compare(prior->read, key->read) && prior->pool == key->pool &&
            prior->logical == key->logical && prior->registration == key->registration &&
            prior->serial == key->serial && prior->image == key->image) return;
    }
    seen[count++] = *key;
    const VkTexImage *image = &t->image;
    rt_log("vk: selected storage refusal read=%llu/%llu output=%llu/%llu unissued=1 status=%d reason=%s "
           "pool=%#llx logical=%d native-slot=%d registration=%llu registration-serial=%llu "
           "registration-addr=%#llx registration-bytes=%#llx selected-serial=%llu key-relation=%d "
           "associated=%d has-view=%d image=%p addr=%#llx bytes=%#llx extent=%ux%ux%u type=%u format=%u "
           "usage=%#x aspect=%#x mips=%u layers=%u samples=%u scale=%u revision=%llu "
           "bound=%d mirrored=%d material=%d pinned=%d detached=%d pending=%d host-init=%d "
           "uploaded=%d gpu-owned=%d gone=%d released=%d retiring=%d superseded=%d overwritten=%d "
           "refresh-stage=%s refresh-state=%s refresh-source=%s refresh-source-recorded=%u refresh-result=%d "
            "refresh-image=%p returned-image=%p effective=%d effective-registration=%llu effective-serial=%llu "
           "effective-image=%p effective-revision=%llu effective-has-view=%d effective-key-relation=%d "
           "effective-material=%d effective-uploaded=%d effective-gpu-owned=%d effective-host-init=%d "
           "effective-view-mips=%u/%u/%u effective-view-layers=%u/%u/%u effective-view-format=%u/%u",
           (unsigned long long)key->read.scene, (unsigned long long)key->read.ordinal,
           (unsigned long long)key->read.scene, (unsigned long long)(key->read.ordinal | 1), result, reason,
           (unsigned long long)key->pool, key->logical, t->native, (unsigned long long)key->registration,
           (unsigned long long)t->registration_serial, (unsigned long long)t->registration_addr,
           (unsigned long long)t->registration_bytes, (unsigned long long)key->serial, t->key_relation,
           t->associated, t->has_view, (void *)key->image, (unsigned long long)image->addr,
           (unsigned long long)t->bytes, image->width, image->height, image->depth, (unsigned)image->type,
           (unsigned)image->format, image->usage, image->aspect, image->levels, image->layers, image->samples,
           image->scale, (unsigned long long)t->revision, t->bound, image->mirrored, t->material, t->pinned,
           t->detached, t->pending, t->host_init, t->uploaded, image->gpu_owned, image->gone, t->released,
           t->retiring, t->superseded, t->overwritten, t->refresh_stage ? t->refresh_stage : "none",
           t->refresh_state ? t->refresh_state : "not-attempted", t->refresh_source.stage ? t->refresh_source.stage : "none",
           (unsigned)t->refresh_source.recorded, t->refresh_source.result, (void *)t->refresh_source.image,
           (void *)t->returned_image, t->effective, (unsigned long long)t->effective_registration,
           (unsigned long long)t->effective_serial,
           (void *)t->effective_image, (unsigned long long)t->effective_revision, t->effective_view,
           t->effective_key_relation, t->effective_material, t->effective_uploaded, t->effective_gpu_owned,
           t->effective_host_init, t->effective_descriptor_view.set_levels, t->effective_descriptor_view.base_level,
           t->effective_descriptor_view.nlevels, t->effective_descriptor_view.set_layers,
           t->effective_descriptor_view.min_layer, t->effective_descriptor_view.nlayers,
           t->effective_descriptor_view.set_format, t->effective_descriptor_view.format);
}

int vk_texture_effect_storage_capture(int logical, int exact, VkTexImage *out, view_t *view, int *has_view,
    uint64_t *size, VkTextureStorageTarget **held, VkTextureWriteTarget **material, int allow_bound, const char **reason) {
    if (reason) *reason = "storage-target-order";
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!held || *held || (material && *material) || !rc_registry_position_valid(read) || (read.ordinal & 1))
        return VK_TEXTURE_STORAGE_CAPTURE_INVALIDATED;
    lock();
    const TextureRegistration *history;
    int native;
    const uint64_t pool = vk_exec_texture_pool();
    const int status = texture_registration_resolve(logical, &history, &native);
    TexSlot *slot = status == VK_TEXTURE_REGISTRATION_CURRENT && native >= 0 ? &tslots[native] : NULL;
    const TextureRegistration *record = slot && !slot->finalized ? slot->registration : NULL;
    int result = VK_TEXTURE_STORAGE_CAPTURE_ABSENT;
    const char *why = "storage-target-absent-registration";
    TextureStorageRefusal trace;
    int trace_selected = 0;
    if (status == VK_TEXTURE_REGISTRATION_EXACT || status == VK_TEXTURE_REGISTRATION_GONE) {
        result = VK_TEXTURE_STORAGE_CAPTURE_UNSUPPORTED;
        why = "storage-target-historical-registration";
        goto done;
    }
    if (!record || !record->descriptor.mem || !record->descriptor.serial || !record->descriptor.L.size) goto done;

    const uint64_t registration = record->handle.id;
    const uint64_t registration_serial = record->descriptor.serial, registration_bytes = record->descriptor.L.size;
    const int gpu_only = nvn_gpu_only((uintptr_t)record->descriptor.mem);
    TexKey registration_key;
    make_key(&record->descriptor, &registration_key);
    const TextureSlotSelection selected = texture_storage_select_locked(native, exact,
        gpu_only ? TEX_PRIVATE_STORAGE_OUTPUT : 0, 0, view, has_view);
    Tex *entry = selected.entry;
    if (allow_bound && reason && entry && resource_effects_image_trace_enabled()) {
        trace_selected = 1;
        trace = (TextureStorageRefusal){
            .key = {read, pool, registration, entry->t.serial, entry->pub.image, logical}, .image = entry->pub,
            .registration_serial = registration_serial, .registration_addr = registration_key.addr,
            .registration_bytes = registration_bytes, .bytes = entry->t.L.size, .revision = entry->content_revision,
            .native = native, .associated = selected.associated, .has_view = *has_view,
            .key_relation = storage_trace_key_relation(&registration_key, &entry->key),
            .material = !!entry->material, .pinned = entry->pin_owned, .detached = entry->pin_detached,
            .pending = entry->pending_write != NULL, .bound = entry->bound_to || entry->pub.bound,
            .uploaded = entry->uploaded, .released = entry->released, .retiring = entry->retiring,
            .superseded = entry->superseded, .overwritten = entry->overwritten, .host_init = entry->host_storage_init};
    }
    if (tex_deferred || slot->finalized || slot->registration != record || slot->registration->handle.id != registration) {
        result = VK_TEXTURE_STORAGE_CAPTURE_INVALIDATED;
        why = tex_deferred ? "storage-target-deferred" : "storage-target-registration-changed";
        goto done;
    }
    // Cold mirrored storage can acquire an immutable resident material through ordinary preparation.
    // Complete that work on the already selected registration before choosing its writable owner.
    if (!gpu_only && material && entry && entry->pub.mirrored && !entry->pub.gpu_owned && !entry->material &&
        !entry->pin_owned && !entry->pending_write && !entry->pin_detached && !entry->bound_to && !entry->pub.bound &&
        entry->pub.type == VK_IMAGE_TYPE_2D && (entry->pub.usage & VK_IMAGE_USAGE_STORAGE_BIT) &&
        entry->t.serial == record->descriptor.serial && entry->t.L.size == record->descriptor.L.size &&
        !memcmp(&entry->key, &registration_key, sizeof registration_key)) {
        result = VK_TEXTURE_STORAGE_CAPTURE_INVALIDATED;
        why = "storage-target-host-refresh";
        const VkTexImage *expected = &entry->pub;
        const VkTexImage *refreshed = texture_slot_refresh_locked(selected, view, has_view, NULL,
            trace_selected ? &trace.refresh_source : NULL);
        if (trace_selected) storage_trace_refresh_result(&trace, "mirrored-prep", expected, refreshed, tex_deferred);
        if (refreshed != expected || tex_deferred || slot->registration != record || slot->finalized ||
            record->handle.id != registration || !storage_target_identity_current(entry) ||
            texture_binding_entry(slot, native) != entry || nvn_hm_get(&by_key, &registration_key) != entry) goto done;
        if (trace_selected) storage_trace_effective(&trace, registration, &registration_key, entry, view, *has_view);
    }
    const int host_private = !gpu_only && entry && !entry->material;
    if (!gpu_only && material && entry && entry->pub.mirrored && entry->material) {
        result = VK_TEXTURE_STORAGE_CAPTURE_UNSUPPORTED;
        why = "storage-target-material-bound";
        if (entry->bound_to || entry->pub.bound || entry->image_device_count || entry->image_private_mapping_count) goto done;
        why = "storage-target-material-pinned";
        if (entry->pin_owned) goto done;
        why = "storage-target-material-cold";
        if (!entry->pub.image || !entry->uploaded || entry->up_retry) goto done;
        why = "storage-target-material-identity";
        if (record->descriptor.serial != entry->t.serial || record->descriptor.L.size != entry->t.L.size ||
            memcmp(&registration_key, &entry->key, sizeof registration_key)) goto done;
        why = "storage-target-material-view";
        if (*has_view && (view->set_dsmode || (view->set_format && view->format != entry->t.d.format))) goto done;
        why = "storage-target-material-shape";
        if (!(entry->pub.usage & VK_IMAGE_USAGE_STORAGE_BIT) || !write_target_material_candidate(entry, 0)) goto done;
        result = VK_TEXTURE_STORAGE_CAPTURE_INVALIDATED;
        why = "storage-target-material-placement";
        if (!storage_target_identity_current(entry) || texture_binding_entry(slot, native) != entry ||
            nvn_hm_get(&by_key, &registration_key) != entry || !mem_backing_current(entry->image_host_backing)) goto done;
        const tex_t *pin = nvn_texture_pin_acquire(&record->descriptor);
        VkTextureWriteTarget *target = NULL;
        const int captured = write_target_capture(pin, &entry->pub, &target, 1, entry);
        nvn_texture_pin_release(pin);
        if (captured != 1) {
            result = captured < 0 ? VK_TEXTURE_STORAGE_CAPTURE_INVALIDATED : VK_TEXTURE_STORAGE_CAPTURE_UNSUPPORTED;
            why = "storage-target-material-source";
            goto done;
        }
        target->storage = (TextureWriteStorageSelection){.read = read, .pool = pool, .registration = registration,
            .logical = logical, .native = native, .has_view = *has_view, .view = *view};
        if (!write_target_current_locked(target)) {
            vk_texture_write_target_cancel(target);
            goto done;
        }
        *out = entry->pub;
        *size = entry->t.L.size;
        *material = target;
        result = VK_TEXTURE_STORAGE_CAPTURE_COW;
        why = NULL;
        goto done;
    }
    if (!entry || !entry->pub.image) {
        VkMemSpan backing;
        if (gpu_only && vk_mem_lookup(registration_key.addr, record->descriptor.L.size, &backing)) {
            result = VK_TEXTURE_STORAGE_CAPTURE_INVALIDATED;
            why = "storage-target-placement-unavailable";
        } else why = "storage-target-absent-placement";
        goto done;
    }
    result = VK_TEXTURE_STORAGE_CAPTURE_UNSUPPORTED;
    why = "storage-target-source-class";
    if (!gpu_only && !host_private) goto done;
    why = "storage-target-ambiguous-alias";
    if (!same_but_swizzle(&registration_key, &entry->key) || entry->t.L.size != record->descriptor.L.size ||
        (entry->t.serial != record->descriptor.serial && (host_private || selected.associated))) goto done;
    if (allow_bound && gpu_only && (entry->bound_to || entry->pub.bound)) {
        result = storage_target_capture_bound_locked(logical, native, record, &selected, &registration_key,
                                                     view, *has_view, held, &why);
        if (result == VK_TEXTURE_STORAGE_CAPTURE_BOUND) {
            *out = entry->pub;
            *size = entry->t.L.size;
        }
        goto done;
    }

    VkImageSubresourceRange volume_mip = {0};
    if (host_private) {
        const int adopted = entry->pin_owned && entry->host_storage_init == HOST_STORAGE_COW;
        why = "storage-target-host-private-class";
        if ((!adopted && (entry->pin_owned || entry->pub.mirrored)) || entry->pending_write ||
            entry->pin_detached || entry->bound_to || entry->pub.bound) goto done;
        why = "storage-target-host-private-view";
        VkImageSubresourceRange plane = {0};
        if (!storage_host_shape(entry, view, *has_view, &plane)) goto done;
        if (entry->pub.type == VK_IMAGE_TYPE_3D) volume_mip = plane;
        if (from_storage(entry) && !entry->pub.gpu_owned) {
            // Preserve the original ordinary binding's CPU-backed refresh. Full native initialization
            // is independent of whether this read also updates the image with current guest content.
            result = VK_TEXTURE_STORAGE_CAPTURE_INVALIDATED;
            why = "storage-target-host-private-refresh";
            const VkTexImage *expected = &entry->pub;
            const VkTexImage *refreshed = texture_slot_refresh_locked(selected, view, has_view, NULL,
                trace_selected ? &trace.refresh_source : NULL);
            if (trace_selected) storage_trace_refresh_result(&trace, "host-private", expected, refreshed, tex_deferred);
            if (!refreshed || tex_deferred || slot->registration != record || slot->finalized ||
                record->handle.id != registration) goto done;
            if (trace_selected && trace.returned_selected) trace.returned_image = refreshed->image;
            result = VK_TEXTURE_STORAGE_CAPTURE_UNSUPPORTED;
        }
        why = "storage-target-host-private-initialization";
        if (!storage_host_initialized(entry, read)) goto done;
    } else {
        why = storage_target_shape_refusal(entry);
        if (why) goto done;
        why = "storage-target-view";
        if (!storage_target_volume_view(entry, view, *has_view, &volume_mip)) goto done;
    }

    result = VK_TEXTURE_STORAGE_CAPTURE_INVALIDATED;
    why = "storage-target-placement-changed";
    if (!storage_target_identity_current(entry) || nvn_hm_get(&by_key, &entry->key) != entry) goto done;
    uint32_t count = entry->image_private_mapping_count;
    const RcInterval *mapping = entry->image_private_mapping;
    if (host_private) {
        mapping = storage_host_mapping(entry, &count);
        if (!mapping || !count) goto done;
    } else if (!image_alias_placement_current(entry)) goto done;
    if (texture_binding_entry(slot, native) != entry) goto done;
    if (trace_selected && trace.returned_selected && !trace.effective)
        storage_trace_effective(&trace, registration, &registration_key, entry, view, *has_view);
    why = "storage-target-capacity";
    if ((size_t)count > (SIZE_MAX - sizeof(VkTextureStorageTarget)) / sizeof(RcInterval)) goto done;
    VkTextureStorageTarget *target = malloc(sizeof *target + count * sizeof *target->mapping);
    if (!target) goto done;
    const tex_t *pin = host_private && entry->pin_owned ?
        nvn_texture_pin_retain_attachment(entry->t.serial, entry) : NULL;
    if (host_private && entry->pin_owned && !pin) {
        free(target);
        why = "storage-target-host-private-pin";
        goto done;
    }
    *target = (VkTextureStorageTarget){.key = entry->key, .registration_key = registration_key,
        .read = read, .image = entry->pub.image, .hold = vk_mem_image_hold(entry->pub.image), .pool = pool,
        .registration = registration, .serial = entry->t.serial, .revision = entry->content_revision,
        .host_pin = pin, .host_layout = host_private ? entry->sample_general_revision : 0,
        .registration_serial = record->descriptor.serial, .size = record->descriptor.L.size,
        .logical = logical, .native = native, .has_view = *has_view, .view = *view,
        .volume_mip = volume_mip, .mapping_count = count};
    memcpy(target->mapping, mapping, count * sizeof *target->mapping);
    *out = entry->pub;
    *size = target->size;
    *held = target;
    result = VK_TEXTURE_STORAGE_CAPTURE_READY;
    why = NULL;
done:
    if (result < 0 && why && trace_selected) storage_target_trace_refusal(&trace, result, why);
    if (reason) *reason = why;
    unlock();
    return result;
}

int vk_texture_effect_independent_storage(int logical, int exact, VkTexImage *out, view_t *view, int *has_view,
    uint64_t *size, VkTextureStorageTarget **held, const char **reason) {
    return vk_texture_effect_storage_capture(logical, exact, out, view, has_view, size, held, NULL, 0, reason);
}

static TexSlot *storage_target_registration_locked(const VkTextureStorageTarget *target) {
    if (!target || target->pool != vk_exec_texture_pool() ||
        rc_registry_position_compare(target->read, vk_exec_resource_position()) || vk_mem_image_hold_retired(target->hold))
        return NULL;
    const TextureRegistration *history;
    int native;
    if (texture_registration_resolve(target->logical, &history, &native) != VK_TEXTURE_REGISTRATION_CURRENT ||
        native != target->native) return NULL;
    TexSlot *slot = &tslots[native];
    const TextureRegistration *record = slot->registration;
    if (!record || slot->finalized || record->handle.id != target->registration ||
        record->descriptor.serial != target->registration_serial || record->descriptor.L.size != target->size) return NULL;
    TexKey registration_key;
    make_key(&record->descriptor, &registration_key);
    if (memcmp(&registration_key, &target->registration_key, sizeof registration_key)) return NULL;
    return slot;
}

static Tex *storage_target_current_locked(const VkTextureStorageTarget *target, int issued) {
    TexSlot *slot = storage_target_registration_locked(target);
    if (!slot || target->bound_plan) return NULL;
    Tex *owned = texture_registration_source(slot);
    // A checked relocation changes only the physical image; another prepared member may also bump its
    // cache bucket after issue. In either case this receipt still requires the originally selected entry.
    Tex *entry = issued || target->bound_relocated ? (owned ? owned : slot->ce) :
        texture_binding_entry(slot, target->native);
    if (!storage_target_identity_current(entry) || nvn_hm_get(&by_key, &target->key) != entry ||
        entry->pub.image != target->image || entry->t.serial != target->serial || entry->t.L.size != target->size ||
        entry->content_revision != target->revision ||
        !same_but_swizzle(&target->registration_key, &entry->key) || (owned && target->serial != target->registration_serial))
        return NULL;
    uint32_t count = entry->image_private_mapping_count;
    const RcInterval *mapping = entry->image_private_mapping;
    if (target->host_layout) {
        mapping = storage_host_mapping(entry, &count);
        if (!mapping || entry->sample_general_revision != target->host_layout ||
            (!!target->host_pin != !!entry->pin_owned) ||
            (target->host_pin && nvn_texture_pin_attachment(target->host_pin) != entry)) return NULL;
    } else if (!image_alias_guest_mapping_current(entry->pub.addr, target->size, target->mapping, target->mapping_count))
        return NULL;
    if (count != target->mapping_count) return NULL;
    view_t view;
    int has_view;
    const TextureSlotSelection selected = {.slot = slot, .entry = entry, .associated = owned != NULL};
    texture_slot_selected_view(&selected, &view, &has_view);
    if (has_view != target->has_view || (has_view && memcmp(&view, &target->view, offsetof(view_t, pad1)))) return NULL;
    for (uint32_t i = 0; i < target->mapping_count; ++i) {
        const RcInterval stored = target->mapping[i], current = mapping[i];
        if (stored.mapping != current.mapping || stored.address != current.address ||
            !rc_range_equal(stored.range, current.range)) return NULL;
    }
    return entry;
}

VkTextureBoundRelocation *vk_texture_storage_target_bound_plan(VkTextureStorageTarget *target) {
    return target ? target->bound_plan : NULL;
}

int vk_texture_storage_target_bound_commit(VkTextureStorageTarget *target, VkTexImage *out) {
    if (!target || !target->bound_plan || !out) return 0;
    lock();
    TexSlot *slot = storage_target_registration_locked(target);
    Tex *entry = slot ? texture_binding_entry(slot, target->native) : NULL;
    VkTextureBoundRelocation *plan = target->bound_plan;
    const TextureSlotSelection selected = {.slot = slot, .entry = entry,
        .associated = slot && texture_registration_source(slot) != NULL};
    int ready = storage_target_identity_current(entry) && slot->ce == entry &&
        entry->pub.image == target->image && entry->t.serial == target->serial &&
        entry->content_revision == target->revision && bound_relocation_current_locked(plan);
    if (ready) {
        view_t view;
        int has_view;
        texture_slot_selected_view(&selected, &view, &has_view);
        ready = has_view == target->has_view &&
            (!has_view || !memcmp(&view, &target->view, offsetof(view_t, pad1)));
    }
    if (ready) ready = vk_texture_bound_relocation_commit(plan);
    if (ready) {
        // The submitted clone is the same guest version at the same position. The old VkImage and its
        // physical-memory hold remain with any earlier recorded users. Only this prepared receipt moves.
        VkMemoryImageHold *hold = vk_mem_image_hold(entry->pub.image);
        vk_mem_image_release(target->hold);
        target->hold = hold;
        target->image = entry->pub.image;
        target->bound_plan = NULL;
        target->bound_relocated = 1;
        ready = hold && storage_target_current_locked(target, 0) == entry;
        if (ready) *out = entry->pub;
    } else plan = NULL;
    unlock();
    vk_texture_bound_relocation_cancel(plan);
    return ready;
}

int vk_texture_storage_target_current(const VkTextureStorageTarget *target) {
    lock();
    const int exact = storage_target_current_locked(target, 0) != NULL;
    unlock();
    return exact;
}

int vk_texture_storage_target_load_current(const VkTextureStorageTarget *target, const VkImageSubresourceRange *planes) {
    if (!planes) return 0;
    lock();
    Tex *entry = storage_target_current_locked(target, 0);
    const int current = entry && (target->host_layout ? storage_host_planes_current(entry, target, planes) :
        image_alias_load_current(entry, planes, target->read));
    unlock();
    return current;
}

int vk_texture_storage_targets_disjoint(const VkTextureStorageTarget *a, const VkTextureStorageTarget *b) {
    if (!a || !b || a == b) return 0;
    lock();
    const Tex *first = storage_target_current_locked(a, 0);
    const Tex *second = storage_target_current_locked(b, 0);
    int disjoint = first && second && first->pub.image != second->pub.image &&
        first->alloc && second->alloc && first->alloc != second->alloc && !first->bound_to && !second->bound_to;
    // Separate Vulkan placements can still write overlapping bytes through different guest mappings.
    for (uint32_t i = 0; disjoint && i < a->mapping_count; ++i) {
        const RcSourceRange left = a->mapping[i].range;
        disjoint = rc_range_valid(left);
        for (uint32_t j = 0; disjoint && j < b->mapping_count; ++j) {
            const RcSourceRange right = b->mapping[j].range;
            disjoint = rc_range_valid(right) && !rc_range_overlap(left, right);
        }
    }
    unlock();
    return disjoint;
}

int vk_texture_storage_target_disjoint_input(const VkTextureStorageTarget *target,
    const RcInterval *input, uint32_t input_count) {
    if (comparison_probe.enabled) {
        comparison_probe.output = !input || !input_count ? "independent-input-missing-before-current" : "independent-unvalidated";
        if (target) {
            comparison_probe.output_registration = target->registration;
            comparison_probe.output_requested_serial = target->registration_serial;
            comparison_probe.output_selected_serial = target->serial;
            comparison_probe.written = target->mapping;
            comparison_probe.written_count = target->mapping_count;
        }
    }
    if (!target || !input || !input_count) return 0;
    lock();
    const int current = storage_target_current_locked(target, 0) != NULL;
    int disjoint = current && target->mapping_count;
    if (comparison_probe.enabled) {
        comparison_probe.current = current;
        comparison_probe.output = !current ? "independent-stale" :
            !target->mapping_count ? "independent-vector-empty" : "independent-vector";
    }
    for (uint32_t i = 0; disjoint && i < target->mapping_count; ++i) {
        const RcSourceRange written = target->mapping[i].range;
        disjoint = rc_range_valid(written);
        if (comparison_probe.enabled && !disjoint) comparison_probe.output = "independent-invalid-output-range";
        for (uint32_t j = 0; disjoint && j < input_count; ++j) {
            disjoint = rc_range_valid(input[j].range) && !rc_range_overlap(written, input[j].range);
            if (comparison_probe.enabled && !disjoint) {
                comparison_probe.output = rc_range_valid(input[j].range) ? "independent-overlap" : "independent-invalid-input-range";
                comparison_probe.overlap_input = (int)j;
                comparison_probe.overlap_output = (int)i;
            }
        }
    }
    unlock();
    return disjoint;
}

VkImage vk_texture_storage_target_image(const VkTextureStorageTarget *target, const VkTextureAliasRead *seed) {
    if (!target) return VK_NULL_HANDLE;
    if (!seed) return target->image;
    if (target->host_layout || !seed->storage_seed || !seed->uploaded || seed->target_replaced ||
        __atomic_load_n(&seed->upload_canceled, __ATOMIC_ACQUIRE) || !seed->receiver ||
        seed->receiver->serial != target->serial || seed->storage_revision != target->revision ||
        (target->volume_mip.aspectMask && memcmp(&seed->load_planes, &target->volume_mip, sizeof target->volume_mip)) ||
        rc_registry_position_compare(seed->read, target->read) || memcmp(&seed->key, &target->key, sizeof target->key))
        return VK_NULL_HANDLE;
    if (seed->predecessor)
        return seed->predecessor == target->image && seed->allocation ? seed->result.image : VK_NULL_HANDLE;
    return seed->target_hold && seed->result.image == target->image ? target->image : VK_NULL_HANDLE;
}

int vk_texture_storage_target_declare(const VkTextureStorageTarget *target, const VkTextureAliasRead *seed,
    ResourceCommandEffects *effects) {
    const VkImage image = vk_texture_storage_target_image(target, seed);
    return image && vk_texture_storage_target_current(target) &&
        resource_effects_add_pinned_image(effects, (uint64_t)(uintptr_t)image, target->mapping,
                                         target->mapping_count) == RC_REGISTRY_OK;
}

int vk_texture_storage_target_use(const VkTextureStorageTarget *target, VkTextureAliasRead *seed, uint64_t fence) {
    Tex *entry = storage_target_current_locked(target, 0);
    const VkImage image = vk_texture_storage_target_image(target, seed);
    if (!entry || !image || fence != target->read.scene) return 0;
    if (target->host_layout) {
        if (!storage_host_initialized(entry, target->read)) return 0;
    } else if (!seed && target->volume_mip.aspectMask &&
               !image_alias_load_current(entry, &target->volume_mip, target->read)) return 0;
    TextureUseBatch *batch = texture_use_active(fence, 1);
    if (!batch) return 0;
    if (target->host_pin) texture_use_pin(entry, target->host_pin);
    else if (image == target->image)
        texture_native_use_batch(batch, &(TextureNativeUse){.hold = target->hold, .image = image});
    else
        texture_native_use_batch(batch, &(TextureNativeUse){.alias = seed, .image = image});
    resource_image_prepare_pinned((uint64_t)(uintptr_t)image, entry->pub.addr, entry->t.L.size,
                                  target->mapping, target->mapping_count, 0);
    return 1;
}

int vk_texture_storage_target_read_use(const VkTextureStorageTarget *target, const VkImageSubresourceRange *planes,
                                       uint64_t fence) {
    Tex *entry = storage_target_current_locked(target, 0);
    if (!entry || !planes || fence != target->read.scene || (target->volume_mip.aspectMask &&
        memcmp(planes, &target->volume_mip, sizeof *planes))) return 0;
    if (target->host_layout ? !storage_host_planes_current(entry, target, planes) :
        !image_alias_load_current(entry, planes, target->read)) return 0;
    TextureUseBatch *batch = texture_use_active(fence, 1);
    if (!batch) return 0;
    if (target->host_pin) texture_use_pin(entry, target->host_pin);
    else texture_native_use_batch(batch, &(TextureNativeUse){.hold = target->hold, .image = target->image});
    return 1;
}

static void image_alias_replacement_part_dispose(void *part, void *owner, int known_unhanded) {
    VkTextureAliasRead *seed = owner;
    if (known_unhanded) {
        lock();
        Tex *entry = nvn_hm_get(&by_key, &seed->key);
        // Keep the detached predecessor and its live readers. Invalidate only this unhanded allocation.
        // An independently published later image at the same key still owns its registration.
        if (entry && entry->pub.image == seed->result.image && entry->t.serial == seed->receiver->serial)
            destroy_tex(entry);
        unlock();
    }
    image_alias_release(seed);
    texture_use_part_release(part);
}

int vk_texture_storage_target_written(const VkTextureStorageTarget *target, VkTextureAliasRead *seed,
    const VkImageSubresourceRange *defined_planes) {
    Tex *entry = storage_target_current_locked(target, 1);
    const VkImage image = vk_texture_storage_target_image(target, seed);
    if (!entry || !image || (seed && (!defined_planes || memcmp(defined_planes, &seed->load_planes, sizeof *defined_planes))))
        return 0;
    if (target->host_layout) {
        if (!storage_host_planes_current(entry, target, defined_planes)) return 0;
        if (target->host_pin) explicit_written(entry);
        else {
            resource_image_written((uint64_t)(uintptr_t)image, entry->pub.addr);
            vk_texture_storage_bound_locked(&entry->pub);
        }
        return 1;
    }
    const int volume = target->volume_mip.aspectMask != 0;
    if (volume && (!defined_planes || memcmp(defined_planes, &target->volume_mip, sizeof *defined_planes))) return 0;
    if (image != target->image) {
        resource_effects_image_trace_details(NULL, (uint64_t)(uintptr_t)image,
            (ResourceImageTraceDetails){.replacement = 1});
        image_alias_promote_target_locked(seed, entry);
        // Unseeded planes remain with prior producers. Legacy whole-image binds must prove coverage
        // before using this placement.
        if (!image_alias_whole_range(&entry->pub, &seed->load_planes)) entry->pub.preserve_pool_bytes = 1;
        image_alias_replacement_record_part(seed, texture_use_active(target->read.scene, 0));
    }
    if (volume && !image_alias_whole_range(&entry->pub, defined_planes)) entry->pub.preserve_pool_bytes = 1;
    resource_image_written((uint64_t)(uintptr_t)image, entry->pub.addr);
    vk_texture_storage_bound_locked(&entry->pub);
    if (volume) {
        RcRegistryPosition output = target->read;
        output.ordinal |= 1;
        return image_alias_private_planes_written_locked(entry, defined_planes, output);
    }
    return !defined_planes || image_alias_planes_written_locked(entry, defined_planes);
}

void vk_texture_storage_target_release(VkTextureStorageTarget *target) {
    if (!target) return;
    vk_texture_bound_relocation_cancel(target->bound_plan);
    if (target->hold) vk_mem_image_release(target->hold);
    nvn_texture_pin_release(target->host_pin);
    free(target);
}

static int effect_image_retain_pin(Tex *e, VkPinnedTextureWrite *capture) {
    if (!capture || !e->pin_owned || !e->pub.image || e->pub.gone || !e->pub.gpu_owned || e->material) return 0;
    const tex_t *pin = nvn_texture_pin_retain_attachment(e->t.serial, e);
    if (!pin) rt_fatal("vk: selected storage image lost its recorded texture owner");
    *capture = (VkPinnedTextureWrite){pin, e->pub.image};
    return 1;
}

static VkTextureWriteTarget *write_plan_find(const VkTextureWritePlan *plan, uint64_t serial) {
    for (uint32_t i = 0; i < plan->count; i++) {
        VkTextureWriteTarget *owner = plan->targets[i];
        if (owner->pin->serial == serial && write_target_current_locked(owner)) return owner;
    }
    return NULL;
}

VkTextureStorageResult vk_texture_effect_ordered_image(int logical, int written, const VkTextureWritePlan *plan,
    VkTexImage *out, view_t *view, int *has_view, uint64_t *size, VkPinnedTextureWrite *pinned,
    VkTextureWriteTarget **target) {
    lock();
    const TextureRegistration *history;
    int native;
    int status = texture_registration_resolve(logical, &history, &native);
    TexSlot *slot = status == VK_TEXTURE_REGISTRATION_CURRENT && native >= 0 ? &tslots[native] : NULL;
    const TextureRegistration *record = slot ? slot->registration : NULL;
    VkTextureStorageResult result = VK_TEXTURE_STORAGE_GONE;
    const Tex *entry = NULL;
    if (record && record->descriptor.mem && record->descriptor.serial) {
        Tex *ready = !slot->finalized && slot->cgen == agen[sinfo[native] & 0xffff] ? slot->ce : NULL;
        if (ready && ready->t.serial == record->descriptor.serial && !ready->released && !ready->pin_detached &&
            mem_backing_current(ready->image_host_backing) && effect_image_retain_pin(ready, pinned)) {
            *out = ready->pub;
            *view = slot->cview;
            *has_view = slot->chas_view;
            *size = ready->t.L.size;
            result = VK_TEXTURE_STORAGE_PINNED;
        } else {
            *target = write_plan_find(plan, record->descriptor.serial);
            if (*target) {
                entry = (*target)->entry;
                result = VK_TEXTURE_STORAGE_TARGET;
            }
            if (!entry && written) {
                const tex_t *pin = nvn_texture_pin_acquire(&record->descriptor);
                const Tex *candidate = write_target_candidate(pin, 0);
                if (candidate && candidate->material && (candidate->pub.usage & VK_IMAGE_USAGE_STORAGE_BIT) &&
                    write_target_capture(pin, &candidate->pub, target, 1, NULL) > 0) {
                    entry = candidate;
                    result = VK_TEXTURE_STORAGE_NEW_TARGET;
                }
                nvn_texture_pin_release(pin);
            }
        }
    }
    if (entry) {
        *out = entry->pub;
        *view = record->view;
        *has_view = record->has_view;
        *size = record->descriptor.L.size;
    }
    unlock();
    return result;
}

int vk_texture_effect_ordered_sample(int logical, const VkTextureWritePlan *plan, VkTexImage *out, view_t *view,
                                    int *has_view, VkTextureWriteTarget **target, VkTexturePresentSource **hold) {
    lock();
    const TextureRegistration *history;
    const TextureUseNode *owner;
    int native;
    int status = texture_registration_resolve_owner(logical, &history, &native, &owner);
    const VkTexImage *image = NULL;
    if (status == VK_TEXTURE_REGISTRATION_EXACT) {
        *hold = texture_history_sample_retain(owner);
        if (*hold) {
            *out = history->exact;
            *view = history->exact_view;
            *has_view = history->has_exact_view;
        }
        unlock();
        return *hold != NULL;
    }
    if (status == VK_TEXTURE_REGISTRATION_CURRENT && native >= 0) {
        const TextureRegistration *record = tslots[native].registration;
        if (record) *target = write_plan_find(plan, record->descriptor.serial);
        if (*target) {
            *out = (*target)->entry->pub;
            *view = record->view;
            *has_view = record->has_view;
            unlock();
            return 1;
        }
        VkTextureSample sample;
        if (vk_texture_sample_query_locked(native, &sample) == VK_TEXTURE_SAMPLE_READY && sample.canonical) {
            int disjoint = 1;
            for (uint32_t i = 0; disjoint && i < plan->count; i++)
                disjoint = write_targets_disjoint(plan->targets[i]->entry, (const Tex *)sample.image);
            if (disjoint) {
                image = sample.image;
                *view = sample.view;
                *has_view = sample.has_view;
            }
        }
    }
    TextureMaterialInstance *instance = image ? content_use_image_find(image->image) : NULL;
    if (instance) {
        VkTexturePresentSource *source = calloc(1, sizeof *source);
        if (!source) rt_fatal("vk: exact storage peer sample capture allocation failed");
        if (texture_use_retain_instance(&source->material, instance, NULL) == RC_LIFETIME_OK) {
            *out = *image;
            *hold = source;
        } else free(source);
    }
    unlock();
    return *hold != NULL;
}

static void texture_color_blit_capture(const Tex *e, const view_t *view, int has_view, VkTextureColorBlitSource *out) {
    *out = (VkTextureColorBlitSource){.image = e->pub.image, .hold = vk_mem_image_hold(e->pub.image),
        .read = vk_exec_resource_position(), .address = e->pub.addr, .bytes = e->t.L.size, .serial = e->t.serial,
        .format = e->pub.format, .extent = {e->pub.width, e->pub.height}};
    VkTextureAliasLayout layout;
    const uint32_t count = e->image_private_mapping_count;
    if (!nvn_gpu_only(e->pub.addr) || e->pub.type != VK_IMAGE_TYPE_2D || e->pub.aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        e->pub.levels != 1 || e->pub.layers != 1 || e->pub.skip || e->t.d.target != NVN_TEXTURE_TARGET_2D ||
        e->t.d.width != e->pub.width || e->t.d.height != e->pub.height ||
        !count || count > VK_TEXTURE_COLOR_BLIT_MAPPINGS || !image_alias_material_layout(e, &layout) ||
        !rc_registry_position_valid(out->read) ||
        (has_view && ((view->set_format && view->format != e->t.d.format) ||
                     (view->set_levels && (view->base_level || view->nlevels != 1)) ||
                     (view->set_layers && (view->min_layer || view->nlayers != 1)) ||
                     (view->set_target && view->target != e->t.d.target) || view->set_swizzle || view->set_dsmode)))
        return;
    out->mapping_count = count;
    memcpy(out->mapping, e->image_private_mapping, count * sizeof *out->mapping);
}

static int texture_effect_image(int id, int exact, VkTexImage *out, view_t *view, int *has_view,
                                uint64_t *source_size, VkPinnedTextureWrite *capture, VkTextureColorBlitSource *color) {
    *out = (VkTexImage){0}; *view = (view_t){0}; *has_view = 0; *source_size = 0;
    lock();
    const VkTexImage *img = vk_texture_storage_binding_locked(id, exact, view, has_view);
    int pinned = img && !tex_deferred && effect_image_retain_pin((Tex *)img, capture);
    if (img && !pinned) img = vk_texture_writable_locked(img);
    int result = tex_deferred ? -1 : img && img->image ? 1 : 0;
    if (result == 1) {
        Tex *e = (Tex *)img;
        *out = *img; *source_size = e->t.L.size;
        touch(e);
        // Material captures use the explicit scene batch. Nonordinary writable images retain the backend's
        // actual recording-fence deferral; no worker may substitute a newer descriptor under this old range proof.
        if (!pinned) vk_texture_use_images(&img->image, 1);
        if (color) texture_color_blit_capture(e, view, *has_view, color);
    }
    unlock();
    return result;
}

int vk_texture_effect_image(int id, int exact, VkTexImage *out, view_t *view, int *has_view,
                            uint64_t *source_size, VkPinnedTextureWrite *capture) {
    return texture_effect_image(id, exact, out, view, has_view, source_size, capture, NULL);
}

int vk_texture_effect_color_blit(int id, VkTexImage *out, view_t *view, int *has_view, uint64_t *source_size,
                                VkTextureColorBlitSource *color) {
    *color = (VkTextureColorBlitSource){0};
    return texture_effect_image(id, 0, out, view, has_view, source_size, NULL, color);
}

// Metadata only: declaring an image writer must not allocate or refresh the image it will later bind.
int vk_texture_effect_range(int id, uint64_t *addr, uint64_t *size, uint64_t *token) {
    int valid = 0;
    *addr = *size = *token = 0;
    lock();
    if (vk_texture_registration_expected_locked(id, NULL) != VK_TEXTURE_REGISTRATION_CURRENT) {
        unlock();
        return 0;
    }
    id = vk_texture_pool_slot_locked(vk_exec_texture_pool(), id);
    if (id >= 0 && id < ntslots && tslots[id].used) {
        const tex_t *t = &tslots[id].t;
        uint64_t a = (uint64_t)(uintptr_t)t->mem;
        if (a && t->L.size && a <= UINT64_MAX - t->L.size) {
            *addr = a, *size = t->L.size, *token = vk_texture_slot_token(id);
            valid = *token != 0;
        }
    }
    unlock();
    return valid;
}

uint64_t vk_texture_slot_token(int id) {
    const uint64_t *si = __atomic_load_n(&sinfo, __ATOMIC_ACQUIRE);
    if (!si || id < 0 || id >= (1 << 20)) return 0;
    uint64_t v = __atomic_load_n(&si[id], __ATOMIC_ACQUIRE);
    return v ? (v >> 16) << 32 | __atomic_load_n(&agen[v & 0xffff], __ATOMIC_ACQUIRE) : 0;
}
uint32_t vk_sampler_gen(void) { return __atomic_load_n(&samp_gen, __ATOMIC_RELAXED); }
int vk_texture_slot_group_locked(int id) {
    return id >= 0 && id < ntslots && tslots[id].used && slot_grp ? slot_grp[id] : -1;
}
int vk_sampler_slot_count_locked(void) { return nsslots; }
int vk_sampler_slot_registered_locked(int id) { return id >= 0 && id < nsslots && sslots[id].used; }
int vk_sampler_slot_comparison_locked(int id) {
    return vk_sampler_slot_registered_locked(id) && sslots[id].p.cmp_mode;
}

int vk_sampler_slot_compare_state_locked(int id, unsigned *mode, unsigned *function) {
    if (!vk_sampler_slot_registered_locked(id)) return 0;
    *mode = sslots[id].p.cmp_mode;
    *function = sslots[id].p.cmp_func;
    return 1;
}

int vk_sampler_pool_comparison_locked(void) {
    return sampler_comparison_slots == (1 << 12);
}

const VkTexImage *vk_texture_by_id(int id, view_t *view, int *has_view) {
    lock();
    const VkTexImage *r = NULL;
    if (vk_texture_registration_image_locked(id, &r, view, has_view, NULL) == VK_TEXTURE_REGISTRATION_CURRENT)
        r = vk_texture_current_registration_locked(id, view, has_view);
    unlock();
    return r;
}

const VkTexImage *vk_texture_current_registration_locked(int logical, view_t *view, int *has_view) {
    return vk_texture_current_registration_read_locked(logical, view, has_view, NULL);
}

const VkTexImage *vk_texture_current_registration_read_locked(int logical, view_t *view, int *has_view, VkTextureReadKey *key) {
    if (key) *key = (VkTextureReadKey){0};
    const TextureRegistration *history;
    int native;
    if (texture_registration_resolve(logical, &history, &native) != VK_TEXTURE_REGISTRATION_CURRENT) return NULL;
    const VkTexImage *image = vk_texture_by_id_locked(native, view, has_view);
    if (key && image && native >= 0) {
        VkTextureReadKey selected = {.registration = texture_slot_registration(native), .native_slot = native, .canonical = 1};
        const TexSlot *slot = texture_read_key_slot(selected);
        if (slot && texture_read_key_source(slot, image->image)) *key = selected;
    }
    return image;
}

static TextureSlotSelection texture_slot_select_locked(int id, int private_output) {
    if (id < 0 || id >= ntslots || !tslots[id].used) return (TextureSlotSelection){0};
    TexSlot *s = &tslots[id];
    Tex *owned = texture_registration_source(s);
    uint32_t g = owned ? 0 : agen[sinfo[id] & 0xffff];
    // resolved again: an entry at its address was created, dropped or released, or the slot registered (s->ce
    // cleared); an empty result is not kept, as image creation may succeed later, except a held one for the pool
    // refresh (cheld): the pool walks every slot each submission, and the hold ends with a generation bump
    if (!owned && (!s->ce || s->cgen != g) && !(s->cheld && s->cgen == g && pool_ctx) &&
        !(pool_ctx && slot_absence_valid(s, g))) {
        view_t v;
        int hv;
        resolve_held = 0;
        in_lookup = 1;
        s->sample_owned = 0;
        const TextureRegistration *record = s->registration;
        uint32_t installed = 0;
        Tex *entry = slot_resolve(s, &v, &hv, private_output, &installed);
        in_lookup = 0;
        s->ce = entry;
        s->cview = v, s->chas_view = (uint8_t)hv;
        // Private GPU placement retains its existing role-specific checks at handoff.
        s->cgen = private_output && entry ? agen[sinfo[id] & 0xffff] : g;
        // Creation or revival reports its own publication. A warm alias lookup cannot adopt an
        // unrelated bucket advance, and copied slot metadata cannot certify a different owner.
        if (installed && installed == agen[sinfo[id] & 0xffff] && record &&
            s->registration == record && !s->finalized && storage_target_identity_current(entry) &&
            entry->t.serial == record->descriptor.serial && entry->t.L.size == record->descriptor.L.size) {
            TexKey key;
            make_key(&record->descriptor, &key);
            if (!memcmp(&key, &entry->key, sizeof key) && nvn_hm_get(&by_key, &key) == entry &&
                (nvn_gpu_only(key.addr) || mem_backing_current(entry->image_host_backing)))
                s->cgen = installed;
        }
        s->cepoch = 0;
        s->cheld = (uint8_t)(!s->ce && resolve_held);
    }
    return (TextureSlotSelection){.slot = s, .entry = owned ? owned : s->ce, .associated = owned != NULL};
}

static void texture_slot_selected_view(const TextureSlotSelection *selected, view_t *view, int *has_view) {
    if (selected->associated) slot_result_view(selected->slot, selected->entry, view, has_view);
    else {
        *view = selected->slot->cview;
        *has_view = selected->slot->chas_view;
    }
}

static const VkTexImage *texture_slot_refresh_locked(TextureSlotSelection selected, view_t *view, int *has_view,
    VkTextureSampleStatus *status, VkTextureSampleRefusal *refused) {
    TexSlot *s = selected.slot;
    if (!s) return NULL;
    Tex *e = selected.entry;
    const int owned = selected.associated;
    if (e && !preserve_pool_contents_current(e)) {
        sample_refusal_record(refused, s, e, "preserved-source");
        if (status) *status = VK_TEXTURE_SAMPLE_UNAVAILABLE;
        return NULL;
    }
    if (e) content_use(e);
    // a draw binding: the texture is in use, whether or not the pool's refresh checked it first in this submission
    // (by list that check is no lookup, vk_texture_pool_fresh_locked, so the stamp of the use is left here too)
    if (e && !pool_ctx) touch(e);
    // Memory observations are shared within a submit, while already-declared GPU writers bound reuse within it.
    // A crossed boundary requires actual preparation even when no new authority event changed the global epoch.
    // A held slot still counts as checked for look_round, just as registered slots evicted by disuse do.
    uint64_t authority = rc_registry_authority_epoch(rc_registry_runtime());
    int current = !e || e->released || (!source_mapping_due(e) && source_binding_ready(e));
    uint32_t checked = owned ? e->checked : s->cepoch;
    if ((e || s->cheld) && (checked != submit_epoch || !current)) {
        round_checks++;
        // a released entry here is a finalized slot's own (stale_kept): the storage may be the game's to free or reuse
        if (e && !e->released && (!e->uploaded || e->checked != submit_epoch || !current)) {
            if (!current || !pool_deps_certificate(e)) make_fresh_snap(e);
            if (tex_deferred) {
                if (status) *status = VK_TEXTURE_SAMPLE_DEFERRED;
                return NULL;
            }
            e->checked = submit_epoch;
            e->checked_authority = authority;
            touch(e);
        }
        s->cepoch = submit_epoch;
    }
    if (e && !e->released && e->source_canonical && !e->pub.gpu_owned &&
        (e->source_blocked || !source_permission_current(e) || !e->uploaded || e->up_retry)) {
        int missing = !e->uploaded || e->up_retry;
        source_note_refusal(e, missing ? SOURCE_REFUSAL_UPLOAD : SOURCE_REFUSAL_PERMISSION,
                            missing ? RC_REGISTRY_UNSUPPORTED : RC_REGISTRY_BLOCKED);
        sample_refusal_record(refused, s, e, missing ? "upload-unavailable" : "binding-permission");
        if (status) *status = VK_TEXTURE_SAMPLE_CANONICAL_REFUSED;
        return NULL;
    }
    if (status && e && !e->released && e->source_canonical && !e->pub.gpu_owned) {
        *status = VK_TEXTURE_SAMPLE_READY;
        resource_bridge.canonical_ready++;
    }
    if (owned && texture_registration_source_attach(s, e)) {
        if (view && has_view) slot_result_view(s, e, view, has_view);
        else if (view) *view = s->registration->view;
        else if (has_view) *has_view = s->registration->has_view;
    } else {
        if (view) *view = has_view ? s->cview : s->v;
        if (has_view) *has_view = view ? s->chas_view : s->has_view;
    }
    return e ? &e->pub : NULL;
}

static const VkTexImage *texture_by_slot_locked(int id, view_t *view, int *has_view, VkTextureSampleStatus *status,
    VkTextureSampleRefusal *refused) {
    return texture_slot_refresh_locked(texture_slot_select_locked(id, 0), view, has_view, status, refused);
}

const VkTexImage *vk_texture_by_id_locked(int id, view_t *view, int *has_view) {
    return texture_by_slot_locked(id, view, has_view, NULL, NULL);
}

// Detail-reduced storage is replaced explicitly before a command can retain its selected placement.
static void texture_require_exact_locked(Tex *entry) {
    if (exact.n >= EXACT_MAX) nvn_hm_clear(&exact, NULL);
    nvn_hm_put(&exact, &entry->key, (void *)(uintptr_t)1);
    n_exact++;
    static volatile int32_t n_logged;
    log_limited(&n_logged, "texture detail: texture %#llx (fmt %#x %ux%u, %u levels) is read by texel position or its "
                "size is asked for: made whole again (%llu so far)", (unsigned long long)entry->pub.addr,
                entry->t.d.format, entry->t.d.width, entry->t.d.height, entry->pub.levels + entry->pub.skip,
                (unsigned long long)n_exact);
    drop_tex(entry, DROP_EXACT);
}

const VkTexImage *vk_texture_exact_by_id_locked(int id, view_t *view, int *has_view) {
    if (id < 0 || id >= ntslots || !tslots[id].used) return NULL;
    Tex *entry = texture_binding_entry(&tslots[id], id);
    if (entry && entry->pub.skip) texture_require_exact_locked(entry);
    return vk_texture_by_id_locked(id, view, has_view);
}

static TextureSlotSelection texture_storage_select_locked(int native, int exact, int private_output,
    int refresh, view_t *view, int *has_view) {
    TextureSlotSelection selected = texture_slot_select_locked(native, private_output);
    if (refresh && !texture_slot_refresh_locked(selected, view, has_view, NULL, NULL)) selected.entry = NULL;
    if (selected.entry && selected.entry->pub.skip && exact) {
        texture_require_exact_locked(selected.entry);
        selected = texture_slot_select_locked(native, private_output);
        if (refresh && !texture_slot_refresh_locked(selected, view, has_view, NULL, NULL)) selected.entry = NULL;
    }
    if (!refresh && selected.entry) texture_slot_selected_view(&selected, view, has_view);
    return selected;
}

const VkTexImage *vk_texture_storage_binding_locked(int logical, int exact, view_t *view, int *has_view) {
    const TextureRegistration *history;
    int native;
    if (texture_registration_resolve(logical, &history, &native) != VK_TEXTURE_REGISTRATION_CURRENT) return NULL;
    const TextureSlotSelection selected = texture_storage_select_locked(native, exact, 0, 1, view, has_view);
    return selected.entry ? &selected.entry->pub : NULL;
}

// vk_dump: the swizzle selectors of the descriptor registered in slot id; 0 when the slot is empty.
int vk_texture_slot_swz(int logical, uint8_t swz[4]) {
    lock();
    const TextureRegistration *history;
    int historical = texture_registration_resolve(logical, &history, NULL);
    int id = vk_texture_pool_slot_locked(vk_exec_texture_pool(), logical);
    const nvn_texdesc *d = history ? &history->descriptor.d :
        !historical && id >= 0 && id < ntslots && tslots[id].used ? &tslots[id].t.d : NULL;
    int present = d != NULL;
    if (present) {
        swz[0] = (uint8_t)d->swizzle_r, swz[1] = (uint8_t)d->swizzle_g, swz[2] = (uint8_t)d->swizzle_b;
        swz[3] = (uint8_t)d->swizzle_a;
    }
    unlock();
    return present;
}

uint32_t vk_texture_epoch(void) { return __atomic_load_n(&submit_epoch, __ATOMIC_RELAXED); }

static unsigned texture_budget_reclaim(void *unused, const RcAdmissionVector *deficit) {
    (void)unused;
    if (!vk_ctx() || vk_sync_stopping() || vk_device_is_lost()) return RC_BUDGET_RECLAIM_NONE;
    if (!plat_rmutex_trylock(&tex_lock)) return RC_BUDGET_RECLAIM_BUSY;
    unsigned outcome = RC_BUDGET_RECLAIM_NONE;
    const uint64_t scene = vk_sync_fence_done();
    uint64_t submitted, completed;
    vk_upload_progress(&submitted, &completed);
    int gpu_demand = 0;
    for (uint32_t domain = RC_BUDGET_GPU_FIRST; domain < RC_ADMISSION_MAX_DOMAINS; ++domain) {
        const uint64_t requested = deficit->amount[domain];
        if (!requested) continue;
        gpu_demand = 1;
        if (vram_pressure > 0)
            outcome |= content_reclaim_completed(requested, tex_evict > 0, domain, scene, completed);
    }
    const uint64_t ram = deficit->amount[RC_BUDGET_RAM], commit = deficit->amount[RC_BUDGET_COMMIT];
    const uint64_t host = ram > commit ? ram : commit;
    if (host && content_drop_providers_pressure(host, gpu_demand))
        outcome |= RC_BUDGET_RECLAIM_DESTROYED;
    if (outcome & RC_BUDGET_RECLAIM_DESTROYED) content_collect(MATERIAL_RECLAIM_SCAN);
    plat_rmutex_unlock(&tex_lock);
    // Compatibility allocations still require an idle replay. A parked required request may reclaim only
    // completed exact material owners, so it cannot wait for destruction stamped with its own unsent scene.
    if (gpu_demand && !outcome && vk_sync_try_provider_idle()) {
        for (uint32_t domain = RC_BUDGET_GPU_FIRST; domain < RC_ADMISSION_MAX_DOMAINS; ++domain)
            if (deficit->amount[domain]) outcome |= vk_texture_reclaim_heap(domain, deficit->amount[domain]);
        vk_sync_end_provider_idle();
    }
    return outcome;
}

static void texture_budget_register(void *unused) {
    (void)unused;
    const uint32_t gpu = ((1u << RC_BUDGET_GPU_HEAPS) - 1u) << RC_BUDGET_GPU_FIRST;
    const uint32_t host = (1u << RC_BUDGET_RAM) | (1u << RC_BUDGET_COMMIT);
    if (resource_core_budget_register_reclaimer(RC_BUDGET_TEXTURE, gpu | host, texture_budget_reclaim, NULL) != RC_ADMISSION_OK)
        rt_fatal("vk: could not register shared texture giveback");
}

void vk_texture_new_submit(void) {
    static PlatOnce reclaim_once = PLAT_ONCE_INIT;
    plat_once(&reclaim_once, texture_budget_register, NULL);
    lock();
    content_collect(64);
    rc_registry_collect(rc_registry_runtime(), 64);
    native_texture_output_collect(32);
    // the last one walked the pool, or checked its entries by list
    if (pool_by_list || (round_checks && (uint64_t)round_checks * 2 >= pool_slots)) look_round++;
    round_checks = 0, pool_by_list = 0;
    if (!++submit_epoch) submit_epoch = 1;
    rate_tick();
    sweep_pressure();
    static uint64_t log_at;
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) / 60;
    static uint64_t dep_log_at;
    if ((rt_trace & RT_TRACE_PERF) && pool_deps && f != dep_log_at) {
        dep_log_at = f;
        if (stream_images_enabled()) stream_image_report(f * 60);
        rt_log("perf: frame %llu: resource-deps mode %d: calls %llu, listed %llu, regions %llu, notifications %llu, "
               "candidates %llu, certificates %llu, certificate misses %llu, verified %llu; "
               "observe %.3f ms, select %.3f ms, refresh %.3f ms (timing %d)",
               (unsigned long long)f * 60, pool_deps_mode(), (unsigned long long)PD.calls,
               (unsigned long long)PD.entries, (unsigned long long)PD.regions, (unsigned long long)PD.notifications,
               (unsigned long long)PD.candidates, (unsigned long long)PD.certificates, (unsigned long long)PD.misses,
               (unsigned long long)PD.verified, PD.observe_ns / 1e6, PD.select_ns / 1e6, PD.refresh_ns / 1e6,
               pool_deps_timing());
        rt_log("perf: frame %llu: resource-deps certificate attempts %llu; rejected content %llu, epoch %llu, "
               "mapping %llu, observation %llu, node %llu; snapshot order %s",
               (unsigned long long)f * 60, (unsigned long long)PD.attempts, (unsigned long long)PD.reject[0],
               (unsigned long long)PD.reject[1], (unsigned long long)PD.reject[2], (unsigned long long)PD.reject[3],
               (unsigned long long)PD.reject[4], pool_deps_original_order() ? "original" : "regions");
        rt_log("perf: frame %llu: resource-deps detail: regional checked %llu, accepted %llu; "
               "node rejected metadata %llu, generation %llu, owner %llu, dirty %llu",
               (unsigned long long)f * 60, (unsigned long long)PD.regional_checks, (unsigned long long)PD.regional_hits,
               (unsigned long long)PD.node_reject[0], (unsigned long long)PD.node_reject[1],
               (unsigned long long)PD.node_reject[2], (unsigned long long)PD.node_reject[3]);
        rt_log("perf: frame %llu: resource-deps mapping: %llu regional observations, %llu dependent notifications",
               (unsigned long long)f * 60, (unsigned long long)PD.mapping_regions,
               (unsigned long long)PD.mapping_notifications);
        rt_log("perf: frame %llu: resource events: dormant metadata visits %llu, history fallbacks %llu; "
               "missing storage proofs %llu, resolutions avoided %llu",
               (unsigned long long)f * 60, (unsigned long long)PD.dormant_visits,
               (unsigned long long)PD.history_fallbacks, (unsigned long long)PD.absence_learned,
               (unsigned long long)PD.absence_reused);
        memset(&PD, 0, sizeof PD);
    }
    if ((rt_trace & RT_TRACE_PERF) && f != log_at && tex_alias > 0) {
        log_at = f;
        rt_log("perf: frame %llu: texture aliases: content copied %llu (%llu from a released texture), filled from storage "
               "%llu, left uninitialised %llu; taken back with their own content %llu",
               (unsigned long long)f * 60, (unsigned long long)n_alias_copied, (unsigned long long)n_alias_released,
               (unsigned long long)n_alias_upload, (unsigned long long)n_alias_uninit, (unsigned long long)n_alias_kept);
        n_alias_copied = n_alias_upload = n_alias_uninit = n_alias_kept = n_alias_released = 0;
        if (n_dinit_inline || n_dinit_upload)
            rt_log("perf: frame %llu: new depth images started at the replay's position %llu (%llu ended an open pass), "
                   "in the upload batch %llu", (unsigned long long)f * 60, (unsigned long long)n_dinit_inline,
                   (unsigned long long)n_dinit_inpass, (unsigned long long)n_dinit_upload);
        n_dinit_inline = n_dinit_inpass = n_dinit_upload = 0;
        if (n_disuse_shared || n_disuse_diverted)
            rt_log("perf: frame %llu: unsampled textures kept because another descriptor shares their address %llu; "
                   "holds dropped by a mark that another entry at the address had taken %llu",
                   (unsigned long long)f * 60, (unsigned long long)n_disuse_shared, (unsigned long long)n_disuse_diverted);
        n_disuse_shared = n_disuse_diverted = 0;
        rt_log("perf: frame %llu: texture re-uploads %llu (%.1f MiB, %.2f ms), after WriteTexels %llu (%.1f MiB, %.2f ms); "
               "skipped with unchanged bytes %llu (%.1f MiB)",
               (unsigned long long)f * 60, (unsigned long long)ru_n, ru_bytes / 1048576.0, ru_ns / 1e6,
               (unsigned long long)ru_wt_n, ru_wt_bytes / 1048576.0, ru_wt_ns / 1e6, (unsigned long long)ru_same_n,
               ru_same_bytes / 1048576.0);
        if (ru_n)
            rt_log("perf: frame %llu: partial texture refreshes %llu, skipped %llu mip/layer decodes and %.2f MiB of staging",
                   (unsigned long long)f * 60, (unsigned long long)ru_partial,
                   (unsigned long long)ru_regions_saved, ru_staging_saved / 1048576.0);
        ru_partial = ru_regions_saved = ru_staging_saved = 0;
        ru_n = ru_bytes = ru_ns = ru_wt_n = ru_wt_bytes = ru_wt_ns = ru_same_n = ru_same_bytes = 0;
        uint64_t ck, calls, untr;
        vk_mem_snap_stats(&ck, &calls, &untr);
        rt_log("perf: frame %llu: binding storage checks %llu (texture %llu), write-watch snapshot queries %llu, untracked %llu",
               (unsigned long long)f * 60, (unsigned long long)ck, (unsigned long long)n_checks, (unsigned long long)calls,
               (unsigned long long)untr);
        n_checks = 0;
        rt_log("perf: frame %llu: released textures kept %d (%.0f MiB of own memory), dropped past the size limit %llu, "
               "under VRAM pressure %llu, under commit pressure %llu (made again soon after %llu, checks pausing those drops %llu; "
               "%llu checks went on to live textures with the released ones still above their bound); idle live textures evicted %llu (%.1f MiB); "
               "unsampled ones evicted %llu (%.1f MiB), retiring %d (%.1f MiB), freed %llu, taken back while retiring "
               "%llu, back %llu, held %u (marks read %u); images reused %llu, made %llu, pool bindings not tried %llu, "
               "superseded taken back %llu; render targets overwritten at another address %llu, dropped unused %llu",
               (unsigned long long)f * 60, nreleased, rel_bytes / 1048576.0, (unsigned long long)n_cap_drops,
               (unsigned long long)n_pressure_drops, (unsigned long long)n_commit_drops,
               (unsigned long long)n_commit_back, (unsigned long long)n_commit_held,
               (unsigned long long)n_commit_past, (unsigned long long)n_evict, n_evict_bytes / 1048576.0,
               (unsigned long long)n_disuse, n_disuse_bytes / 1048576.0, nretiring, retiring_bytes / 1048576.0,
               (unsigned long long)n_retire_freed, (unsigned long long)n_retire_cancel,
               (unsigned long long)n_disuse_back, holds.n, marks_reads, (unsigned long long)n_reused,
               (unsigned long long)n_reuse_new, (unsigned long long)n_bind_skips, (unsigned long long)n_restarts,
               (unsigned long long)n_overwritten, (unsigned long long)n_over_drops);
        rt_log("perf: frame %llu: resource reclaim checks %llu, inspected %llu, scheduled %.2f MiB, "
               "waiting for allocator %llu, pending %.2f MiB, CPU %.3f ms, commit deficit %.2f MiB",
               (unsigned long long)f * 60, (unsigned long long)reclaim_stats.checks,
               (unsigned long long)reclaim_stats.inspected, reclaim_stats.scheduled / 1048576.0,
               (unsigned long long)reclaim_stats.pending, vk_mem_reclaim_pending() / 1048576.0,
               reclaim_stats.ns / 1e6, commit_deficit / 1048576.0);
        memset(&reclaim_stats, 0, sizeof reclaim_stats);
        rt_log("perf: frame %llu: material reuse hashes %llu (%.2f MiB, %.3f ms CPU), lookups %llu, "
               "copy hits %llu (%.2f MiB source, %.3f ms CPU recording), avoided decode %.2f M texels, collisions %llu",
               (unsigned long long)f * 60, (unsigned long long)material_stats.hashes,
               material_stats.hash_bytes / 1048576.0, material_stats.hash_ns / 1e6,
               (unsigned long long)material_stats.lookups, (unsigned long long)material_stats.hits,
               material_stats.copied_bytes / 1048576.0, material_stats.copy_ns / 1e6,
               material_stats.avoided_texels / 1e6, (unsigned long long)material_stats.collisions);
        rt_log("tex-material: early %llu certificate %llu snapshot %.3f MiB refused %llu; COW %llu %.3f MiB; "
               "physical %.3f MiB live %.3f MiB retained %.3f MiB retired %.3f MiB; "
               "evicted %llu %.3f MiB restored %llu %.3f MiB; providers %.3f MiB dropped %.3f MiB; "
               "pending %.3f MiB deferred %.3f MiB",
               (unsigned long long)material_stats.early_hits, (unsigned long long)material_stats.certificate_hits,
               material_stats.snapshot_bytes / 1048576.0, (unsigned long long)material_stats.snapshot_refused,
               (unsigned long long)material_stats.cow, material_stats.cow_bytes / 1048576.0,
               material_ledger.resident_bytes / 1048576.0, material_ledger.live_bytes / 1048576.0,
               material_ledger.retained_bytes / 1048576.0, material_stats.retired_bytes / 1048576.0,
               (unsigned long long)material_stats.evicted, material_stats.evicted_bytes / 1048576.0,
               (unsigned long long)material_stats.restored, material_stats.restored_bytes / 1048576.0,
               material_ledger.provider_bytes / 1048576.0, material_stats.provider_dropped / 1048576.0,
               material_ledger.pending_bytes / 1048576.0, material_ledger.deferred_bytes / 1048576.0);
        memset(&material_stats, 0, sizeof material_stats);
        // These are adapter calls, not unique textures or shader fetches. Retained bindless sets also capture
        // material instances through their publications without calling the sampled adapter again.
        rt_log("resource-core samples: frame %llu query/ready/prepare/defer/unavailable/fallback %llu/%llu/%llu/%llu/%llu/%llu; "
               "adapter use calls %llu (material %llu ordered-version %llu); "
               "live visits %llu avoided capacity visits %llu dependency detaches %llu",
               (unsigned long long)f * 60, (unsigned long long)resource_path.queries,
               (unsigned long long)resource_path.ready, (unsigned long long)resource_path.prepared,
               (unsigned long long)resource_path.deferred, (unsigned long long)resource_path.unavailable,
               (unsigned long long)resource_path.fallback, (unsigned long long)resource_path.used,
               (unsigned long long)resource_path.material_used, (unsigned long long)resource_path.versioned_used,
               (unsigned long long)resource_path.live_visits, (unsigned long long)resource_path.avoided_visits,
               (unsigned long long)resource_path.dependency_detach);
        memset(&resource_path, 0, sizeof resource_path);
        // One outcome per actual binding-receipt query, including successful null/unused slots. These counters
        // distinguish pool member rejection from the smaller number of actual compatibility preparations.
        rt_log("resource-core binding receipts: calls %llu; ready absent %llu direct/GPU %llu finalized %llu "
               "ordinary %llu compatibility %llu same-operation %llu; refused invalid slot %llu stale slot %llu "
               "image/gone %llu not-ready %llu ordinary proof %llu compatibility %llu",
               (unsigned long long)binding_path.calls, (unsigned long long)binding_path.absent,
               (unsigned long long)binding_path.direct_gpu, (unsigned long long)binding_path.finalized,
               (unsigned long long)binding_path.ordinary, (unsigned long long)binding_path.compatibility,
               (unsigned long long)binding_path.same_operation, (unsigned long long)binding_path.invalid_slot,
               (unsigned long long)binding_path.stale_slot, (unsigned long long)binding_path.image_mismatch,
               (unsigned long long)binding_path.not_ready, (unsigned long long)binding_path.ordinary_refused,
               (unsigned long long)binding_path.compatibility_refused);
        memset(&binding_path, 0, sizeof binding_path);
        rt_log("resource-core ordinary refusals: unordered %llu position %llu unchecked %llu stamp %llu feedback %llu material %llu "
               "mapping %llu protection %llu registry %llu backwards %llu scope %llu race %llu",
               (unsigned long long)ordinary_path.unordered, (unsigned long long)ordinary_path.position,
               (unsigned long long)ordinary_path.unchecked, (unsigned long long)ordinary_path.stamp,
               (unsigned long long)ordinary_path.feedback, (unsigned long long)ordinary_path.material,
               (unsigned long long)ordinary_path.mapping, (unsigned long long)ordinary_path.protection,
               (unsigned long long)ordinary_path.registry, (unsigned long long)ordinary_path.backwards,
               (unsigned long long)ordinary_path.scope, (unsigned long long)ordinary_path.race);
        memset(&ordinary_path, 0, sizeof ordinary_path);
        rt_log("resource-core compatibility preparation: begin %llu ready %llu new leases %llu; refused position %llu "
               "physical/virtual source %llu other invalid source %llu registration %llu feedback %llu serial %llu registry %llu; "
               "source path handled %llu without ordered proof %llu",
               (unsigned long long)compatibility_path.begins, (unsigned long long)compatibility_path.begin_ready,
               (unsigned long long)compatibility_path.acquired,
               (unsigned long long)compatibility_path.begin_position, (unsigned long long)compatibility_path.begin_alias_pool,
               (unsigned long long)compatibility_path.begin_no_source, (unsigned long long)compatibility_path.begin_registration,
               (unsigned long long)compatibility_path.begin_feedback,
               (unsigned long long)compatibility_path.begin_serial, (unsigned long long)compatibility_path.begin_registry,
               (unsigned long long)compatibility_path.source_handled, (unsigned long long)compatibility_path.source_unordered);
        rt_log("resource-core compatibility commit: calls %llu ready %llu; refused unready %llu unbracketed %llu "
               "mapping %llu protection %llu registry %llu",
               (unsigned long long)compatibility_path.commits, (unsigned long long)compatibility_path.commit_ready,
               (unsigned long long)compatibility_path.commit_unready, (unsigned long long)compatibility_path.commit_unbracketed,
               (unsigned long long)compatibility_path.commit_mapping, (unsigned long long)compatibility_path.commit_protection,
               (unsigned long long)compatibility_path.commit_registry);
        rt_log("resource-core compatibility use: calls %llu ready %llu; refused empty %llu position %llu "
               "prepared epoch %llu image/bytes %llu feedback %llu mapping %llu protection %llu "
               "scope/scene %llu backwards %llu producer edge %llu registry %llu",
               (unsigned long long)compatibility_path.uses, (unsigned long long)compatibility_path.use_ready,
               (unsigned long long)compatibility_path.use_empty, (unsigned long long)compatibility_path.use_position,
               (unsigned long long)compatibility_path.use_epoch, (unsigned long long)compatibility_path.use_identity,
               (unsigned long long)compatibility_path.use_feedback, (unsigned long long)compatibility_path.use_mapping,
               (unsigned long long)compatibility_path.use_protection, (unsigned long long)compatibility_path.use_scope,
               (unsigned long long)compatibility_path.use_backwards, (unsigned long long)compatibility_path.use_edge,
               (unsigned long long)compatibility_path.use_registry);
        rt_log("resource-core image binding: begin %llu ready %llu changed during preparation %llu",
               (unsigned long long)compatibility_path.image_begins,
               (unsigned long long)compatibility_path.image_ready,
               (unsigned long long)compatibility_path.image_commit_changed);
        memset(&compatibility_path, 0, sizeof compatibility_path);
        RcRegistryStats registry = rc_registry_stats(rc_registry_runtime());
        RcRegistryDiagnostics diagnostics;
        rc_registry_diagnostics(rc_registry_runtime(), &diagnostics);
        static uint64_t diagnostic_logged[RC_REGISTRY_DIAG_COUNT];
        for (unsigned reason = 0; reason < RC_REGISTRY_DIAG_COUNT; ++reason) {
            if (!diagnostics.counts[reason]) continue;
            const char *name = rc_registry_diagnostic_name((RcRegistryDiagnosticReason)reason);
            rt_log("resource authority diagnostic: %s total %llu", name,
                (unsigned long long)diagnostics.counts[reason]);
            for (unsigned sample = 0; sample < diagnostics.sample_count[reason]; ++sample) {
                const RcRegistryDiagnosticSample *d = &diagnostics.samples[reason][sample];
                if (d->sequence <= diagnostic_logged[reason]) continue;
                diagnostic_logged[reason] = d->sequence;
                rt_log("resource authority sample: %s seq %llu writer %llu/%u state %u kind %u flags %#x "
                    "range %llu:%#llx+%#llx at %llu/%llu submit %llu image %#llx; "
                    "request %llu:%#llx+%#llx at %llu/%llu image %#llx hold %llu/%u",
                    name, (unsigned long long)d->sequence, (unsigned long long)d->writer.id, d->writer.index,
                    d->state, d->kind, d->flags, (unsigned long long)d->range.backing,
                    (unsigned long long)d->range.offset, (unsigned long long)d->range.size,
                    (unsigned long long)d->position.scene, (unsigned long long)d->position.ordinal,
                    (unsigned long long)d->submission, (unsigned long long)d->writer_image,
                    (unsigned long long)d->requested.backing, (unsigned long long)d->requested.offset,
                    (unsigned long long)d->requested.size, (unsigned long long)d->read_position.scene,
                    (unsigned long long)d->read_position.ordinal, (unsigned long long)d->selected.image,
                    (unsigned long long)d->selected.hold.id, d->selected.hold.index);
                rt_log("resource authority sample producer: seq %llu count %u position %llu/%llu refs %u "
                    "unresolved %u active %u unknown %u prefix bad %u image %#llx hold %llu/%u prepared %u",
                    (unsigned long long)d->sequence, d->producer_count,
                    (unsigned long long)d->producer_position.scene, (unsigned long long)d->producer_position.ordinal,
                    d->producer_refs, d->producer_unresolved, d->producer_active, d->producer_unknown, d->prefix_bad,
                    (unsigned long long)d->producer_image.image, (unsigned long long)d->producer_image.hold.id,
                    d->producer_image.hold.index, d->prepared_actuals);
            }
        }
        rt_log("resource-core image producers: positions %u peak %u capacity refusals %llu",
               registry.image_positions, registry.image_position_peak,
               (unsigned long long)registry.image_position_refusals);
        RcBudgetSnapshot budget;
        resource_core_budget_snapshot(&budget);
        // This summary uses the same sample as the existing resource line. Required progress headroom and
        // optional preparation headroom differ; a positive required allowance does not admit a source snapshot.
        rt_log("resource budget: frame %llu sample age %.1f ms known %#x; RAM free/total %.1f/%.1f MiB "
               "required/optional %.1f/%.1f MiB reserved/unobserved %.1f/%.1f MiB; "
               "commit free/total %.1f/%.1f MiB required/optional %.1f/%.1f MiB reserved/unobserved %.1f/%.1f MiB",
               (unsigned long long)f * 60, budget.sample_age_ns / 1e6, budget.sample.known_mask,
               budget.sample.free.amount[RC_BUDGET_RAM] / 1048576.0,
               budget.sample.total.amount[RC_BUDGET_RAM] / 1048576.0,
               budget.available.amount[RC_BUDGET_RAM] / 1048576.0,
               budget.optional_available.amount[RC_BUDGET_RAM] / 1048576.0,
               budget.reserved.amount[RC_BUDGET_RAM] / 1048576.0,
               budget.unobserved.amount[RC_BUDGET_RAM] / 1048576.0,
               budget.sample.free.amount[RC_BUDGET_COMMIT] / 1048576.0,
               budget.sample.total.amount[RC_BUDGET_COMMIT] / 1048576.0,
               budget.available.amount[RC_BUDGET_COMMIT] / 1048576.0,
               budget.optional_available.amount[RC_BUDGET_COMMIT] / 1048576.0,
               budget.reserved.amount[RC_BUDGET_COMMIT] / 1048576.0,
               budget.unobserved.amount[RC_BUDGET_COMMIT] / 1048576.0);
        static struct {
            uint64_t admitted, refused, domain[RC_ADMISSION_MAX_DOMAINS];
        } budget_previous[RC_BUDGET_PRODUCERS];
        static const char *const budget_names[RC_BUDGET_PRODUCERS] = {
            [RC_BUDGET_TEXTURE] = "texture", [RC_BUDGET_BUFFER] = "buffer", [RC_BUDGET_STAGE] = "staging",
            [RC_BUDGET_PIPELINE] = "pipeline", [RC_BUDGET_SNAPSHOT] = "snapshot", [RC_BUDGET_OTHER] = "other"
        };
        for (unsigned p = 1; p < RC_BUDGET_PRODUCERS; p++) {
            const RcBudgetProducerStats *s = &budget.producer[p];
            uint64_t admitted = s->admitted >= budget_previous[p].admitted
                ? s->admitted - budget_previous[p].admitted : s->admitted;
            uint64_t refused = s->refused >= budget_previous[p].refused
                ? s->refused - budget_previous[p].refused : s->refused;
            uint32_t mask = 0;
            char domains[384] = "";
            size_t length = 0;
            for (unsigned d = 0; d < RC_ADMISSION_MAX_DOMAINS; d++) {
                uint64_t count = s->refused_domain[d] >= budget_previous[p].domain[d]
                    ? s->refused_domain[d] - budget_previous[p].domain[d] : s->refused_domain[d];
                budget_previous[p].domain[d] = s->refused_domain[d];
                if (!count) continue;
                mask |= 1u << d;
                int n;
                if (d < RC_BUDGET_GPU_FIRST) {
                    const char *name = d == RC_BUDGET_RAM ? "RAM" : d == RC_BUDGET_COMMIT ? "commit" : "staging";
                    n = snprintf(domains + length, sizeof domains - length, "%s%s=%llu", length ? " " : "", name,
                                 (unsigned long long)count);
                } else {
                    n = snprintf(domains + length, sizeof domains - length, "%sheap%u=%llu", length ? " " : "",
                                 d - RC_BUDGET_GPU_FIRST, (unsigned long long)count);
                }
                if (n > 0) length += (size_t)n < sizeof domains - length ? (size_t)n : sizeof domains - length - 1;
            }
            budget_previous[p].admitted = s->admitted;
            budget_previous[p].refused = s->refused;
            if (admitted || refused)
                rt_log("resource budget producer %s: admitted %llu refused %llu; refusal domains %#x [%s]",
                       budget_names[p], (unsigned long long)admitted, (unsigned long long)refused, mask, domains);
            if (refused) {
                const RcBudgetRefusal *why = &s->last_refusal;
                rt_log("resource budget last refusal %s: status %d required %d capacity/unknown/stale %#x/%#x/%#x; "
                       "RAM requested/available %.3f/%.3f MiB commit requested/available %.3f/%.3f MiB",
                       budget_names[p], (int)why->status, why->required, why->capacity_mask, why->unknown_mask, why->stale_mask,
                       why->request.amount[RC_BUDGET_RAM] / 1048576.0, why->available.amount[RC_BUDGET_RAM] / 1048576.0,
                       why->request.amount[RC_BUDGET_COMMIT] / 1048576.0, why->available.amount[RC_BUDGET_COMMIT] / 1048576.0);
            }
        }
        rt_log("resource-core: source observations %llu blocked %llu notifications %llu rebuilds %llu; "
               "registry records %u writers %u peak %u failed %d; sources %u descriptors %u history %u leases %u; "
               "writers pending %u submitted %u holds %u foreign %u; refusals records %llu writers %llu; "
               "live material capture nodes %u (recording and publications), batches %u publications %u; "
               "material pending %.3f MiB; commit reserved %.3f MiB pending %.3f MiB available %.3f MiB",
               (unsigned long long)resource_bridge.observed, (unsigned long long)resource_bridge.blocked,
               (unsigned long long)resource_bridge.notifications, (unsigned long long)resource_bridge.rebuilds,
               registry.records, registry.writers, registry.writer_peak, registry.fail_closed,
               registry.live_sources, registry.live_descriptors, registry.retired_records, registry.source_leases,
               registry.writer_pending, registry.writer_submitted, registry.writer_holds, registry.writer_foreign,
               (unsigned long long)registry.record_refusals, (unsigned long long)registry.writer_refusals,
               texture_uses.nodes, texture_uses.batches, texture_uses.publications,
               material_ledger.pending_bytes / 1048576.0,
               budget.reserved.amount[RC_BUDGET_COMMIT] / 1048576.0,
               budget.pending.amount[RC_BUDGET_COMMIT] / 1048576.0,
               budget.available.amount[RC_BUDGET_COMMIT] / 1048576.0);
        rt_log("resource-core observations: source capacity %llu stale %llu other %llu; "
               "authority blocked %llu stale %llu other %llu; changed during observation %llu",
               (unsigned long long)resource_bridge.source_capacity, (unsigned long long)resource_bridge.source_stale,
               (unsigned long long)resource_bridge.source_other, (unsigned long long)resource_bridge.observe_authority,
               (unsigned long long)resource_bridge.observe_stale, (unsigned long long)resource_bridge.observe_other,
               (unsigned long long)resource_bridge.raced);
        rt_log("resource-core canonical source: %llu newly eligible, %llu excluded mappings, %llu blocked observations, "
               "%llu ready texture selections",
               (unsigned long long)resource_bridge.canonical_eligible, (unsigned long long)resource_bridge.canonical_excluded,
               (unsigned long long)resource_bridge.canonical_blocked, (unsigned long long)resource_bridge.canonical_ready);
        rt_log("resource-core authority totals: first blocker pending %llu submitted %llu foreign %llu held %llu; "
               "image %llu buffer %llu unknown %llu failed %llu; visibility proofs %llu applied %llu "
               "foreign removed %llu retained %llu; reconcile busy %llu capacity %llu",
               (unsigned long long)registry.blocked_pending, (unsigned long long)registry.blocked_submitted,
               (unsigned long long)registry.blocked_foreign, (unsigned long long)registry.blocked_held,
               (unsigned long long)registry.blocked_image, (unsigned long long)registry.blocked_buffer,
               (unsigned long long)registry.blocked_unknown, (unsigned long long)registry.blocked_fail_closed,
               (unsigned long long)registry.visibility_proofs, (unsigned long long)registry.visibility_applied,
               (unsigned long long)registry.visibility_removed, (unsigned long long)registry.visibility_retained,
               (unsigned long long)registry.reconcile_busy, (unsigned long long)registry.reconcile_capacity);
        rt_log("resource-core ordered: observations %llu blocked %llu future writers ignored %llu; "
               "exact versions %llu late declarations %llu completion refusals %llu",
               (unsigned long long)registry.ordered_observations, (unsigned long long)registry.ordered_blocked,
               (unsigned long long)registry.future_writers_ignored, (unsigned long long)registry.read_versions,
               (unsigned long long)registry.late_declarations, (unsigned long long)registry.completion_range_refusals);
        rt_log("resource-core renewal: ordinary unchanged %llu schedule queries %llu; compatibility unchanged %llu schedule queries %llu",
               (unsigned long long)registry.read_renew_fast, (unsigned long long)registry.read_renew_queries,
               (unsigned long long)registry.binding_renew_fast, (unsigned long long)registry.binding_renew_queries);
        rt_log("resource-core compatibility totals: begin %llu ready %llu; first refusal unknown hold %llu "
               "unordered unknown foreign %llu image alias %llu unpositioned producer %llu read edge %llu "
               "stale source %llu closed prefix %llu failed registry %llu",
               (unsigned long long)registry.binding_begins, (unsigned long long)registry.binding_ready,
               (unsigned long long)registry.binding_unknown_held, (unsigned long long)registry.binding_unordered_foreign,
               (unsigned long long)registry.binding_image_alias,
               (unsigned long long)registry.binding_unpositioned, (unsigned long long)registry.binding_edge,
               (unsigned long long)registry.binding_stale, (unsigned long long)registry.binding_closed,
               (unsigned long long)registry.binding_failed);
        memset(&resource_bridge, 0, sizeof resource_bridge);
        n_cap_drops = n_pressure_drops = n_commit_drops = n_commit_past = n_evict = n_evict_bytes = 0;
        n_commit_back = n_commit_held = 0;
        n_disuse = n_disuse_bytes = n_disuse_back = n_retire_freed = n_retire_cancel = 0;
        n_reused = n_reuse_new = n_bind_skips = n_restarts = n_overwritten = n_over_drops = 0;
        rt_log("perf: frame %llu: texture origins: released entries dropped past RELEASED_MAX %llu, replaced by another "
               "descriptor at their address %llu; entries the CPU does not write made without content at an address it "
               "can see: on their own %llu, over a released entry %llu, over a live one %llu; marked slots that met an "
               "entry without content %llu, that show no entry %llu; GPU-drawn entries written back before their drop %llu",
               (unsigned long long)f * 60, (unsigned long long)n_drop_by[DROP_MAX], (unsigned long long)n_drop_by[DROP_REPLACED],
               (unsigned long long)n_cpu_empty[0], (unsigned long long)n_cpu_empty[1], (unsigned long long)n_cpu_empty[2],
               (unsigned long long)n_mark_empty, (unsigned long long)n_mark_none, (unsigned long long)n_drop_wb);
        memset(n_drop_by, 0, sizeof n_drop_by), memset(n_cpu_empty, 0, sizeof n_cpu_empty);
        n_mark_empty = n_mark_none = n_drop_wb = 0;
        rt_log("perf: frame %llu: texture finalizes: slots marked %llu; slots of another live texture with the same "
               "parameters at the storage, left current %llu (terrain heightmaps %llu); lookups the stale rule gave the "
               "stand-in %llu (terrain heightmaps %llu), their own kept image %llu (NX2NAVI_TEX_STALE_KEPT)",
               (unsigned long long)f * 60, (unsigned long long)n_fin_own, (unsigned long long)n_fin_other, (unsigned long long)n_fin_other_hm,
               (unsigned long long)n_stale, (unsigned long long)n_stale_hm, (unsigned long long)n_stale_kept);
        n_fin_own = n_fin_other = n_fin_other_hm = n_stale = n_stale_hm = n_stale_kept = 0;
        if (split_mode > 0)
            rt_log("perf: frame %llu: split fill: entries the CPU does not write started with their storage's bytes: "
                   "copied from the released entry they replaced %llu, filled from storage %llu (%.1f MiB, %.2f ms), "
                   "filled again after a write %llu; left empty: image taken from a released entry %llu, storage over "
                   "%llu MiB %llu", (unsigned long long)f * 60, (unsigned long long)n_split_copy,
                   (unsigned long long)n_split_fill, n_split_bytes / 1048576.0, n_split_ns / 1e6,
                   (unsigned long long)n_split_refill, (unsigned long long)n_split_reused,
                   (unsigned long long)(SPLIT_FILL_MAX >> 20), (unsigned long long)n_split_big);
        n_split_copy = n_split_fill = n_split_bytes = n_split_ns = n_split_refill = n_split_reused = n_split_big = 0;
    }
    unlock();
}

// ---------------------------------------------------------------- texel reads and writes
typedef struct { unsigned level, layer0; int nz, is3d, bw, bh, bpb; size_t wb, hb, row, img, x0, y0; } Region;

static int region_of(const tex_t *t, const view_t *v, const NVNcopyRegion *r, uint64_t row, uint64_t img, Region *g) {
    g->bpb = nvn_fmt_bpb(t->d.format, &g->bw, &g->bh);
    if (!g->bpb || r->width <= 0 || r->height <= 0 || r->depth < 0 || r->xoffset < 0 || r->yoffset < 0 || r->zoffset < 0 ||
        r->xoffset % g->bw || r->yoffset % g->bh)
        return 0;
    g->level = v && v->set_levels ? v->base_level : 0;
    g->layer0 = v && v->set_layers ? v->min_layer : 0;
    g->nz = r->depth ? r->depth : 1;
    g->is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    g->wb = (size_t)((r->width + g->bw - 1) / g->bw) * (size_t)g->bpb;
    g->hb = (size_t)(r->height + g->bh - 1) / (size_t)g->bh;
    g->row = row ? row : g->wb;
    g->img = img ? img : g->row * g->hb;
    g->x0 = (size_t)(r->xoffset / g->bw) * (size_t)g->bpb;
    g->y0 = (size_t)(r->yoffset / g->bh);
    return 1;
}

// Pool bytes <-> caller rows of the region alone (nvn_texels_box), not through a
// linear copy of the whole level: for a small region of a large texture that cost tens of milliseconds while the guest
// thread held its virtual core and the caller the texture lock (monsters2 replay, frames 765-790).
typedef struct {
    const MemBackingCapture *mapping;
    uint64_t address, size;
    RcRegistryVisibility overwritten;
    RcSourceRange *ranges;
    uint32_t count, capacity;
    int collect;
} TextureCpuWrites;

static void texel_overwrite_begin(TextureCpuWrites *writes) {
    if (writes->mapping && rc_registry_visibility_begin(rc_registry_runtime(), RC_REGISTRY_VISIBILITY_COMPLETED,
                                                       &writes->overwritten) == RC_REGISTRY_OK)
        writes->overwritten.writer_kinds = 1u << RC_REGISTRY_IMAGE;
}

static void notify_texel_store(void *context, uint64_t offset, uint64_t size) {
    TextureCpuWrites *writes = context;
    if (offset > writes->size || size > writes->size - offset)
        rt_fatal("vk: a stored texel is outside its captured texture");
    uint64_t address = writes->address + offset;
    RcSourceRange raw = {RC_GUEST_COMPATIBILITY_BACKING, address, size};
    RcRegistry *registry = rc_registry_runtime();
    rc_registry_cpu_changed(registry, raw);
    if (writes->overwritten.horizon) rc_registry_visibility_apply(registry, &writes->overwritten, raw);
    mem_backing_cpu_changed_held(writes->mapping, address, size, &writes->overwritten);
    vk_mem_cpu_result_written(address, size);
    if (!writes->collect) return;
    if (writes->count == writes->capacity) {
        if (writes->capacity > UINT32_MAX / 2) {
            writes->collect = 0;
            return;
        }
        uint32_t capacity = writes->capacity ? writes->capacity * 2 : 16;
        RcSourceRange *ranges = realloc(writes->ranges, (size_t)capacity * sizeof *ranges);
        if (!ranges) {
            writes->collect = 0;
            return;
        }
        writes->ranges = ranges;
        writes->capacity = capacity;
    }
    writes->ranges[writes->count++] = raw;
}

static int storage_texels(const tex_t *t, const Region *g, const NVNcopyRegion *r, uint8_t *mem,
                          TextureCpuWrites *writes) {
    for (int z = 0; z < g->nz; z++) {
        unsigned layer = g->is3d ? 0 : g->layer0 + (unsigned)r->zoffset + (unsigned)z;
        uint32_t slice = g->is3d ? (uint32_t)(r->zoffset + z) : 0;
        if (nvn_texels_box(&t->d, g->level, layer, (uint32_t)g->x0, (uint32_t)g->y0, slice, (uint32_t)g->wb,
                           (uint32_t)g->hb, t->mem, mem + (size_t)z * g->img, g->row, !writes))
            return 0;
        if (writes && nvn_texels_box_ranges(&t->d, g->level, layer, (uint32_t)g->x0, (uint32_t)g->y0, slice,
                (uint32_t)g->wb, (uint32_t)g->hb, notify_texel_store, writes))
            rt_fatal("vk: stored texels no longer match their layout");
    }
    return 1;
}

static int read_aspect(const Tex *e, VkImageAspectFlags *a) {
    if (!e->f.depth && !e->f.stencil) { *a = VK_IMAGE_ASPECT_COLOR_BIT; return 1; }
    switch (e->t.d.format) {   // packed depth-stencil storage has no single-aspect copy
    case 0x31: *a = VK_IMAGE_ASPECT_STENCIL_BIT; return 1;
    case 0x32: case 0x34: *a = VK_IMAGE_ASPECT_DEPTH_BIT; return 1;
    default: return 0;
    }
}

// An image region read through a staging buffer. texels_read_record records the copy into the open upload batch;
// texels_read_take copies the rows out once that batch is done (vk_upload_flush(1)) and frees the buffer. Several
// records before one flush cost one GPU round trip instead of one each.
typedef struct {
    VkBuffer sb;
    VmaAllocation sa;
    const uint8_t *stg;
    size_t slice, ib;   // ib: bytes per texel of an expanded RGB image, 0 when the image holds the storage layout
    uint32_t w;
} TexRead;

static int texels_read_record(Tex *e, const Region *g, const NVNcopyRegion *r, TexRead *t) {
    static volatile int32_t n_astc, n_ds;
    VkImageAspectFlags aspect;
    if (e->f.astc_bw) {
        log_limited(&n_astc, "ReadTexels of ASTC texture %#llx: the image holds decoded RGBA8; zeros returned",
                    (unsigned long long)e->pub.addr);
        return 0;
    }
    if (!read_aspect(e, &aspect)) {
        log_limited(&n_ds, "texels of packed depth-stencil format %#x are not copied", e->t.d.format);
        return 0;
    }
    if (g->level < e->pub.skip || g->level - e->pub.skip >= e->pub.levels) return 0;   // a level the image lacks
    uint32_t w = (uint32_t)r->width, h = (uint32_t)r->height, il = g->level - e->pub.skip;
    t->w = w;
    t->ib = e->f.expand_rgb ? (size_t)g->bpb / 3 * 4 : 0;
    t->slice = t->ib ? (size_t)w * h * t->ib : g->wb * g->hb;
    t->stg = vk_staging(t->slice * (size_t)g->nz, &t->sb, &t->sa);
    VkBufferImageCopy *rg = calloc((size_t)g->nz, sizeof *rg);
    if (!rg) rt_fatal("vk: out of memory for a texture read");
    for (int z = 0; z < g->nz; z++)
        rg[z] = (VkBufferImageCopy){.bufferOffset = t->slice * (size_t)z,
                                    .imageSubresource = {aspect, il, g->is3d ? 0 : g->layer0 + (uint32_t)r->zoffset + (uint32_t)z, 1},
                                    .imageOffset = {r->xoffset, r->yoffset, g->is3d ? r->zoffset + z : 0},
                                    .imageExtent = {w, h, 1}};
    VkCommandBuffer cb = vk_upload_begin();
    barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    vkCmdCopyImageToBuffer(cb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, t->sb, (uint32_t)g->nz, rg);
    barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
            VK_ACCESS_2_HOST_READ_BIT);
    vk_upload_end();
    free(rg);
    return 1;
}

static void texels_read_copy_rows(const Tex *e, const Region *g, const TexRead *t, uint8_t *mem) {
    for (int z = 0; z < g->nz; z++) {
        const uint8_t *s = t->stg + t->slice * (size_t)z;
        uint8_t *m = mem + (size_t)z * g->img;
        for (size_t y = 0; y < g->hb; y++) {
            if (t->ib) shrink_rgb(e->t.d.format, s + y * t->w * t->ib, m + y * g->row, t->w);
            else memcpy(m + y * g->row, s + y * g->wb, g->wb);
        }
    }
}

static void texels_read_take(const Tex *e, const Region *g, const TexRead *t, uint8_t *mem) {
    VkCtx *c = vk_ctx();
    vmaInvalidateAllocation(c->vma, t->sa, 0, VK_WHOLE_SIZE);
    texels_read_copy_rows(e, g, t, mem);
    resource_core_vma_destroy_buffer(c->vma, t->sb, t->sa);
}

// Image <-> caller rows through a staging buffer; the GPU copy is waited for.
static int image_texels(Tex *e, const Region *g, const NVNcopyRegion *r, uint8_t *mem, int write) {
    if (write) {
        texture_registration_source_clear(e);
        e->material_writable = 1;
        if (!content_write_begin(e, 1)) {
            // WriteTexels is synchronous and has no replay continuation that can retry this required update.
            rt_fatal("vk: WriteTexels cannot preserve the prior contents of texture %#llx", (unsigned long long)e->pub.addr);
            return 0;
        }
        content_image_forget(e);
    }
    static volatile int32_t n_astc, n_ds;
    VkCtx *c = vk_ctx();
    VkImageAspectFlags aspect;
    if (!write) {
        TexRead t;
        if (!texels_read_record(e, g, r, &t)) return 0;
        vk_upload_flush(1);
        texels_read_take(e, g, &t, mem);
        return 1;
    }
    if (!read_aspect(e, &aspect)) {
        log_limited(&n_ds, "texels of packed depth-stencil format %#x are not copied", e->t.d.format);
        return 0;
    }
    // Texture detail: a level the image was made without takes no texels (the storage holds them, vk_write_texels); the
    // others are the image's level g->level - skip, the rectangle unchanged.
    if (g->level < e->pub.skip) return 1;
    uint32_t il = g->level - e->pub.skip;
    if (il >= e->pub.levels) return 0;
    e->had |= HAD_TEXELS, e->sfill = 0;   // its content is no longer the storage's (split fill)
    uint32_t w = (uint32_t)r->width, h = (uint32_t)r->height;
    int rgb = e->f.expand_rgb, astc = e->f.astc_bw != 0, agpu = astc && vk_astc_gpu();
    size_t texels = (size_t)w * h, ib = agpu ? 0 : astc ? 4 : rgb ? (size_t)g->bpb / 3 * 4 : 0;
    size_t slice = ib ? texels * ib : g->wb * g->hb;   // agpu: the raw blocks, decoded by vk_astc_record
    VkBuffer sb;
    VmaAllocation sa;
    uint8_t *stg = vk_staging(slice * (size_t)g->nz, &sb, &sa);
    VkBufferImageCopy *rg = calloc((size_t)g->nz, sizeof *rg);
    for (int z = 0; z < g->nz; z++) {
        uint8_t *s = stg + slice * (size_t)z;
        const uint8_t *m = mem + (size_t)z * g->img;
        if (agpu) {
            for (size_t y = 0; y < g->hb; y++) memcpy(s + y * g->wb, m + y * g->row, g->wb);
        } else if (astc) {
            uint8_t *tight = malloc(g->wb * g->hb);
            for (size_t y = 0; y < g->hb; y++) memcpy(tight + y * g->wb, m + y * g->row, g->wb);
            uint64_t a0 = perf_begin();
            astc_decode_ldr_mt(tight, w, h, e->f.astc_bw, e->f.astc_bh, e->f.astc_srgb, s);
            perf_end(PERF_ASTC, a0);
            free(tight);
        } else if (rgb) {
            for (size_t y = 0; y < g->hb; y++) expand_rgb(e->t.d.format, m + y * g->row, s + y * w * ib, w);
        } else {
            for (size_t y = 0; y < g->hb; y++) memcpy(s + y * g->wb, m + y * g->row, g->wb);
        }
        rg[z] = (VkBufferImageCopy){.bufferOffset = slice * (size_t)z,
                                    .imageSubresource = {aspect, il, g->is3d ? 0 : g->layer0 + (uint32_t)r->zoffset + (uint32_t)z, 1},
                                    .imageOffset = {r->xoffset, r->yoffset, g->is3d ? r->zoffset + z : 0},
                                    .imageExtent = {w, h, 1}};
    }
    ResourceImageScope image_writes = {0};
    resource_image_scope_begin(&image_writes, 0);
    tex_image_prepare(e, e->t.L.size);
    VkCommandBuffer cb = vk_upload_begin();
    vmaFlushAllocation(c->vma, sa, 0, VK_WHOLE_SIZE);
    barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    int done = 0;
    // A BC3 image takes whole 4x4 blocks, or a part that ends on the mip's edge; a region of a 5x5 or 6x6 footprint
    // may end inside a block (vk_astc_record checks the start corner).
    uint32_t mw = e->t.d.width >> g->level, mh = e->t.d.height >> g->level;
    int bc_cut = e->f.astc_bc && (((w & 3) && (uint32_t)r->xoffset + w != (mw ? mw : 1)) ||
                                  ((h & 3) && (uint32_t)r->yoffset + h != (mh ? mh : 1)));
    if (agpu && !bc_cut) {   // bc_cut: nothing recorded, logged below as not decoded
        VkAstcRegion *ar = calloc((size_t)g->nz, sizeof *ar);
        for (int z = 0; z < g->nz; z++)
            ar[z] = (VkAstcRegion){.src = slice * (size_t)z, .w = w, .h = h, .slices = 1, .level = rg[z].imageSubresource.mipLevel,
                                   .layer = rg[z].imageSubresource.baseArrayLayer, .offset = rg[z].imageOffset};
        uint64_t a0 = perf_begin();
        done = vk_astc_record(cb, sb, slice * (size_t)g->nz, ar, g->nz, e->f.astc_bw, e->f.astc_bh, e->f.astc_srgb, e->f.astc_bc,
                              e->pub.image, aspect, VK_NULL_HANDLE);
        perf_end(PERF_ASTC, a0);
        free(ar);
    }
    if (!agpu) vkCmdCopyBufferToImage(cb, sb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)g->nz, rg);
    else if (done <= 0) log_limited(&n_astc, "WriteTexels of ASTC texture %#llx not decoded on the GPU: left as it was",
                                (unsigned long long)e->pub.addr);
    if (!agpu || done > 0) {
        resource_image_written((uint64_t)(uintptr_t)e->pub.image, e->pub.addr);
        if (!++e->content_revision) rt_fatal("vk: texture content revision exhausted");
    }
    barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
    vk_upload_end();
    uint64_t upload = vk_upload_flush(1);
    if (upload && (!agpu || done > 0) && !vk_device_is_lost()) {
        if (e->pub.gpu_owned) own_add(e);
        else image_hold_mapped(e);
    }
    resource_image_scope_end_upload(&image_writes);
    free(rg);
    resource_core_vma_destroy_buffer(c->vma, sb, sa);
    return 1;
}

typedef struct {
    VkImage image;
    RcRegistryPosition writer;
    uint64_t serial, revision, layout;
} TextureCpuReadSource;

static int cpu_texel_region(const tex_t *t, const view_t *v, const NVNcopyRegion *r,
    uint64_t row, uint64_t img, Region *g, size_t *span) {
    if (r->width <= 0 || r->height <= 0 || r->xoffset < 0 || r->yoffset < 0 || r->zoffset ||
        r->depth < 0 || r->depth > 1 || r->width > t->d.width || r->height > t->d.height ||
        r->xoffset > t->d.width - r->width || r->yoffset > t->d.height - r->height ||
        !region_of(t, v, r, row, img, g) || g->level || g->layer0 || g->row < g->wb ||
        g->hb - 1 > (SIZE_MAX - g->wb) / g->row) return 0;
    *span = (g->hb - 1) * g->row + g->wb;
    return 1;
}

static int cpu_texel_layout_handed(const Tex *entry, RcRegistryPosition output) {
    if (entry->sample_general_upload) {
        uint64_t submitted = 0;
        vk_upload_progress(&submitted, NULL);
        return entry->sample_general_upload <= submitted;
    }
    const RcRegistryPosition initialized = entry->sample_general_inline;
    return rc_registry_position_valid(initialized) && rc_registry_position_compare(initialized, output) <= 0 &&
        rc_registry_position_handed(rc_registry_runtime(), initialized);
}

static int cpu_texel_source_current(const Tex *entry, const TextureCpuReadSource *selected) {
    const RcRegistryPosition writer = entry ? entry->native_write : (RcRegistryPosition){0};
    return entry && entry->t.serial == selected->serial && entry->pub.image == selected->image &&
        entry->content_revision == selected->revision && entry->sample_general_revision == selected->layout &&
        entry->wr_fence == selected->writer.scene && !rc_registry_position_compare(writer, selected->writer) &&
        !entry->pending_write && !entry->pin_detached && preserve_pool_contents_handed(entry);
}

int vk_texture_cpu_read_candidate(const tex_t *t, const view_t *v) {
    return t && t->mem && nvn_gpu_only((uintptr_t)t->mem) && t->d.target == NVN_TEXTURE_TARGET_2D &&
        t->d.levels == 1 && t->L.layers == 1 && t->d.samples <= 1 &&
        (t->d.format == NVN_FORMAT_R8 || t->d.format == NVN_FORMAT_RGBA8) &&
        (!v || (!v->set_target && !v->set_dsmode && (!v->set_format || v->format == t->d.format)));
}

static int cpu_texel_cut_current(RcRegistryPosition cut) {
    return rc_registry_position_valid(cut) && cut.scene <= vk_sync_issued() &&
        cut.scene <= vk_sync_handed_fence() &&
        !rc_registry_position_compare(cut, rc_registry_handed_cutoff(rc_registry_runtime()));
}

static VkTextureAliasRead *cpu_texel_alias_capture_locked(const tex_t *t, const NVNcopyRegion *box,
    const Region *region, RcRegistryPosition cut) {
    const uint64_t address = (uintptr_t)t->mem, bytes = t->L.size;
    VkMemSpan span;
    RcInterval *map = NULL;
    if (!bytes || bytes > VK_TEXTURE_ALIAS_MAX_BYTES || bytes > UINT64_MAX - address ||
        !vk_mem_lookup(address, bytes, &span) || span.cls != VK_MCLS_DEVICE) return NULL;
    uint32_t maps = vk_mem_device_intervals(&span, address, bytes, &map);
    if (!maps) { free(map); return NULL; }
    VkTextureAliasRead *alias = calloc(1, sizeof *alias);
    if (!alias) { free(map); return NULL; }
    *alias = (VkTextureAliasRead){.read = cut, .owners = 1, .result.addr = address, .guest_bytes = bytes,
        .workspace_bytes = bytes, .raw_source = span, .raw_output = 1, .cpu_handed = 1,
        .receiver_mapping = map, .mapping_count = maps};
    const uint32_t limit = IMAGE_ALIAS_MAX_WRITE_FRAGMENTS;
    alias->demands = malloc((size_t)limit * sizeof *alias->demands);
    alias->fragments = malloc((size_t)limit * sizeof *alias->fragments);
    if (alias->demands && alias->fragments &&
        texture_alias_demand_box(&t->d, box, (uint32_t)region->bpb, map, maps, address, bytes,
            alias->demands, limit, &alias->demand_count)) return alias;
    image_alias_release(alias);
    return NULL;
}

static RcRegistryResult cpu_texel_alias_sources_locked(VkTextureAliasRead *alias, const Region *region) {
    const uint32_t count = alias->fragment_count;
    if (!count) return RC_REGISTRY_BLOCKED;
    alias->current = malloc((size_t)count * sizeof *alias->current);
    alias->slices = malloc((size_t)count * sizeof *alias->slices);
    if (!alias->current || !alias->slices) return RC_REGISTRY_CAPACITY;
    RcRegistryResult selected = image_alias_capture_sources(alias, 1, NULL);
    if (selected != RC_REGISTRY_OK) return selected;
    alias->upload_offset = (alias->stage_bytes + 15) & ~UINT64_C(15);
    if (alias->upload_offset >= VK_TEXTURE_ALIAS_MAX_BYTES ||
        region->hb > (VK_TEXTURE_ALIAS_MAX_BYTES - alias->upload_offset) / region->wb)
        return RC_REGISTRY_CAPACITY;
    // The tail is CPU-only tight rows; it remains private until all sources and the guest destination are current.
    alias->stage_bytes = alias->upload_offset + region->hb * region->wb;
    return RC_REGISTRY_OK;
}

static int cpu_texel_alias_layouts_handed_locked(const VkTextureAliasRead *alias) {
    for (uint32_t i = 0; i < alias->source_count; ++i) {
        const VkImage image = alias->sources[i].image.image;
        const NativeTextureOutput *owner = nvn_hm_get(&alias_fragment_owners, &image);
        if (!owner || !owner->entry || !cpu_texel_layout_handed(owner->entry, alias->read)) return 0;
    }
    return 1;
}

static VkResult cpu_texel_alias_stage(VkTextureAliasRead *alias) {
    VkTextureAliasStagingProgress progress;
    RcVmaDependency native;
    VkResult ready = vk_texture_alias_read_prepare(&alias, 1, 1, 0, &progress, &native);
    if (ready == VK_NOT_READY && progress.upload && vk_staging_prepare_wait(progress.upload) &&
        image_alias_read_current_at(alias, alias->read))
        ready = vk_texture_alias_read_prepare(&alias, 1, 1, progress.upload, &progress, &native);
    return ready;
}

static VkTextureCpuReadResult cpu_texel_read_composed(const tex_t *t, const view_t *v, const NVNcopyRegion *box,
    uint8_t *dst, uint64_t row, uint64_t img, int replay_ordered, int required, uint64_t *selected_fence) {
    const tex_t original = *t;
    const uint64_t address = (uintptr_t)dst;
    const int guest = address < RT_ADDRESS_LIMIT;
    const VkTextureCpuReadResult declined = required ? VK_TEXTURE_CPU_READ_REFUSED : VK_TEXTURE_CPU_READ_OUTSIDE;
    Region region;
    size_t span;
    if (!replay_ordered || !original.serial || !dst || !cpu_texel_region(&original, v, box, row, img, &region, &span) ||
        span > UINTPTR_MAX - (uintptr_t)dst || (guest && span > RT_ADDRESS_LIMIT - address))
        return declined;

    MemBackingCapture *destination = NULL;
    const uint64_t protection = guest ? mem_protection_serial() : 0;
    const int destination_captured = !guest || mem_backing_capture(address, span, &destination) == RC_BACKING_OK;
    VkTextureCpuReadResult result = declined;
    VkTextureAliasRead *alias = NULL;

    // Close positively accepted older uploads and held scenes before choosing an inclusive CPU cutoff.
    // Registry handoff alone closes recording, while the sync counters prove the queue took the scene.
    vk_upload_flush(0);
    vk_queue_lock();
    const RcRegistryPosition cut = rc_registry_handed_cutoff(rc_registry_runtime());
    const int accepted = cpu_texel_cut_current(cut);
    vk_queue_unlock();
    if (!rc_registry_position_valid(cut) || vk_sync_stopping() || vk_device_is_lost()) goto release;

    lock();
    alias = cpu_texel_alias_capture_locked(&original, box, &region, cut);
    if (!alias) { unlock(); goto release; }
    const uint32_t limit = IMAGE_ALIAS_MAX_WRITE_FRAGMENTS;
    RcRegistryResult snapshot = image_alias_snapshot(alias, NULL, 0, cut, alias->fragments, limit, &alias->fragment_count);
    const int required_coverage = rc_registry_native_image_handed_requires_coverage(rc_registry_runtime(),
        alias->demands, alias->demand_count, cut);
    if (snapshot == RC_REGISTRY_OK || required_coverage) result = VK_TEXTURE_CPU_READ_REFUSED;
    if (!accepted) { unlock(); goto release; }
    uint64_t raw_fill = 0;
    if (snapshot == RC_REGISTRY_BLOCKED) {
        const RcRegistryResult raw = vk_mem_image_alias_baseline_capture_handed(alias->result.addr, alias->guest_bytes,
            alias->receiver_mapping, alias->mapping_count, cut, &alias->baseline, &raw_fill);
        if (raw != RC_REGISTRY_OK) snapshot = raw;
    }
    unlock();
    if (alias->baseline) result = VK_TEXTURE_CPU_READ_REFUSED;
    if (!destination_captured) goto release;

    if (alias->baseline) {
        if (!raw_fill || !vk_staging_prepare_wait(raw_fill)) goto release;
        lock();
        uint32_t spans_count;
        const RcRegistryBufferSpan *spans = vk_mem_image_alias_baseline_spans(alias->baseline, &spans_count);
        if (!spans_count || !vk_mem_image_alias_baseline_current(alias->baseline) ||
            !image_alias_guest_mapping_current(alias->result.addr, alias->guest_bytes, alias->receiver_mapping,
                alias->mapping_count)) snapshot = RC_REGISTRY_STALE;
        else snapshot = image_alias_snapshot(alias, spans, spans_count, cut, alias->fragments, limit, &alias->fragment_count);
        unlock();
    }
    if (snapshot != RC_REGISTRY_OK) goto release;

    lock();
    const RcRegistryResult sources = cpu_texel_alias_sources_locked(alias, &region);
    unlock();
    if (sources != RC_REGISTRY_OK || !cpu_texel_cut_current(cut) ||
        (vk_sync_fence_done() < cut.scene && !vk_sync_fence_wait(cut.scene, UINT64_MAX)) ||
        !image_alias_read_current_at(alias, cut)) goto release;
    const VkResult staged = cpu_texel_alias_stage(alias);
    if (staged != VK_SUCCESS) {
        if (staged == VK_ERROR_DEVICE_LOST) vk_device_lost_check(staged, "ReadTexels mixed staging");
        goto release;
    }

    lock();
    if (vk_sync_stopping() || vk_device_is_lost() || !image_alias_read_current_at(alias, cut) ||
        !cpu_texel_alias_layouts_handed_locked(alias)) {
        unlock();
        goto release;
    }
    VkCommandBuffer command = vk_upload_begin();
    const uint64_t sequence = vk_upload_recording_sequence(command);
    if (!sequence) rt_fatal("vk: ReadTexels readback has no upload sequence");
    image_alias_record_copies(alias, command);
    vk_upload_end();
    const uint64_t flushed = vk_upload_flush(1);
    uint64_t submitted = 0, completed = 0;
    vk_upload_progress(&submitted, &completed);
    if (flushed < sequence || submitted < sequence || completed < sequence) {
        vk_upload_defer_release(sequence, image_alias_release, alias);
        alias = NULL;
        unlock();
        goto release;
    }
    VkResult visible = vmaInvalidateAllocation(vk_ctx()->vma, alias->staging.allocation, 0, alias->upload_offset);
    if (visible == VK_ERROR_DEVICE_LOST) vk_device_lost_check(visible, "ReadTexels mixed invalidate");
    uint8_t *const rows = alias->staging.map + alias->upload_offset;
    if (visible == VK_SUCCESS && !vk_sync_stopping() && !vk_device_is_lost() &&
        image_alias_compose_guest(alias) &&
        !nvn_texels_box(&original.d, 0, 0, (uint32_t)region.x0, (uint32_t)region.y0, 0, (uint32_t)region.wb,
            (uint32_t)region.hb, alias->workspace, rows, region.wb, 1) &&
        image_alias_read_current_at(alias, cut)) {
        const int held = guest && mem_backing_write_hold(destination);
        if (!guest || (held && mem_protection_range_unchanged(address, span, protection))) {
            for (size_t y = 0; y < region.hb; ++y) memcpy(dst + y * region.row, rows + y * region.wb, region.wb);
            *selected_fence = cut.scene;
            result = VK_TEXTURE_CPU_READ_READY;
        }
        if (held) mem_read_release();
    }
    unlock();

release:
    if (alias) image_alias_release(alias);
    mem_backing_release(&destination);
    return result != VK_TEXTURE_CPU_READ_READY && (vk_sync_stopping() || vk_device_is_lost()) ?
        VK_TEXTURE_CPU_READ_STOPPED : result;
}

VkTextureCpuReadResult vk_texture_cpu_read_texels(const tex_t *t, const view_t *v, const NVNcopyRegion *r,
    uint8_t *dst, uint64_t row, uint64_t img, int replay_ordered, uint64_t *selected_fence) {
    if (!vk_texture_cpu_read_candidate(t, v)) return VK_TEXTURE_CPU_READ_OUTSIDE;
    if (vk_sync_stopping() || vk_device_is_lost()) return VK_TEXTURE_CPU_READ_STOPPED;

    const NVNcopyRegion requested = *r;
    TexKey key;
    make_key(t, &key);
    lock();
    const Tex *entry = nvn_hm_get(&by_key, &key);
    const VkFormat format = t->d.format == NVN_FORMAT_R8 ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
    const int projected = entry && entry->alias_fragment_owner && entry->alias_full_count &&
        entry->pub.format == format && entry->pub.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
        entry->pub.type == VK_IMAGE_TYPE_2D && entry->pub.scale == 1 && !entry->pub.skip &&
        entry->pub.samples == 1 && entry->pub.levels == 1 && entry->pub.layers == 1 && !entry->pub.fb_learned &&
        (entry->pub.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (!entry || (projected && rc_registry_position_handed(rc_registry_runtime(), entry->native_write) &&
            !preserve_pool_contents_handed(entry))) {
        unlock();
        return cpu_texel_read_composed(t, v, &requested, dst, row, img, replay_ordered, projected, selected_fence);
    }
    if (!projected) {
        unlock();
        return VK_TEXTURE_CPU_READ_OUTSIDE;
    }
    if (!replay_ordered) {
        unlock();
        return VK_TEXTURE_CPU_READ_REFUSED;
    }
    const TextureCpuReadSource selected = {.image = entry->pub.image, .writer = entry->native_write,
        .serial = t->serial, .revision = entry->content_revision, .layout = entry->sample_general_revision};
    Region g;
    size_t span;
    const uint64_t address = (uintptr_t)dst;
    const int guest = address < RT_ADDRESS_LIMIT;
    if (!dst || !cpu_texel_region(t, v, &requested, row, img, &g, &span) ||
        span > UINTPTR_MAX - (uintptr_t)dst || (guest && span > RT_ADDRESS_LIMIT - address) ||
        !t->serial || entry->t.serial != selected.serial || !selected.image || !selected.revision || !selected.layout ||
        !rc_registry_position_valid(selected.writer) || selected.writer.scene != entry->wr_fence ||
        entry->pub.width != (uint32_t)t->d.width || entry->pub.height != (uint32_t)t->d.height ||
        !image_alias_source_current(entry)) {
        unlock();
        return VK_TEXTURE_CPU_READ_REFUSED;
    }
    VkMemoryImageHold *hold = vk_mem_image_hold(selected.image);
    const uint64_t protection = guest ? mem_protection_serial() : 0;
    MemBackingCapture *destination = NULL;
    const int destination_captured = !guest ||
        mem_backing_capture(address, span, &destination) == RC_BACKING_OK;
    unlock();

    VkTextureCpuReadResult result = VK_TEXTURE_CPU_READ_REFUSED;
    const uint64_t fence = selected.writer.scene;
    if (!destination_captured || vk_sync_stopping() || vk_device_is_lost() || fence > vk_sync_issued() ||
        (vk_sync_fence_done() < fence && !vk_sync_fence_wait(fence, UINT64_MAX))) goto release;

    lock();
    Tex *current = nvn_hm_get(&by_key, &key);
    RcRegistryPosition output = selected.writer;
    output.ordinal |= 1;
    // The CPU request owns the originally selected producer, even if later recording updates this address.
    // Wait by its exact scene, then prove the same image and coverage before reading from the queue.
    if (!vk_sync_stopping() && !vk_device_is_lost() && !vk_mem_image_hold_retired(hold) &&
        rc_registry_position_handed(rc_registry_runtime(), output) && cpu_texel_source_current(current, &selected) &&
        cpu_texel_layout_handed(current, output)) {
        TexRead data;
        if (texels_read_record(current, &g, &requested, &data)) {
            const uint64_t submitted = vk_upload_flush(1);
            const int source_current = submitted && !vk_sync_stopping() && !vk_device_is_lost() &&
                cpu_texel_source_current(current, &selected);
            const VkResult visibility = source_current ? vmaInvalidateAllocation(vk_ctx()->vma,
                data.sa, 0, VK_WHOLE_SIZE) : VK_NOT_READY;
            if (visibility == VK_ERROR_DEVICE_LOST) vk_device_lost_check(visibility, "ReadTexels staging");
            const int held = guest && visibility == VK_SUCCESS && mem_backing_write_hold(destination);
            if (visibility == VK_SUCCESS && (!guest ||
                (held && mem_protection_range_unchanged(address, span, protection)))) {
                texels_read_copy_rows(current, &g, &data, dst);
                *selected_fence = fence;
                result = VK_TEXTURE_CPU_READ_READY;
            }
            if (held) mem_read_release();
            if (submitted) resource_core_vma_destroy_buffer(vk_ctx()->vma, data.sb, data.sa);
            else vk_defer_buffer(data.sb, data.sa);
        }
    }
    unlock();

release:
    mem_backing_release(&destination);
    vk_mem_image_release(hold);
    return result == VK_TEXTURE_CPU_READ_REFUSED && (vk_sync_stopping() || vk_device_is_lost()) ?
        VK_TEXTURE_CPU_READ_STOPPED : result;
}

static void zero_rows(const Region *g, uint8_t *dst) {
    for (int z = 0; z < g->nz; z++)
        for (size_t y = 0; y < g->hb; y++) memset(dst + (size_t)z * g->img + y * g->row, 0, g->wb);
}

int vk_texture_read_image(const tex_t *t, const view_t *v, const NVNcopyRegion *r, uint8_t *dst, uint64_t row, uint64_t img) {
    Region g;
    if (!t || !region_of(t, v, r, row, img, &g)) return 0;
    lock();
    Tex *e = entry_of(t);
    int ok = 0;
    if (e) {
        make_fresh(e);
        ok = image_texels(e, &g, r, dst, 0);
    }
    unlock();
    if (!ok) zero_rows(&g, dst);
    return ok;
}

// ReadTexels: the pool bytes are the content of a mirrored texture the GPU has not rendered into; every other texture
// is read back from its image.
void vk_read_texels(const tex_t *t, const view_t *v, const NVNcopyRegion *r, uint8_t *dst, uint64_t row, uint64_t img) {
    static volatile int32_t n_bad;
    Region g;
    if (!region_of(t, v, r, row, img, &g)) {
        log_limited(&n_bad, "ReadTexels: invalid region %d,%d,%d %dx%dx%d (format %#x)", r->xoffset, r->yoffset,
                    r->zoffset, r->width, r->height, r->depth, t->d.format);
        return;
    }
    lock();
    Tex *e = entry_of(t);
    int ok = 0;
    if (e && e->pub.mirrored && !e->pub.gpu_owned) ok = storage_texels(t, &g, r, dst, NULL);
    else if (e) {
        make_fresh(e);
        ok = image_texels(e, &g, r, dst, 0);
    }
    unlock();
    if (!ok) zero_rows(&g, dst);
}

// WriteTexels: a mirrored texture gets the texels in its pool bytes (and in its image once the GPU owns it); every
// other texture in its image.
void vk_write_texels(const tex_t *t, const view_t *v, const NVNcopyRegion *r, const uint8_t *src, uint64_t row, uint64_t img) {
    static volatile int32_t n_bad;
    Region g;
    if (!region_of(t, v, r, row, img, &g) || (v && v->set_format && v->format != t->d.format)) {
        log_limited(&n_bad, "WriteTexels: invalid region %d,%d,%d %dx%dx%d or view format (format %#x)", r->xoffset,
                    r->yoffset, r->zoffset, r->width, r->height, r->depth, t->d.format);
        return;
    }
    lock();
    Tex *e = entry_of(t);
    if (e) content_image_forget(e);
    if (e && e->pub.mirrored) {
        uint64_t address = (uintptr_t)t->mem, cutoff = mem_mapping_serial();
        MemBackingCapture *mapping = NULL;
        mem_backing_capture(address, t->L.size, &mapping);
        int held = mapping ? mem_backing_read_hold(mapping) : mem_read_hold(address, t->L.size);
        int written = 0;
        if (held && mem_mapping_range_unchanged(address, t->L.size, cutoff)) {
            TextureCpuWrites writes = {.mapping = mapping, .address = address, .size = t->L.size};
            texel_overwrite_begin(&writes);
            written = storage_texels(t, &g, r, (uint8_t *)src, &writes);
        }
        if (held) mem_read_release();
        mem_backing_release(&mapping);
        if (!written)
            log_limited(&n_bad, "WriteTexels: region outside level %u of texture %#llx", g.level, (unsigned long long)e->pub.addr);
        if (e->pub.gpu_owned) image_texels(e, &g, r, (uint8_t *)src, 1);
        else if (e->uploaded) e->wt_n++;
    } else if (e) {
        image_texels(e, &g, r, (uint8_t *)src, 1);
    }
    unlock();
}

void vk_write_packaged_texture(const tex_t *t, const void *src) {
    if (!t->L.size) return;
    uint64_t address = (uintptr_t)t->mem;
    // Hold texture selection and the mapped destination across the store. Completion after the cutoff, active
    // GPU writers and detached mappings cannot be reconciled by this CPU replacement.
    lock();
    MemBackingCapture *mapping = NULL;
    mem_backing_capture(address, t->L.size, &mapping);
    int held = mem_backing_read_hold(mapping);
    TextureCpuWrites writes = {.mapping = mapping, .address = address, .size = t->L.size};
    if (held) texel_overwrite_begin(&writes);
    memcpy(t->mem, src, (size_t)t->L.size);
    if (held) {
        notify_texel_store(&writes, 0, t->L.size);
        mem_read_release();
    } else vk_guest_written(address, t->L.size);
    mem_backing_release(&mapping);
    unlock();
}

// ---------------------------------------------------------------- CPU reads of GPU-written storage
// A mirrored texture the GPU rendered into holds its texels in its image only; its storage keeps what the CPU last put
// there. The game may still read that storage with the CPU: NX2navi moves its generated grass maps between pools with
// memcpy once the GPU is done, and the copy then carried zeros. Such a read writes the image back first.
//
// Every level and layer of every texture in v is copied to staging in one upload batch with one wait: one GPU round
// trip per level and layer took 0.1 ms each, and a 260x260 grass map has 9 levels. The storage is then written in the
// order of v, so where two textures share storage the later one wins.
typedef struct {
    Tex *e;
    Region g;
    NVNcopyRegion r;
    TexRead t;
} WbPart;

// Validate every slice through the copy routine's own geometry checks, without touching storage. The empty box
// at the requested bottom-right corner proves the complete nonempty box fits; zero rows execute no memory access.
static int write_back_storage_valid(const tex_t *t, const Region *g, const NVNcopyRegion *r) {
    uint64_t xend = (uint64_t)g->x0 + g->wb, yend = (uint64_t)g->y0 + g->hb;
    if (xend > UINT32_MAX || yend > UINT32_MAX) return 0;
    for (int z = 0; z < g->nz; z++) {
        unsigned layer = g->is3d ? 0 : g->layer0 + (unsigned)r->zoffset + (unsigned)z;
        uint32_t slice = g->is3d ? (uint32_t)(r->zoffset + z) : 0;
        if (nvn_texels_box_ranges(&t->d, g->level, layer, (uint32_t)g->x0, (uint32_t)g->y0, slice,
                                  (uint32_t)g->wb, (uint32_t)g->hb, NULL, NULL)) return 0;
    }
    return 1;
}

static int visible_texel_range_order(const void *left, const void *right) {
    uint64_t a = ((const RcSourceRange *)left)->offset, b = ((const RcSourceRange *)right)->offset;
    return a == b ? 0 : a < b ? -1 : 1;
}

static void readback_image_holds(Tex *e, TextureCpuWrites *writes) {
    uint32_t mapped = !e->image_device_count && e->image_host_backing ? e->image_mapped_hold_count : 0;
    uint32_t total = mapped + !!e->image_authority.id;
    RcRegistry *core = rc_registry_runtime();
    if (total && writes->collect && writes->count) {
        qsort(writes->ranges, writes->count, sizeof *writes->ranges, visible_texel_range_order);
        uint32_t merged = 0;
        for (uint32_t i = 0; i < writes->count; i++) {
            RcSourceRange span = writes->ranges[i];
            RcSourceRange *last = merged ? &writes->ranges[merged - 1] : NULL;
            if (last && span.offset <= last->offset + last->size) {
                uint64_t end = span.offset + span.size;
                if (end > last->offset + last->size) last->size = end - last->offset;
            } else writes->ranges[merged++] = span;
        }
        RcRegistryImageWriteExtent local[4];
        RcRegistryImageWriteExtent *targets = total <= sizeof local / sizeof *local ? local : calloc(total, sizeof *targets);
        if (targets) {
            uint32_t count;
            const RcInterval *intervals = image_backing_intervals(e, &count);
            if (mapped && count != mapped) rt_fatal("vk: image readback lost its typed mapping");
            for (uint32_t i = 0; i < mapped; i++)
                targets[i] = (RcRegistryImageWriteExtent){intervals[i], e->image_mapped_holds[i]};
            if (e->image_authority.id)
                targets[mapped] = (RcRegistryImageWriteExtent){
                    {e->pub.addr, 0, {RC_GUEST_COMPATIBILITY_BACKING, e->pub.addr, e->t.L.size}}, e->image_authority};
            RcRegistryResult result = rc_registry_image_hold_readback(core, (uint64_t)(uintptr_t)e->pub.image,
                                                                      targets, total, writes->ranges, merged);
            if (targets != local) free(targets);
            if (result == RC_REGISTRY_OK) {
                e->image_authority = (RcRegistryWrite){0};
                if (mapped) {
                    free(e->image_mapped_holds);
                    e->image_mapped_holds = NULL;
                    e->image_mapped_hold_count = 0;
                }
            }
        }
    }
    if (e->image_authority.id) {
        rc_registry_hold_release(core, e->image_authority, 0);
        e->image_authority = (RcRegistryWrite){0};
    }
    image_holds_end(e);
}

static void write_back_n(Tex **v, int n) {
    if (n <= 0) return;
    int np = 0, cap = 0;
    WbPart *p = NULL;
    struct WriteState { int first, count, failed; uint64_t mapping; } *state = calloc((size_t)n, sizeof *state);
    if (!state) rt_fatal("vk: out of memory for texture write-back status");
    for (int i = 0; i < n; i++) {
        Tex *e = v[i];
        state[i].first = np;
        state[i].mapping = mem_mapping_serial();
        const nvn_texdesc *d = &e->t.d;
        int linear = nvn_tex_is_linear(d), is3d = d->target == NVN_TEXTURE_TARGET_3D;
        uint32_t levels = linear ? 1 : e->pub.levels + e->pub.skip, layers = linear || is3d ? 1 : e->pub.layers;
        for (uint32_t lv = linear ? 0 : e->pub.skip; lv < levels; lv++)   // the game's levels the image holds
            for (uint32_t ly = 0; ly < layers; ly++) {
                if (np == cap) {
                    cap = cap ? cap * 2 : 16;
                    if (!(p = realloc(p, sizeof *p * (size_t)cap))) rt_fatal("vk: out of memory for a texture write-back");
                }
                WbPart *q = &p[np];
                view_t vw = {.set_levels = 1, .set_layers = 1, .base_level = (uint8_t)lv, .min_layer = (uint16_t)ly};
                q->e = e;
                q->r = (NVNcopyRegion){.width = (int)mip(d->width, lv),
                                       .height = d->target == 0 || d->target == 3 ? 1 : (int)mip(d->height, lv),
                                       .depth = is3d ? (int)mip(d->depth, lv) : 1};
                if (region_of(&e->t, &vw, &q->r, 0, 0, &q->g) && write_back_storage_valid(&e->t, &q->g, &q->r) &&
                    texels_read_record(e, &q->g, &q->r, &q->t)) np++, state[i].count++;
                else state[i].failed = 1;
            }
    }
    if (np) vk_upload_flush(1);
    for (int i = 0; i < n; i++) {
        Tex *e = v[i];
        int held = !state[i].failed && state[i].count &&
            (e->image_host_backing ? mem_backing_read_hold(e->image_host_backing) : mem_read_hold(e->pub.addr, e->t.L.size));
        // Mapping changes while the GPU read-back ran mean these bytes no longer belong to this image. Keep the
        // image authoritative and drain its staging without overwriting replacement memory or claiming success.
        uint64_t cutoff = e->image_host_backing ? state[i].mapping : e->image_host_cutoff;
        int copy = held && cutoff && mem_mapping_range_unchanged(e->pub.addr, e->t.L.size, cutoff);
        TextureCpuWrites writes = {.mapping = e->image_host_backing, .address = e->pub.addr, .size = e->t.L.size, .collect = 1};
        for (int k = state[i].first, end = k + state[i].count; k < end; k++) {
            WbPart *q = &p[k];
            uint8_t *buf = malloc(q->g.img * (size_t)q->g.nz);
            if (!buf) rt_fatal("vk: out of memory for a texture write-back");
            texels_read_take(q->e, &q->g, &q->t, buf);
            // All immutable layout checks passed before the first store, and the mapping is held across every
            // slice. Failure here is an internal contradiction, not recoverable mapping churn.
            if (copy && !storage_texels(&q->e->t, &q->g, &q->r, buf, &writes))
                rt_fatal("vk: validated texture write-back layout changed");
            free(buf);
        }
        if (copy) {
            readback_image_holds(e, &writes);
            e->gpu_dirty = 0;
        }
        if (held) mem_read_release();
        free(writes.ranges);
    }
    free(p);
    free(state);
}

// Mirrored textures overlapping [addr, addr+size) that the GPU wrote since their last write-back.
static int owned_dirty(uint64_t addr, uint64_t size, Tex **hit) {
    int n = 0;
    for (int i = owned_lower(addr > max_owned ? addr - max_owned : 0); i < nowned && owned[i]->pub.addr < addr + size; i++) {
        Tex *e = owned[i];
        if (__atomic_load_n(&e->gpu_dirty, __ATOMIC_RELAXED) && e->pub.addr + e->t.L.size > addr) {
            if (!hit) return 1;
            hit[n++] = e;
        }
    }
    return n;
}

const VkTexImage *vk_texture_at_locked(const VkTexImage *img, VkFormat format) {
    for (Tex *p = nvn_hm_get(&by_addr, &((Tex *)img)->key.addr); p; p = p->next_at)
        if (!p->released && p->pub.format == format && p->pub.width == img->width && p->pub.height == img->height)
            return &p->pub;
    return NULL;
}

// An actual storage-writing command was recorded against this already prepared image (texture lock held).
// Binding or preparing a descriptor alone must not call this: deferred or failed draws have not written anything.
void vk_texture_storage_bound_locked(const VkTexImage *img) {
    vk_dlaa_hud_write(img->image);
    Tex *e = (Tex *)img;   // pub is the first member
    texture_registration_source_clear(e);
    e->native_write = vk_exec_resource_position();
    if (!++e->content_revision) rt_fatal("vk: texture content revision exhausted");
    e->material_writable = 1;
    content_image_forget(e);
    e->chash_ok = 0;
    e->upload_mapping = 0;
    memset(&e->source_stamp, 0, sizeof e->source_stamp);
    uint64_t f = vk_exec_recording_fence();
    if (f > e->wr_fence) e->wr_fence = f;
    // Preserve compute's existing CPU refresh/write-back policy. A dirty page cannot prove that the CPU replaced
    // every texel the shader wrote. These mixed-authority images and their overlapping aliases stay outside the
    // immutable source/material path until that finer ownership is represented explicitly.
    own_add(e);
    image_bound_written(e);
}

// A draw retains only value identifiers while preparing other bindings. A pool can retire its texture meanwhile;
// never dereference a saved Tex pointer or transfer the old command's authority to a replacement at that address.
static int texture_color_blit_complete(const Tex *e, const VkTextureColorBlitSource *source, const VkImageBlit *blit) {
    if (!source->hold || !source->mapping_count || e->pub.gone || e->pub.image != source->image ||
        e->pub.addr != source->address || e->t.serial != source->serial || e->t.L.size != source->bytes ||
        e->pub.format != source->format || e->pub.width != source->extent.width || e->pub.height != source->extent.height ||
        e->image_private_mapping_count != source->mapping_count || e->image_mapped_hold_count != source->mapping_count ||
        rc_registry_position_compare(source->read, vk_exec_resource_position())) return 0;
    VkImageSubresourceLayers subresource = blit->dstSubresource;
    if (subresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT || subresource.mipLevel || subresource.baseArrayLayer ||
        subresource.layerCount != 1 || blit->dstOffsets[0].x || blit->dstOffsets[0].y || blit->dstOffsets[0].z ||
        blit->dstOffsets[1].x != (int32_t)source->extent.width ||
        blit->dstOffsets[1].y != (int32_t)source->extent.height || blit->dstOffsets[1].z != 1) return 0;
    for (uint32_t i = 0; i < source->mapping_count; ++i) {
        const RcInterval expected = source->mapping[i], current = e->image_private_mapping[i];
        if (expected.address != current.address || expected.mapping != current.mapping ||
            !rc_range_equal(expected.range, current.range)) return 0;
    }
    return 1;
}

static void texture_storage_written(VkImage image, uint64_t addr,
                                    const VkTextureColorBlitSource *output, const VkImageBlit *blit) {
    if (!image) return;
    lock();
    for (Tex *e = nvn_hm_get(&by_addr, &addr); e; e = e->next_at) {
        if (e->pub.image != image) continue;
        vk_texture_storage_bound_locked(&e->pub);
        if (output && texture_color_blit_complete(e, output, blit)) {
            const VkImageSubresourceRange color = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            image_alias_planes_written_locked(e, &color);
        } else {
            resource_effects_image_trace_details(NULL, (uint64_t)(uintptr_t)image,
                (ResourceImageTraceDetails){.format = e->pub.format, .projection = RESOURCE_IMAGE_TRACE_LEGACY_WRITE,
                                            .placement = texture_trace_placement(e)});
        }
        break;
    }
    unlock();
}

void vk_texture_storage_written(VkImage image, uint64_t addr) {
    texture_storage_written(image, addr, NULL, NULL);
}

void vk_texture_storage_blit_written(const VkTextureColorBlitSource *output, const VkImageBlit *blit) {
    texture_storage_written(output->image, output->address, output, blit);
}

int vk_texture_image_effect(VkImage image, uint64_t addr, RcSourceRange *range, RcRegistryImageBinding *owner) {
    if (!range || !owner) return 0;
    *range = (RcSourceRange){0}; *owner = (RcRegistryImageBinding){0};
    if (!image) return 0;
    lock();
    for (Tex *e = nvn_hm_get(&by_addr, &addr); e; e = e->next_at) {
        if (e->pub.image != image || e->pub.gone || e->pub.addr != addr) continue;
        RcSourceRange exact = {1, addr, e->t.L.size};
        if (!rc_range_valid(exact)) break;
        *range = exact;
        if (e->image_authority.id && rc_registry_image_hold_covers(rc_registry_runtime(), e->image_authority, exact))
            *owner = (RcRegistryImageBinding){(uint64_t)(uintptr_t)image, e->image_authority};
        touch(e);
        vk_texture_use_images(&image, 1);
        break;
    }
    unlock();
    return range->size != 0;
}

int vk_texture_image_binding(VkImage image, uint64_t addr, uint64_t size, RcRegistryImageBinding *out,
                             RcRegistryImageWriteExtent **extents, uint32_t *count) {
    if (!out || !extents || !count) return 0;
    *out = (RcRegistryImageBinding){0};
    *extents = NULL;
    *count = 0;
    if (!image || !size) return 0;
    lock();
    for (Tex *e = nvn_hm_get(&by_addr, &addr); e; e = e->next_at) {
        if (e->pub.image != image || e->pub.gone || e->pub.addr != addr || e->t.L.size != size) continue;
        RcRegistryImageBinding binding = {(uint64_t)(uintptr_t)image, e->image_authority};
        // A live range owner can retain this write obligation even when its older typed image identity was
        // revoked. The producer registry independently checks exact image identity before authorizing reuse.
        if (rc_registry_image_hold_covers(rc_registry_runtime(), e->image_authority,
                                         (RcSourceRange){1, addr, size})) *out = binding;
        uint32_t extent_count;
        const RcInterval *intervals = image_backing_intervals(e, &extent_count);
        RcRegistryImageWriteExtent *copy = extent_count ? calloc(extent_count, sizeof *copy) : NULL;
        if (copy) {
            for (uint32_t i = 0; i < extent_count; i++) {
                copy[i].interval = intervals[i];
                if (e->image_mapped_holds && i < e->image_mapped_hold_count) copy[i].hold = e->image_mapped_holds[i];
            }
            *extents = copy;
            *count = extent_count;
        }
        break;
    }
    unlock();
    return out->image != 0;
}

uint64_t vk_texture_last_write(const tex_t *t) {
    lock();
    Tex *e = entry_of(t);
    uint64_t f = e ? e->wr_fence : 0;
    unlock();
    return f;
}

size_t vk_texture_texel_span(const tex_t *t, const view_t *v, const NVNcopyRegion *r, uint64_t row, uint64_t img) {
    Region g;
    if (!region_of(t, v, r, row, img, &g)) return 0;
    return (size_t)(g.nz - 1) * g.img + (g.hb - 1) * g.row + g.wb;
}

int vk_texture_cpu_stale(uint64_t addr, uint64_t size) {
    if (!size || !__atomic_load_n(&nowned, __ATOMIC_ACQUIRE)) return 0;
    plat_mutex_lock_shared(&owned_lock);
    int dirty = owned_dirty(addr, size, NULL);
    plat_mutex_unlock_shared(&owned_lock);
    return dirty;
}

// The newest submission recorded to write a GPU-written mirrored texture overlapping [addr, addr+size); 0: none.
uint64_t vk_texture_dirty_fence(uint64_t addr, uint64_t size) {
    if (!size || !__atomic_load_n(&nowned, __ATOMIC_ACQUIRE)) return 0;
    lock();
    uint64_t f = 0;
    for (int i = owned_lower(addr > max_owned ? addr - max_owned : 0); i < nowned && owned[i]->pub.addr < addr + size; i++) {
        const Tex *e = owned[i];
        if (!e->gpu_dirty || e->pub.addr + e->t.L.size <= addr) continue;
        if (e->gpu_fence > f) f = e->gpu_fence;
        if (e->wr_fence > f) f = e->wr_fence;
    }
    unlock();
    return f;
}

// The image is the newest content only while nothing wrote the storage since the GPU render: NX2navi finalizes grass maps,
// reuses their storage for new data and memcpys that data on, and writing the old image back first handed the copy
// a stale map or stale resource bytes (wrong textures in the distance). Every hit is checked before any is written
// back, since a write-back is itself a CPU write to storage another hit may share; the hits then go back oldest render
// first, so where two descriptors share storage the newer render wins.
void vk_texture_write_back(uint64_t addr, uint64_t size) {
    lock();
    Tex **hit = malloc(sizeof *hit * (size_t)(nowned + 1));
    if (!hit) rt_fatal("vk: out of memory for a texture write-back");
    int n = owned_dirty(addr, size, hit), k = 0;   // owned[] cannot change while tex_lock is held
    for (int i = 0; i < n; i++) {
        uint32_t now;
        if (storage_rewritten(hit[i], hit[i]->gpu_gen, &now) == 1) hit[i]->gpu_dirty = 0;
        else hit[k++] = hit[i];
    }
    for (int i = 1; i < k; i++)
        for (int j = i; j > 0 && hit[j - 1]->gpu_seq > hit[j]->gpu_seq; j--) {
            Tex *x = hit[j];
            hit[j] = hit[j - 1], hit[j - 1] = x;
        }
    write_back_n(hit, k);
    for (int i = 0; i < k; i++) perf_count(PERF_CNT_WB);
    for (int i = k; i < n; i++) perf_count(PERF_CNT_WB_SKIP);
    free(hit);
    unlock();
}

// NX2navi's grass system renders a 128x128 RGBA8 map of cut and trampled grass into a CPU-cached pool every frame and its
// CPU code reads the pool bytes without nvnMemoryPoolInvalidateMappedRange (cut reactions: blades, insects, the cut
// itself). On the Switch the bytes are there once the frame's fence has passed. So when the
// CPU waits for a fence, mirrored targets rendered by work up to that fence go back to their storage (wb_wanted:
// targets over wb_limit only when not drawn every frame), unless the CPU rewrote it since. Targets drawn every frame
// still go back on an invalidate, memcpy or ReadTexels.
int vk_texture_small_dirty(void) { return __atomic_load_n(&small_pending, __ATOMIC_ACQUIRE); }

// NX2NAVI_TRACE=gfx: a dirty target the fence write-back leaves alone because it is over the limit and drawn every frame
// (what a CPU read after the wait would miss), or sends back although it is over the default limit. One line per
// target address and outcome; the table is small and a full one stops logging.
static void wb_note(const Tex *e, int skipped) {
    static uint64_t seen[2][64];
    static int n_seen[2];
    for (int i = 0; i < n_seen[skipped]; i++)
        if (seen[skipped][i] == e->pub.addr) return;
    if (n_seen[skipped] == 64) return;
    seen[skipped][n_seen[skipped]++] = e->pub.addr;
    const pool_t *p = e->t.pool;
    unsigned fl = p ? p->flags : 0;
    rt_log("vk: fence write-back %s %#llx %ux%u fmt %#x size %llu pool %s (limit %llu)",
           skipped ? "skipped-drawn-every-frame" : "over-default", (unsigned long long)e->pub.addr, e->t.d.width, e->t.d.height,
           e->t.d.format, (unsigned long long)e->t.L.size,
           !p ? "none" : (fl & NVN_MEMORY_POOL_FLAGS_CPU_CACHED) ? "cpu-cached" : (fl & NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED) ? "cpu-uncached" : "other",
           (unsigned long long)wb_limit);
}

void vk_texture_write_back_small(uint64_t fence) {
    lock();
    wb_cfg_init();
    __atomic_store_n(&small_pending, 0, __ATOMIC_RELAXED);
    plat_mutex_lock_shared(&owned_lock);
    int n = 0, later = 0;
    for (int i = 0; i < nowned; i++) n += owned[i]->gpu_dirty && wb_wanted(owned[i]);
    Tex **hit = n ? malloc(sizeof *hit * (size_t)n) : NULL;
    if (n && !hit) rt_fatal("vk: out of memory for a texture write-back");
    n = 0;
    for (int i = 0; i < nowned; i++) {
        Tex *e = owned[i];
        if (!e->gpu_dirty) continue;
        if (!wb_wanted(e)) {
            if (wb_trace && e->gpu_fence <= fence) {
                wb_note(e, 1);
                perf_count(PERF_CNT_WB_SKIP);
            }
            continue;
        }
        if (e->gpu_fence > fence) later = 1;
        else {
            if (wb_trace && e->t.L.size > WB_SMALL_DEFAULT) wb_note(e, 0);
            hit[n++] = e;
        }
    }
    plat_mutex_unlock_shared(&owned_lock);
    if (later) __atomic_store_n(&small_pending, 1, __ATOMIC_RELEASE);
    int k = 0;
    for (int i = 0; i < n; i++) {
        uint32_t now;
        if (storage_rewritten(hit[i], hit[i]->gpu_gen, &now) == 1) hit[i]->gpu_dirty = 0;
        else hit[k++] = hit[i];
    }
    for (int i = 1; i < k; i++)
        for (int j = i; j > 0 && hit[j - 1]->gpu_seq > hit[j]->gpu_seq; j--) {
            Tex *x = hit[j];
            hit[j] = hit[j - 1], hit[j - 1] = x;
        }
    write_back_n(hit, k);
    for (int i = 0; i < k; i++) perf_count(PERF_CNT_WB);
    for (int i = k; i < n; i++) perf_count(PERF_CNT_WB_SKIP);
    free(hit);
    unlock();
}

// ---------------------------------------------------------------- samplers (LAS textures.c)
static VkCompareOp compare_op(uint32_t f) {
    switch (f) {
    case NVN_COMPARE_FUNC_NEVER: return VK_COMPARE_OP_NEVER;
    case NVN_COMPARE_FUNC_LESS: return VK_COMPARE_OP_LESS;
    case NVN_COMPARE_FUNC_EQUAL: return VK_COMPARE_OP_EQUAL;
    case NVN_COMPARE_FUNC_LEQUAL: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case NVN_COMPARE_FUNC_GREATER: return VK_COMPARE_OP_GREATER;
    case NVN_COMPARE_FUNC_NOTEQUAL: return VK_COMPARE_OP_NOT_EQUAL;
    case NVN_COMPARE_FUNC_GEQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

static struct { int init, mirror_clamp_edge, minmax, border_no_format; float aniso; } sf;   // aniso: NX2NAVI_ANISO, 0 = the game's

static float aniso_setting(void) {
    const char *an = cfg_value("NX2NAVI_ANISO");
    return strcmp(an, "game") ? (float)atoi(an) : 0;
}

static void aniso_log(void) {
    if (sf.aniso > 1) rt_log("vk: anisotropic filtering: %gx", sf.aniso);
    else rt_log("vk: anisotropic filtering: the game's");
}

// Caller holds the lock.
static void sampler_features(VkCtx *c) {
    if (sf.init) return;
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .pNext = c->has_custom_border_color ? &cbf : NULL};
    VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
    vkGetPhysicalDeviceFeatures2(c->phys, &f2);
    sf.mirror_clamp_edge = f12.samplerMirrorClampToEdge;
    sf.minmax = f12.samplerFilterMinmax;
    sf.border_no_format = c->has_custom_border_color && cbf.customBorderColors && cbf.customBorderColorWithoutFormat;
    sf.aniso = aniso_setting();
    aniso_log();
    sf.init = 1;
}

// NX2NAVI_ANISO raises the level for filtered, mipmapped colour samplers that repeat on U and V: the surface textures,
// which tile, so ground and walls seen at a shallow angle stay sharp into the distance. Depth-compare (shadow)
// samplers, nearest or unmipmapped ones (data maps, LUTs) and clamped ones keep the game's level: clamped samplers
// read screen-sized buffers, whose coordinates can stretch steeply at an object's edge, where anisotropic taps reach
// across it and leave a speckled fringe (the inventory's character preview). The game's own wrap modes decide: a
// mirror-clamp one maps to MIRRORED_REPEAT where the device lacks mirror-clamp-to-edge (make_sampler). Caller holds the
// lock, after sampler_features.
static int aniso_raised(const samp_par *d) {
    int tiled = (d->ws == NVN_WRAP_MODE_REPEAT || d->ws == NVN_WRAP_MODE_MIRRORED_REPEAT) &&
                (d->wt == NVN_WRAP_MODE_REPEAT || d->wt == NVN_WRAP_MODE_MIRRORED_REPEAT);
    return sf.aniso > d->aniso && tiled && !d->cmp_mode && d->magf == NVN_MAG_FILTER_LINEAR &&
           (d->minf == NVN_MIN_FILTER_LINEAR_MIPMAP_NEAREST || d->minf == NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR);
}

static VkSampler make_sampler(VkCtx *c, const samp_par *d) {
    sampler_features(c);
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = d->magf == NVN_MAG_FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    uint32_t mf = d->minf;
    si.minFilter = mf == 1 || mf == 3 || mf == 5 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = mf == 4 || mf == 5 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    VkSamplerAddressMode modes[3];
    const uint8_t wrap[3] = {d->ws, d->wt, d->wr};
    int border = 0;
    for (int i = 0; i < 3; i++) {
        switch (wrap[i]) {
        case NVN_WRAP_MODE_CLAMP: case NVN_WRAP_MODE_CLAMP_TO_EDGE: modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; break;
        case NVN_WRAP_MODE_MIRROR_CLAMP: case NVN_WRAP_MODE_MIRROR_CLAMP_TO_EDGE:
            modes[i] = sf.mirror_clamp_edge ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            break;
        case NVN_WRAP_MODE_MIRROR_CLAMP_TO_BORDER: case NVN_WRAP_MODE_CLAMP_TO_BORDER:
            modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
            border = 1;
            break;
        case NVN_WRAP_MODE_MIRRORED_REPEAT: modes[i] = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; break;
        default: modes[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }
    }
    si.addressModeU = modes[0], si.addressModeV = modes[1], si.addressModeW = modes[2];
    si.minLod = d->lod_min;
    si.maxLod = d->lod_max > 1000 ? VK_LOD_CLAMP_NONE : d->lod_max;
    if (mf <= NVN_MIN_FILTER_LINEAR) si.maxLod = si.minLod + 0.25f;   // not mipmapped: stay on the base level
    if (si.maxLod < si.minLod) si.maxLod = si.minLod;
    float lim = c->props.limits.maxSamplerLodBias;
    si.mipLodBias = fmaxf(-lim, fminf(lim, d->lod_bias));
    // d->aniso holds NX2NAVI_ANISO's level where it applies (sampler_for, aniso_raised)
    if (d->aniso > 1) {
        si.anisotropyEnable = VK_TRUE;
        si.maxAnisotropy = fminf(d->aniso, c->props.limits.maxSamplerAnisotropy);
    }
    if (d->cmp_mode) {
        si.compareEnable = VK_TRUE;
        si.compareOp = compare_op(d->cmp_func);
        // A depth-compare sampler set to nearest returns 0 or 1 per tap, and the game's shaders smooth shadow edges by
        // a few taps spaced for its own shadow map texels. With NX2NAVI_SHADOW_SCALE those taps cover a fraction of the
        // area and the edges turn hard and stepped; linear filtering makes every tap a 2x2 PCF instead.
        if (shadow_scale() > 1) si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    }
    VkSamplerCustomBorderColorCreateInfoEXT cb = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    VkSamplerReductionModeCreateInfo rm = {.sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO};
    const void **tail = &si.pNext;
    if (border) {
        const float *b = d->border;
        if (b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] == 0) si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        else if (b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        else if (b[0] == 1 && b[1] == 1 && b[2] == 1 && b[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        else if (sf.border_no_format) {
            memcpy(cb.customBorderColor.float32, b, 16);
            si.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
            *tail = &cb;
            tail = &cb.pNext;
        } else si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
    if (d->reduction && sf.minmax && !si.compareEnable) {
        rm.reductionMode = d->reduction == NVN_SAMPLER_REDUCTION_MIN ? VK_SAMPLER_REDUCTION_MODE_MIN : VK_SAMPLER_REDUCTION_MODE_MAX;
        *tail = &rm;
    }
    VkSampler s;
    VkResult r = vkCreateSampler(c->device, &si, NULL, &s);
    if (r != VK_SUCCESS) rt_fatal("vk: vkCreateSampler failed (%d)", (int)r);
    return s;
}

void vk_sampler_register(int id, const samp_par *s) {
    if (id < 0 || id >= (1 << 12)) rt_fatal("vk: sampler slot %d out of range", id);
    lock();
    if (id >= nsslots) {
        int n = nsslots ? nsslots : 256;
        while (n <= id) n *= 2;
        SampSlot *p = realloc(sslots, sizeof *p * (size_t)n);
        if (!p) rt_fatal("vk: out of memory for sampler slots");
        memset(p + nsslots, 0, sizeof *p * (size_t)(n - nsslots));
        sslots = p, nsslots = n;
    }
    sampler_comparison_slots += (s->cmp_mode != 0) - vk_sampler_slot_comparison_locked(id);
    sslots[id].p = *s;
    sslots[id].s = sslots[id].sp = sslots[id].sc = sslots[id].so = sslots[id].sd[0] = sslots[id].sd[1] = VK_NULL_HANDLE;
    sslots[id].used = 1;
    samp_gen++;
    unlock();
}

// DLSS upscaling (vk_sampler_dlss_bias): the scene's material textures, the filtered mipmapped ones that repeat, are
// sampled for the output's resolution; clamped ones (post effects, LUTs, the UI) keep the game's bias.
static float dlss_bias;

static int dlss_biased(const samp_par *k) {
    int rep_s = k->ws == NVN_WRAP_MODE_REPEAT || k->ws == NVN_WRAP_MODE_MIRRORED_REPEAT;
    int rep_t = k->wt == NVN_WRAP_MODE_REPEAT || k->wt == NVN_WRAP_MODE_MIRRORED_REPEAT;
    return !k->cmp_mode && k->minf == NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR && (rep_s || rep_t);
}

void vk_sampler_dlss_bias(float b) {
    lock();
    if (b != dlss_bias) {
        rt_log("vk: texture LOD bias %.2f on the scene's tiled textures (the upscaler's render scale; was %.2f)", b,
               dlss_bias);
        dlss_bias = b;
        for (int i = 0; i < nsslots; i++)   // looked up again (the key moves)
            sslots[i].s = sslots[i].sp = sslots[i].sc = sslots[i].so = sslots[i].sd[0] = sslots[i].sd[1] = VK_NULL_HANDLE;
        samp_gen++;
    }
    unlock();
}

// NX2NAVI_ANISO, read again at each present after a settings change (vk_backend.c present_image, beside the DLSS bias of
// vk_dlaa_frame): the raised level is part of the sampler key (sampler_for), so on a change the slots look their
// samplers up again and the descriptor caches follow samp_gen, as for vk_sampler_dlss_bias. The old level's samplers
// stay until shutdown like every sampler: one set per level at most. Before the first sampler there is nothing to do:
// sampler_features reads the setting then.
void vk_sampler_aniso_live(void) {
    static unsigned seen = ~0u;
    unsigned v = cfg_version();
    if (v == seen) return;
    seen = v;
    lock();
    float a = aniso_setting();
    if (sf.init && a != sf.aniso) {
        sf.aniso = a;
        aniso_log();
        for (int i = 0; i < nsslots; i++)   // looked up again (the key moves)
            sslots[i].s = sslots[i].sp = sslots[i].sc = sslots[i].so = sslots[i].sd[0] = sslots[i].sd[1] = VK_NULL_HANDLE;
        samp_gen++;
    }
    unlock();
}

// Caller holds the lock.
static VkSampler sampler_for(VkCtx *c, const samp_par *s) {
    sampler_features(c);
    samp_par k;
    memset(&k, 0, sizeof k);
    k = *s;
    if (dlss_bias != 0 && dlss_biased(&k)) k.lod_bias += dlss_bias;   // part of the key: samplers live until shutdown
    if (aniso_raised(&k)) k.aniso = sf.aniso;                          // likewise
    VkSampler v = (VkSampler)nvn_hm_get(&samplers, &k);
    if (!v) {
        v = make_sampler(c, &k);
        nvn_hm_put(&samplers, &k, (void *)v);
    }
    return v;
}

VkSampler vk_sampler_for(const samp_par *s) {
    VkCtx *c = vk_ctx();
    if (!c || !s) return VK_NULL_HANDLE;
    lock();
    VkSampler v = sampler_for(c, s);
    unlock();
    return v;
}

// Samplers live until shutdown, so a slot keeps the one its parameters map to until it is registered again.
VkSampler vk_sampler_by_id_locked(int id) {
    VkCtx *c = vk_ctx();
    if (!c) return VK_NULL_HANDLE;
    VkSampler v = VK_NULL_HANDLE;
    if (id >= 0 && id < nsslots && sslots[id].used) {
        SampSlot *s = &sslots[id];
        if (!s->s) s->s = sampler_for(c, &s->p);
        v = s->s;
    }
    return v;
}

VkSampler vk_sampler_point_by_id_locked(int id) {
    VkCtx *c = vk_ctx();
    if (!c || id < 0 || id >= nsslots || !sslots[id].used) return VK_NULL_HANDLE;
    SampSlot *s = &sslots[id];
    if (!s->sp) {
        samp_par k = s->p;
        k.magf = NVN_MAG_FILTER_NEAREST;
        k.minf = k.minf == NVN_MIN_FILTER_LINEAR ? NVN_MIN_FILTER_NEAREST :
                 k.minf > NVN_MIN_FILTER_LINEAR ? NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST : k.minf;
        k.aniso = 1;
        s->sp = sampler_for(c, &k);
    }
    return s->sp;
}

// A depth-compare read through a sampler without a compare is undefined in Vulkan. NVIDIA's driver compares anyway; AMD's
// returns the raw depth, so the game's shadow tests (which sample this way) come out wrong there. Such a read gets the
// slot's sampler with the compare on: the game's function when it set a valid one, LEQUAL otherwise, as NVIDIA's driver
// compares. NX2NAVI_SHADOW_COMPARE=0 binds the game's sampler as it is.
VkSampler vk_sampler_compare_by_id_locked(int id) {
    VkCtx *c = vk_ctx();
    if (!c || id < 0 || id >= nsslots || !sslots[id].used) return VK_NULL_HANDLE;
    SampSlot *s = &sslots[id];
    static int on = -1;
    if (on < 0) on = cfg_int("NX2NAVI_SHADOW_COMPARE") != 0;
    if (s->p.cmp_mode || !on) return vk_sampler_by_id_locked(id);
    return vk_sampler_pool_by_id_locked(id, 1);
}

VkSampler vk_sampler_pool_by_id_locked(int id, int comparison) {
    VkCtx *c = vk_ctx();
    if (!c || !vk_sampler_slot_registered_locked(id)) return VK_NULL_HANDLE;
    SampSlot *s = &sslots[id];
    if (!!s->p.cmp_mode == comparison) return vk_sampler_by_id_locked(id);
    VkSampler *variant = comparison ? &s->sc : &s->so;
    if (!*variant) {
        samp_par k = s->p;
        k.cmp_mode = comparison;
        if (comparison && (k.cmp_func < NVN_COMPARE_FUNC_NEVER || k.cmp_func > NVN_COMPARE_FUNC_ALWAYS))
            k.cmp_func = NVN_COMPARE_FUNC_LEQUAL;
        *variant = sampler_for(c, &k);
    }
    return *variant;
}

// Texture detail: a texture made without its top `skip` levels has the game's level i + skip at its level i, and the
// LOD the device works out for it is the game's less skip, so the level a sample lands on is the game's wherever that
// level is kept. A sampler's LOD clamp counts the game's levels and has to move down with them: a clamp to levels 0-2
// left alone would let the image's level 2 through, the game's level 4. The bias is relative and stays. A clamp that is
// open (from 0, up to more levels than a texture has) is the same sampler. Only draws that bind texture and sampler
// as one resource come here (vk_exec_draw.c tex_info_full); the sampler pool's entries serve every texture and keep
// the game's clamp.
VkSampler vk_sampler_detail_by_id_locked(int id, uint32_t skip) {
    VkCtx *c = vk_ctx();
    if (!skip || skip > 2) return vk_sampler_by_id_locked(id);
    if (!c || id < 0 || id >= nsslots || !sslots[id].used) return VK_NULL_HANDLE;
    SampSlot *s = &sslots[id];
    if (!s->sd[skip - 1]) {
        samp_par k = s->p;
        if (k.lod_min > 0) k.lod_min = fmaxf(k.lod_min - (float)skip, 0);
        if (k.lod_max < 32) k.lod_max = fmaxf(k.lod_max - (float)skip, 0);   // 32 and more: above any texture's last level
        if (k.lod_min == s->p.lod_min && k.lod_max == s->p.lod_max) {
            s->sd[skip - 1] = vk_sampler_by_id_locked(id);
        } else {
            static int told;   // a clamp that leaves levels out; one up to a texture's last level changes nothing
            if ((s->p.lod_min > 0 || s->p.lod_max < 8) && told++ < 8)
                rt_log("vk: texture detail: sampler slot %d clamps the LOD to %g..%g; %g..%g for a texture made without %u "
                       "levels", id, s->p.lod_min, s->p.lod_max, k.lod_min, k.lod_max, skip);
            s->sd[skip - 1] = sampler_for(c, &k);
        }
    }
    return s->sd[skip - 1];
}

VkSampler vk_sampler_by_id(int id) {
    lock();
    VkSampler v = vk_sampler_by_id_locked(id);
    unlock();
    return v;
}

int vk_sampler_params(int id, samp_par *out) {
    lock();
    int ok = id >= 0 && id < nsslots && sslots[id].used;
    if (ok) *out = sslots[id].p;
    unlock();
    return ok;
}

// ---------------------------------------------------------------- statistics and shutdown
void vk_texture_stats(uint64_t *images, uint64_t *uploads, uint64_t *reuploads) {
    lock();
    if (images) *images = by_key.n;
    if (uploads) *uploads = n_uploads;
    if (reuploads) *reuploads = n_reuploads;
    unlock();
}

void vk_texture_census(VkTexCensus *s) {
    VkCtx *c = vk_ctx();
    memset(s, 0, sizeof *s);
    lock();
    for (uint32_t i = 0; i < by_key.cap; i++) {
        const Tex *e = by_key.vals[i];
        if (!e) continue;
        uint64_t bytes = 0;
        if (e->alloc && c) {
            VmaAllocationInfo ai;
            vmaGetAllocationInfo(c->vma, e->alloc, &ai);
            bytes = ai.size;
        }
        if (e->released) s->released++, s->own_released += e->alloc != NULL || e->material != NULL, s->bytes_released += bytes;
        else s->live++, s->own_live += e->alloc != NULL || e->material != NULL, s->bytes_live += bytes;
    }
    s->bytes_live += material_ledger.live_bytes;
    s->bytes_released += material_ledger.retained_bytes;
    unlock();
}

// With NX2NAVI_TRACE=perf every 600 frames, after vk_memory.c's vram line: what the live entries' own memory holds. By
// kind: decoded ASTC (as BC3 or RGBA8) and other textures whose content the CPU provides, all of which a re-upload
// brings back (comes_back_intact), and the GPU-written ones (render targets, textures the GPU drew or copied into),
// whose content lives only in the image. "idle" is the part no lookup reached for IDLE_ROUNDS pool walks and
// STALE_FRAMES presents (touch). Then the entries that share their storage address with another live entry (each
// descriptor of the same storage gets an image of its own), the formats holding the most, and the largest entries.
void vk_texture_census_log(uint64_t frame) {
    enum { K_BC1, K_BC3, K_RGBA8, K_CPU, K_GPU, K_N };
    static const char *const kn[K_N] = {"ASTC as BC1", "ASTC as BC3", "ASTC as RGBA8", "other CPU-written", "GPU-written"};
    uint64_t n[K_N] = {0}, b[K_N] = {0}, in[K_N] = {0}, ib[K_N] = {0}, bound = 0, dup_n = 0, dup_b = 0;
    uint64_t sk_n[3] = {0}, sk_b[3] = {0};   // texture detail: entries made without 1 and 2 levels, and their memory
    struct { int fmt; uint64_t n, b; } fm[48];
    int nfm = 0;
    struct { uint64_t b; uint32_t w, h, d, levels; int fmt, gpu; } big[4] = {{0}};   // copied: read after unlock
    // the addresses whose extra entries hold the most, with their largest few entries (copied: read after unlock)
    struct { uint64_t addr, cnt, extra; struct { uint64_t b; uint32_t w, h, d; int fmt, gpu; } e[4]; } dup[3] = {{0}};
    const double M = 1048576.0;
    lock();
    uint64_t now = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < by_key.cap; i++) {
        const Tex *e = by_key.vals[i];
        if (!e || e->released) continue;
        if (!e->bytes) { bound += e->bound_to != NULL; continue; }
        int k = !comes_back_intact(e) ? K_GPU
              : e->f.astc_bw ? (e->f.astc_bc == 2 ? K_BC1 : e->f.astc_bc ? K_BC3 : K_RGBA8) : K_CPU;
        n[k]++, b[k] += e->bytes;
        if (e->pub.skip < 3) sk_n[e->pub.skip]++, sk_b[e->pub.skip] += e->bytes;
        if (idle(e, now)) in[k]++, ib[k] += e->bytes;
        int j = 0;
        while (j < nfm && fm[j].fmt != (int)e->f.vk) j++;
        if (j == nfm && nfm < 48) fm[nfm++] = (typeof(fm[0])){(int)e->f.vk, 0, 0};
        if (j < nfm) fm[j].n++, fm[j].b += e->bytes;
        for (int q = 0; q < 4; q++)
            if (e->bytes > big[q].b) {
                memmove(big + q + 1, big + q, sizeof *big * (size_t)(3 - q));
                big[q] = (typeof(big[0])){e->bytes, e->pub.width, e->pub.height, e->pub.layers * e->pub.depth,
                                          e->pub.levels, (int)e->f.vk, k == K_GPU};
                break;
            }
    }
    for (uint32_t i = 0; i < by_addr.cap; i++) {   // live entries with own memory at one address, beyond the largest
        uint64_t cnt = 0, sum = 0, most = 0;
        for (const Tex *p = by_addr.vals[i]; p; p = p->next_at)
            if (!p->released && p->bytes) cnt++, sum += p->bytes, most = p->bytes > most ? p->bytes : most;
        if (cnt > 1) dup_n += cnt - 1, dup_b += sum - most;
        for (int q = 0; cnt > 1 && q < 3; q++) {
            if (sum - most <= dup[q].extra) continue;
            memmove(dup + q + 1, dup + q, sizeof *dup * (size_t)(2 - q));
            memset(&dup[q], 0, sizeof dup[q]);
            dup[q].cnt = cnt, dup[q].extra = sum - most;
            for (const Tex *p = by_addr.vals[i]; p; p = p->next_at) {
                if (p->released || !p->bytes) continue;
                dup[q].addr = p->pub.addr;
                for (int x = 0; x < 4; x++)
                    if (p->bytes > dup[q].e[x].b) {
                        memmove(dup[q].e + x + 1, dup[q].e + x, sizeof dup[q].e[0] * (size_t)(3 - x));
                        dup[q].e[x].b = p->bytes, dup[q].e[x].w = p->pub.width, dup[q].e[x].h = p->pub.height;
                        dup[q].e[x].d = p->pub.layers * p->pub.depth, dup[q].e[x].fmt = (int)p->f.vk;
                        dup[q].e[x].gpu = !comes_back_intact(p);
                        break;
                    }
            }
            break;
        }
    }
    unlock();
    char line[1024];
    int o = snprintf(line, sizeof line, "mem: textures frame %llu: live with own memory by kind, idle part in brackets:",
                     (unsigned long long)frame);
    for (int k = 0; k < K_N; k++)
        o += snprintf(line + o, sizeof line - (size_t)o, " %s %llu %.0f MiB (%llu %.0f MiB);", kn[k], (unsigned long long)n[k],
                      b[k] / M, (unsigned long long)in[k], ib[k] / M);
    o += snprintf(line + o, sizeof line - (size_t)o, " bound into pool memory %llu; sharing an address with another %llu %.0f MiB",
                  (unsigned long long)bound, (unsigned long long)dup_n, dup_b / M);
    if (detail_most())   // nothing more in the line at full detail
        snprintf(line + o, sizeof line - (size_t)o, "; texture detail: made without their top level %llu %.0f MiB, without "
                 "two %llu %.0f MiB, made whole again for a shader %llu (%u shaders loaded read a texture by texel "
                 "position or size)", (unsigned long long)sk_n[1], sk_b[1] / M, (unsigned long long)sk_n[2], sk_b[2] / M,
                 (unsigned long long)n_exact, gfx_shader_exact_seen());
    rt_log("%s", line);
    if (vk_astc_bc1())
        rt_log("mem: ASTC as BC1 so far: %llu textures made BC1 at their first upload (%.0f MiB, half of what BC3 takes), "
               "%llu made BC3 again for content with alpha; checks in the uploads' copies %llu (%.0f MiB), of the storage "
               "before an upload that untiles on the CPU %llu (%.0f MiB) in %.1f ms", (unsigned long long)n_bc1_made,
               n_bc1_made_bytes / M, (unsigned long long)n_bc1_widened, (unsigned long long)n_bc1_up_checks,
               n_bc1_up_bytes / M, (unsigned long long)n_bc1_checks, n_bc1_check_bytes / M, n_bc1_check_ns / 1e6);
    for (int x = 0; x < nfm; x++)   // by bytes, largest first
        for (int y = x + 1; y < nfm; y++)
            if (fm[y].b > fm[x].b) { typeof(fm[0]) t = fm[x]; fm[x] = fm[y], fm[y] = t; }
    o = snprintf(line, sizeof line, "mem: textures frame %llu: VkFormats holding the most:", (unsigned long long)frame);
    for (int x = 0; x < nfm && x < 8; x++)
        o += snprintf(line + o, sizeof line - (size_t)o, " %d: %llu %.0f MiB;", fm[x].fmt, (unsigned long long)fm[x].n,
                      fm[x].b / M);
    o += snprintf(line + o, sizeof line - (size_t)o, " largest:");
    for (int q = 0; q < 4 && big[q].b; q++)
        o += snprintf(line + o, sizeof line - (size_t)o, " %ux%ux%u fmt %d %u levels %.0f MiB%s;", big[q].w, big[q].h,
                      big[q].d, big[q].fmt, big[q].levels, big[q].b / M, big[q].gpu ? " (GPU-written)" : "");
    rt_log("%s", line);
    if (!dup[0].cnt) return;
    // Which entries share an address: each descriptor of the same storage (another size, format or level count) gets
    // an image of its own, and its memory beside the others'.
    o = snprintf(line, sizeof line, "mem: textures frame %llu: addresses with the most extra entries:", (unsigned long long)frame);
    for (int q = 0; q < 3 && dup[q].cnt && o < (int)sizeof line - 200; q++) {
        o += snprintf(line + o, sizeof line - (size_t)o, " %#llx: %llu entries, %.0f MiB beyond the largest (",
                      (unsigned long long)dup[q].addr, (unsigned long long)dup[q].cnt, dup[q].extra / M);
        for (int x = 0; x < 4 && dup[q].e[x].b && o < (int)sizeof line - 80; x++)
            o += snprintf(line + o, sizeof line - (size_t)o, "%s%ux%ux%u fmt %d %.1f MiB%s", x ? ", " : "", dup[q].e[x].w,
                          dup[q].e[x].h, dup[q].e[x].d, dup[q].e[x].fmt, dup[q].e[x].b / M, dup[q].e[x].gpu ? " GPU-written" : "");
        o += snprintf(line + o, sizeof line - (size_t)o, ");");
    }
    rt_log("%s", line);
}

void vk_texture_shutdown(void) {
    VkCtx *c = vk_ctx();
    nvn_texture_pin_attachments_clear();
    lock();
    stream_images_stop(c);
    texture_registration_shutdown();
    texture_pool_names_shutdown();
    Tex **list = malloc(sizeof *list * (size_t)(by_key.n + 1));
    int n = 0;
    for (uint32_t i = 0; i < by_key.cap; i++)
        if (by_key.vals[i]) list[n++] = by_key.vals[i];
    for (int i = 0; i < n; i++) drop_tex(list[i], DROP_SHUTDOWN);
    free(list);
    content_shutdown();
    while (detached_output_head) {
        NativeTextureOutput *owner = detached_output_head;
        detached_output_head = owner->next;
        if (rc_registry_image_hold_release_extents(rc_registry_runtime(), owner->holds, owner->hold_count, 0) != RC_REGISTRY_OK)
            rc_registry_fail_closed(rc_registry_runtime());
        native_texture_output_retire(owner);
    }
    detached_output_tail = NULL;
    if (alias_fragment_owners.n) rt_fatal("vk: native alias producers remain at texture shutdown");
    free(alias_fragment_owners.keys), free(alias_fragment_owners.vals);
    alias_fragment_owners = (nvn_hmap){.klen = sizeof(VkImage)};
    if (bound_alias_owners.n) rt_fatal("vk: native bound texture owners remain at shutdown");
    free(bound_alias_owners.keys), free(bound_alias_owners.vals);
    bound_alias_owners = (nvn_hmap){.klen = sizeof(VkImage)};
    for (uint32_t i = 0; i < samplers.cap; i++)
        if (samplers.vals[i] && c) vkDestroySampler(c->device, (VkSampler)samplers.vals[i], NULL);
    free(by_key.keys), free(by_key.vals), free(by_addr.keys), free(by_addr.vals), free(samplers.keys), free(samplers.vals);
    by_key = (nvn_hmap){.klen = sizeof(TexKey)};
    by_addr = (nvn_hmap){.klen = 8};
    for (uint32_t i = 0; i < img_reqs.cap; i++) free(img_reqs.vals[i]);
    free(img_reqs.keys), free(img_reqs.vals), free(reuse.keys), free(reuse.vals);   // reuse: emptied by destroy_tex
    img_reqs = (nvn_hmap){.klen = sizeof(ImgKey)};
    reuse = (nvn_hmap){.klen = sizeof(ImgKey)};
    samplers = (nvn_hmap){.klen = sizeof(samp_par)};
    free(tslots), free(sslots);
    tslots = NULL, sslots = NULL, ntslots = nsslots = sampler_comparison_slots = 0, nreleased = 0, pool_slots = 0;
    rel_head = rel_tail = reclaim_at = overwritten_at = NULL, rel_bytes = 0;
    reclaim_gpu_phase = reclaim_cpu_seen = 0;
    memset(material_slots, 0, sizeof material_slots);
    memset(&material_stats, 0, sizeof material_stats);
    if (sinfo) memset(sinfo, 0, sizeof *sinfo << 20);   // no slot is registered: tokens 0
    unlock();
}

void vk_texture_retire_drain(void) {
    lock();
    content_collect(UINT64_MAX);
    unlock();
}

// NX2NAVI_TRACE=perf "mem: sizes" (perf.c): the texture cache's entries (the bytes are in the "mem: vram" line), the
// released ones, those retired by disuse, the sampler cache, the image requirements cache, the disuse holds, the
// reuse keys, and the pool's texture and sampler slots. Counters, and a walk of at most 4096 sampler slots.
void vk_texture_sizes(PerfSizes *s) {
    lock();
    uint64_t imgs = by_key.n, rel = (uint64_t)nreleased, relb = rel_bytes + material_ledger.retained_bytes, ret = (uint64_t)nretiring, retb = retiring_bytes,
             smp = samplers.n, reqs = img_reqs.n, hold = holds.n, reuse_keys = reuse.n, tslot = pool_slots, sslot = 0;
    for (int i = 0; i < nsslots; i++) sslot += sslots[i].used != 0;
    unlock();
    perf_size(s, "textures", imgs, 0, PERF_SIZE_NONE);
    perf_size(s, "released textures", rel, 0, relb);
    perf_size(s, "retiring textures", ret, 0, retb);
    perf_size(s, "samplers", smp, 0, PERF_SIZE_NONE);
    perf_size(s, "image requirements", reqs, 0, PERF_SIZE_NONE);
    perf_size(s, "disuse holds", hold, HOLDS_MAX, PERF_SIZE_NONE);
    perf_size(s, "reuse keys", reuse_keys, 0, PERF_SIZE_NONE);
    perf_size(s, "texture pool slots", tslot, VK_POOL_TEX, PERF_SIZE_NONE);
    perf_size(s, "sampler slots", sslot, VK_POOL_SAMP, PERF_SIZE_NONE);
}
