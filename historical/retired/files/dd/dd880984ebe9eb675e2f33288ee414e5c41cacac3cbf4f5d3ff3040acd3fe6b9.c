// Uniform blocks as of the submit call. NVN starts the GPU when nvnQueueSubmitCommands returns and the GPU reads the
// constants soon after; here the replay records for several milliseconds, and the GPU reads a pool's bytes when it
// runs the part that uses them (the VRAM mirror's sync copies run then, vk_memory.c "VRAM mirror"). Meanwhile the game,
// having handed the frame over, rewrites per-object uniform blocks on other threads with no fence: late draws read
// another object's matrix (phantom rocks, a flat far field; NX2navi 1.2.1's producer f_70008c6460, 14-24 ms after the
// submit). So at the start of a submission's recording every uniform range it binds is copied into an arena of its own,
// and the uniform bindings of the replay use the copy.
// - Only ranges of imported pools (memory the CPU writes) are copied, aligned out to 256 bytes (the largest
//   minUniformBufferOffsetAlignment) and at most 64 KiB from the bound address, overlapping ones merged.
// - A range the GPU wrote in a submission that has not completed is left out: its bytes reach guest memory only with
//   that submission's write-back, the mirror holds them until then.
// - A GPU write within the submission (UpdateUniformBuffer, a storage buffer a shader writes, a buffer copy or fill,
//   an image-to-buffer copy: vk_usnap_drop) drops the copies it touches from then on, so later draws read the result.
// - The arena goes back to a free list once the submission's fence is done (completion thread).
// The copy is taken at the submit call: where vk_exec_record starts when the replay runs on the submitting thread, and
// by the submitting thread itself with NX2NAVI_REPLAY_ASYNC (vk_usnap_take), where the record starts up to a frame
// later on the replay thread. Taken only there, it held whatever the game had put into those bytes by then: in a
// graveyard the block of the shadow pass came out with another block's values in the frame its allocator moved on to
// the next stretch of memory, about every 364 frames, and that frame's sunlight was all in shadow (a dark frame with
// the interface intact). NX2NAVI_UBO_SNAPSHOT=0 binds live memory as before; =ab alternates (NX2NAVI_AB).
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "nvn_api.h"
#include "resource_prep.h"
#include "resource_core_vma.h"
#include "vk.h"
#include "motion_owner.h"
#include "replay_phase_trace.h"
#include "vk_dlaa.h"
#include "platform/platform.h"

#define ALIGN 256u
#define MAX_RANGE (64u << 10)
#define ARENA_MIN (4u << 20)
#define CALL_DEPTH 16

enum { ARENA_REUSABLE, ARENA_CAPTURED, ARENA_RECORDING, ARENA_SUBMITTED };

typedef struct Arena {
    struct Arena *next;
    VkBuffer buf;
    VmaAllocation alloc;
    uint8_t *map;
    uint8_t *cpu;    // with DLSS (vk_dlaa_available), the same bytes in host memory for the CPU's reads (vk_usnap_bytes):
                     // map is often device memory through the BAR, written fast but read back at about a microsecond a
                     // cache line. Without DLSS nothing reads them back, and the bytes go into map in one copy.
    uint64_t size;
    RcBudgetTicket host_budget;
    RcAdmissionVector native_cost;
    unsigned state, cpu_current, cpu_needed;
} Arena;

typedef struct { uint64_t lo, hi; } Rng;
// dropped: 0, or the epoch of its first drop in the stream (vk_exec_epoch); epoch: of the write
typedef struct { uint64_t lo, hi, off, dropped; } Reg;
typedef struct { uint64_t lo, hi, fence, epoch; } Wrote;

static struct {
    int mode;                   // rt_knob: 0 off, 1 on, 2 ab
    MotionOwnerSnapshot *owners;
    int on;                     // this submission has a snapshot
    int proofs;                 // aggregate drop publication is used only by the prepared consumer
    uint64_t fence, gen, capture;
    // Even serials publish completed drop batches. Odd serials prevent sealing/using an aggregate proof while a
    // writer changes region epochs. Buckets record the last completed serial that changed any of their regions.
    uint64_t proof_serial, proof_bucket[VK_USNAP_PROOF_BUCKETS];
    Arena *arena;
    Rng *col;                   // collected ranges
    int ncol, ccol;
    Reg *reg;                   // merged, sorted by lo, disjoint
    int nreg, creg;
    Wrote *wr;                  // GPU writes of submissions not known to be complete
    int nwr, cwr;
    // since the last summary
    uint64_t subs, regions, bytes, copy_ns, hits, drops, inflight, refused, off_subs;
} U;

static Arena *free_arenas;
static PlatMutex free_lock = PLAT_MUTEX_INIT;
// U.col, sort_col's buffer and collect's neighbour cache: the submitting thread (vk_usnap_take) and the replay thread
// (vk_usnap_begin, for a submission nothing was taken for) both collect.
static PlatMutex gather_lock = PLAT_MUTEX_INIT;

// A copy taken at the submit call for the replay thread (vk_usnap_take), in submission order.
struct VkUsnapCapture {
    MotionOwnerSnapshot *owners;
    Arena *arena;
    Reg *reg;
    int nreg, copied;
    uint64_t total, refused, ns;
};
typedef struct VkUsnapCapture Taken;
// The replay item transports ownership explicitly. Reused guest command handles never select a capture.
static _Thread_local Taken *selected_capture;

static void *grow(void *p, int *cap, size_t elem) {
    int n = *cap ? *cap * 2 : 1024;
    void *q = realloc(p, (size_t)n * elem);
    if (!q) rt_fatal("vk_usnap: out of memory");
    *cap = n;
    return q;
}

static RcAdmissionVector arena_host_cost(uint64_t size) {
    RcAdmissionVector cost = {{0}};
    cost.amount[RC_BUDGET_RAM] = cost.amount[RC_BUDGET_COMMIT] = size;
    return cost;
}
static void arena_destroy(Arena *a) {
    if (!a || a->state != ARENA_REUSABLE) rt_fatal("vk_usnap: destroying a captured arena");
    if (a->cpu) {
        if (resource_core_budget_retire(&a->host_budget) != RC_ADMISSION_OK)
            rt_fatal("vk_usnap: CPU snapshot lost its capacity owner");
        free(a->cpu);
        if (resource_core_budget_destroyed(&a->host_budget) != RC_ADMISSION_OK)
            rt_fatal("vk_usnap: CPU snapshot capacity destruction failed");
    }
    resource_core_vma_destroy_buffer(vk_ctx()->vma, a->buf, a->alloc);
    free(a);
}
// Called by shared pressure policy, never by capture validity checks. Detach under the reuse lock and destroy
// outside it. Returning arena count is diagnostic only; actual OS/heap samples establish any capacity relief.
uint64_t vk_usnap_reclaim_reusable(void) {
    plat_mutex_lock(&free_lock);
    Arena *list = free_arenas;
    free_arenas = NULL;
    plat_mutex_unlock(&free_lock);
    uint64_t count = 0;
    while (list) {
        Arena *next = list->next;
        arena_destroy(list);
        list = next;
        count++;
    }
    return count;
}
static unsigned arena_reclaim(void *context, const RcAdmissionVector *deficit) {
    (void)context;
    RcAdmissionVector remaining = *deficit;
    Arena *victims = NULL;
    plat_mutex_lock(&free_lock);
    for (Arena **link = &free_arenas; *link;) {
        Arena *a = *link;
        RcAdmissionVector cost = a->native_cost;
        if (a->cpu) {
            cost.amount[RC_BUDGET_RAM] += a->size;
            cost.amount[RC_BUDGET_COMMIT] += a->size;
        }
        int relevant = 0;
        for (unsigned d = 0; d < RC_ADMISSION_MAX_DOMAINS; d++)
            relevant |= remaining.amount[d] && cost.amount[d];
        if (!relevant) { link = &a->next; continue; }
        *link = a->next;
        a->next = victims; victims = a;
        // This bounds victim selection only. The service must observe actual relief before admitting work.
        for (unsigned d = 0; d < RC_ADMISSION_MAX_DOMAINS; d++)
            remaining.amount[d] = remaining.amount[d] > cost.amount[d] ? remaining.amount[d] - cost.amount[d] : 0;
    }
    plat_mutex_unlock(&free_lock);
    unsigned result = victims ? RC_BUDGET_RECLAIM_DESTROYED : RC_BUDGET_RECLAIM_NONE;
    while (victims) { Arena *next = victims->next; arena_destroy(victims); victims = next; }
    return result;
}

static int arena_host_materialize(Arena *a) {
    if (a->cpu) return 1;
    uint8_t *cpu = malloc((size_t)a->size);
    if (!cpu) {
        resource_core_budget_cancel(&a->host_budget);
        return 0;
    }
    RcAdmissionVector actual = arena_host_cost(a->size);
    if (!rc_admission_accounted(resource_core_budget_materialize(&a->host_budget, &actual)))
        rt_fatal("vk_usnap: CPU snapshot capacity settlement failed");
    a->cpu = cpu;
    return 1;
}
static Arena *arena_try_get(uint64_t need, VkResult *result, RcAdmissionVector *refused_peak) {
    if (resource_core_budget_register_reclaimer(RC_BUDGET_SNAPSHOT,
            (1u << RC_ADMISSION_MAX_DOMAINS) - 1, arena_reclaim, NULL) != RC_ADMISSION_OK)
        rt_fatal("vk_usnap: registering snapshot reclamation failed");
    *result = VK_ERROR_OUT_OF_HOST_MEMORY;
    *refused_peak = (RcAdmissionVector){{0}};
    if (!need || need > SIZE_MAX - ((1u << 20) - 1)) return NULL;
    int host = vk_dlaa_available();
    plat_mutex_lock(&free_lock);
    Arena **pp = &free_arenas, *a = NULL;
    for (; *pp; pp = &(*pp)->next)
        if ((*pp)->size >= need) {
            a = *pp, *pp = a->next;
            break;
        }
    plat_mutex_unlock(&free_lock);
    if (a) {
        a->next = NULL;
        if (host && !a->cpu) {
            RcAdmissionVector cost = arena_host_cost(a->size);
            RcAdmissionStatus admitted = resource_core_budget_reserve(RC_BUDGET_SNAPSHOT, 1, &cost, &a->host_budget);
            if (admitted != RC_ADMISSION_OK || !arena_host_materialize(a)) {
                *refused_peak = cost;
                *result = admitted == RC_ADMISSION_REFUSED || admitted == RC_ADMISSION_NO_RECORDS ?
                    VK_NOT_READY : admitted == RC_ADMISSION_OK ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_ERROR_FEATURE_NOT_PRESENT;
                plat_mutex_lock(&free_lock);
                a->next = free_arenas, free_arenas = a;
                plat_mutex_unlock(&free_lock);
                return NULL;
            }
        }
        a->cpu_needed = host;
        a->state = ARENA_CAPTURED;
        *result = VK_SUCCESS;
        return a;
    }
    a = calloc(1, sizeof *a);
    if (!a) rt_fatal("vk_usnap: out of memory");
    a->size = need < ARENA_MIN ? ARENA_MIN : (need + (1u << 20) - 1) & ~(uint64_t)((1u << 20) - 1);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = a->size,
                             // transfer source: DLAA copies the camera block out (vk_dlaa.c mv_pass)
                             .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    // Device-local through the BAR when the device has it (the GPU reads constants on every draw), else host memory.
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                           VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    RcVmaRequest request = {.producer = RC_BUDGET_SNAPSHOT, .required = 1,
        .host_bytes = host ? a->size : 0, .host_ticket = host ? &a->host_budget : NULL,
        .refused_peak = refused_peak};
    VkResult res = resource_core_vma_create_buffer(&request, vk_ctx()->vma, &bi, &ai,
                                                   &a->buf, &a->alloc, &info, NULL);
    if (res != VK_SUCCESS) {
        *result = res;
        free(a);
        return NULL;
    }
    if (host && !arena_host_materialize(a)) { arena_destroy(a); return NULL; }
    if (resource_core_vma_allocation_cost(a->alloc, &a->native_cost) != RC_ADMISSION_OK)
        rt_fatal("vk_usnap: native snapshot lost its capacity owner");
    a->map = info.pMappedData;
    if (!a->map) { arena_destroy(a); *result = VK_ERROR_MEMORY_MAP_FAILED; return NULL; }
    a->cpu_needed = host;
    a->state = ARENA_CAPTURED;
    *result = VK_SUCCESS;
    rt_log("vk_usnap: new arena of %.1f MiB", a->size / 1048576.0);
    return a;
}

static void arena_return(Arena *a, unsigned from) {
    if (!a || a->state != from) rt_fatal("vk_usnap: invalid arena ownership transfer");
    a->state = ARENA_REUSABLE;
    a->cpu_current = 0;
    plat_mutex_lock(&free_lock);
    a->next = free_arenas, free_arenas = a;
    plat_mutex_unlock(&free_lock);
    resource_core_budget_progress();
}
static void arena_done(void *arg) {   // completion thread: the GPU has read it
    Arena *a = arg;
    arena_return(a, ARENA_SUBMITTED);
}
static void arena_cancel(void *arg, int may_have_executed) {
    // vk_sync only disposes a possibly submitted callback after actual device-idle proof. Device loss retains
    // those callbacks instead; cancellation here must never be used as a substitute for GPU retirement.
    (void)may_have_executed;
    arena_return(arg, ARENA_SUBMITTED);
}

static void collect_binding(const p_bind_buf *b) {
    if (b->addr && b->size) {
        uint64_t n = b->size < MAX_RANGE ? b->size : MAX_RANGE;
        // the vertex stage's object and bone blocks: also the game's other copy on either side, which still
        // holds last frame's (vk_mvprev.c)
        uint64_t step = vk_mvprev_step(b->stage, b->index, b->size);
        // which neighbours lie in an imported pool, per block and vk_mem_gen: the same blocks are bound by
        // many draws, and two resolves for each binding were a quarter of the snapshot's time
        static struct { uint64_t addr, size, gen; int ok; } nc[1024];
        uint32_t ci = (uint32_t)((b->addr ^ n << 48) * 0x9E3779B97F4A7C15ull >> 54);
        uint64_t gen = step ? vk_mem_gen() : 0;
        int known = step && nc[ci].addr == b->addr && nc[ci].size == n && nc[ci].gen == gen, ok = 0;
        for (int k = step ? -1 : 0; k <= (step ? 1 : 0); k++) {
            uint64_t at = b->addr + (uint64_t)((int64_t)k * (int64_t)step);
            if (k < 0 && b->addr < step) continue;
            // a neighbour past its pool would make the whole merged region fail the pool check below, and
            // the bindings in it read live memory again
            VkMemSpan sp;
            uint64_t lo = at & ~(uint64_t)(ALIGN - 1);
            if (k && known) {
                if (!(nc[ci].ok >> (k + 1) & 1)) continue;
            } else if (k) {
                if (!vk_mem_lookup(lo, at + n - lo, &sp) || sp.alloc || !sp.pool || sp.avail < at + n - lo ||
                    (sp.cls != VK_MCLS_HOST_CACHED && sp.cls != VK_MCLS_HOST_UNC))
                    continue;
                ok |= 1 << (k + 1);
            }
            if (U.ncol == U.ccol) U.col = grow(U.col, &U.ccol, sizeof *U.col);
            U.col[U.ncol++] = (Rng){at & ~(uint64_t)(ALIGN - 1), at + n};
        }
        if (step && !known) nc[ci].addr = b->addr, nc[ci].size = n, nc[ci].gen = gen, nc[ci].ok = ok;
    }
}

static void collect(const op_hdr *h, int depth) {
    NvnRecordPlan plan;
    if (nvn_record_plan((uintptr_t)h, &plan)) {
        // These are unique capture inputs, not cached bytes or pool resolutions. Neighbour eligibility, imported
        // storage and in-flight writes are still determined for this submission at the original capture boundary.
        for (size_t i = 0; i < plan.ncapture; i++)
            collect_binding((const p_bind_buf *)(plan.commands + plan.capture_offsets[i] + sizeof(op_hdr)));
        return;
    }
    // Raw probe commands and reference mode retain the complete interpreter, including CALL/JUMP support.
    for (;;) {
        if (h->size < sizeof *h || (h->size & 7) || h->op >= OP_COUNT_)
            rt_fatal("vk_usnap: corrupt command record at %p: op %u size %u", (const void *)h, h->op, h->size);
        const void *a = nvn_op_payload(h);
        if (h->op == OP_END) return;
        if (h->op == OP_JUMP) {
            h = (const op_hdr *)(uintptr_t)((const p_jump *)a)->target;
            continue;
        }
        if (h->op == OP_CALL && depth < CALL_DEPTH) collect(nvn_op_first(((const p_jump *)a)->target), depth + 1);
        if (h->op == OP_BIND_UBO) collect_binding(a);
        h = nvn_op_next(h);
    }
}

static int by_lo(const void *a, const void *b) {
    uint64_t x = ((const Rng *)a)->lo, y = ((const Rng *)b)->lo;
    return x < y ? -1 : x > y;
}
static int wr_by_lo(const void *a, const void *b) {
    uint64_t x = ((const Wrote *)a)->lo, y = ((const Wrote *)b)->lo;
    return x < y ? -1 : x > y;
}

// Sorts the collected ranges by lo. A town frame binds about 10,000 uniform ranges and qsort took half a millisecond
// of the copy's 0.96 ms on the game thread, so they go through an LSD radix sort on (lo - lowest) / ALIGN, three
// passes of 11 bits; qsort is left for a span that does not fit in 33 bits (2 TiB).
#define RADIX_BITS 11
static void sort_col(void) {
    static Rng *tmp;
    static int ctmp;
    int n = U.ncol;
    if (n < 2) return;
    uint64_t lo = UINT64_MAX, hi = 0;
    for (int i = 0; i < n; i++) {
        if (U.col[i].lo < lo) lo = U.col[i].lo;
        if (U.col[i].lo > hi) hi = U.col[i].lo;
    }
    if ((hi - lo) / ALIGN >> (3 * RADIX_BITS)) {
        qsort(U.col, (size_t)n, sizeof *U.col, by_lo);
        return;
    }
    if (ctmp < n) {
        free(tmp);
        ctmp = U.ccol;
        if (!(tmp = malloc((size_t)ctmp * sizeof *tmp))) rt_fatal("vk_usnap: out of memory");
    }
    Rng *src = U.col, *dst = tmp;
    for (int pass = 0; pass < 3; pass++) {
        int shift = pass * RADIX_BITS, count[1 << RADIX_BITS] = {0};
        for (int i = 0; i < n; i++) count[(src[i].lo - lo) / ALIGN >> shift & ((1 << RADIX_BITS) - 1)]++;
        for (int k = 0, sum = 0; k < 1 << RADIX_BITS; k++) {
            int c = count[k];
            count[k] = sum, sum += c;
        }
        for (int i = 0; i < n; i++) dst[count[(src[i].lo - lo) / ALIGN >> shift & ((1 << RADIX_BITS) - 1)]++] = src[i];
        Rng *t = src;
        src = dst, dst = t;
    }
    if (src != U.col) memcpy(U.col, src, (size_t)n * sizeof *src);   // three passes end in tmp
}

// Keeps the GPU writes of submissions that are not done, merged into disjoint ranges sorted by lo (the terrain rewrites
// one block before every draw: hundreds of equal entries), each with the newest fence among its parts.
static void wr_prune(void) {
    uint64_t done = vk_sync_fence_done();
    int n = 0;
    for (int i = 0; i < U.nwr; i++)
        if (U.wr[i].fence > done) U.wr[n++] = U.wr[i];
    qsort(U.wr, (size_t)n, sizeof *U.wr, wr_by_lo);
    int m = 0;
    for (int i = 0; i < n; i++) {
        if (m && U.wr[i].lo <= U.wr[m - 1].hi) {
            if (U.wr[i].hi > U.wr[m - 1].hi) U.wr[m - 1].hi = U.wr[i].hi;
            if (U.wr[i].fence > U.wr[m - 1].fence) U.wr[m - 1].fence = U.wr[i].fence;
        } else {
            U.wr[m++] = U.wr[i];
        }
    }
    U.nwr = m;
}
static int wr_hits(uint64_t lo, uint64_t hi) {   // wr_prune ran: disjoint, sorted
    int a = 0, b = U.nwr;
    while (a < b) {
        int k = (a + b) / 2;
        if (U.wr[k].hi <= lo) a = k + 1;
        else b = k;
    }
    return a < U.nwr && U.wr[a].lo < hi;
}

static void summary(void) {
    if (U.subs + U.off_subs < 3600) return;
    double s = U.subs ? (double)U.subs : 1.0;
    rt_log("vk_usnap: %llu submissions with a snapshot, %llu without; per submission %.0f ranges, %.1f KiB copied in "
           "%.3f ms, %.0f uniform bindings from the copy, %.1f dropped by GPU writes, %.1f left out (GPU writes in "
           "flight), %.1f refused (not an imported pool)",
           (unsigned long long)U.subs, (unsigned long long)U.off_subs, U.regions / s, U.bytes / s / 1024.0,
           U.copy_ns / s / 1e6, U.hits / s, U.drops / s, U.inflight / s, U.refused / s);
    U.subs = U.off_subs = U.regions = U.bytes = U.copy_ns = U.hits = U.drops = U.inflight = U.refused = 0;
}

// copy_regions's work, sliced for the replay workers (vk_exec_par): regions of the game's memory into the arena, then
// the host copy into the device copy in COPY_SLICE pieces.
#define COPY_SLICE (64u << 10)
typedef struct { uint8_t *dst, *map; const Reg *reg; uint64_t total; } CopyJob;
static void copy_some(void *arg, int lo, int hi) {
    const CopyJob *j = arg;
    for (int i = lo; i < hi; i++)
        memcpy(j->dst + j->reg[i].off, (const void *)(uintptr_t)j->reg[i].lo, j->reg[i].hi - j->reg[i].lo);
}
static void copy_down(void *arg, int lo, int hi) {
    const CopyJob *j = arg;
    uint64_t a = (uint64_t)lo * COPY_SLICE, b = (uint64_t)hi * COPY_SLICE;
    if (b > j->total) b = j->total;
    memcpy(j->map + a, j->dst + a, b - a);
}

// The bytes of regions reg[0..nreg) (total bytes in all) into a's device copy, through its host copy with DLSS. With
// par (the replay thread at a submission's start), split over the replay workers: about 700 regions and 0.7 MiB in
// Hyrule Field, half a millisecond of the submitting thread's time on one thread.
static void copy_regions(Arena *a, const Reg *reg, int nreg, uint64_t total, int par) {
    if (a->state != ARENA_CAPTURED) rt_fatal("vk_usnap: copying an arena still owned by another consumer");
    uint8_t *dst = a->map;
    if (a->cpu_needed) {
        if (!a->cpu) rt_fatal("vk_usnap: CPU snapshot was not admitted before capture");
        dst = a->cpu;
    }
    a->cpu_current = dst == a->cpu;
    CopyJob j = {dst, a->map, reg, total};
    if (par) vk_exec_par(copy_some, &j, nreg, 48);
    else copy_some(&j, 0, nreg);
    if (dst != a->map) {   // sequential writes into the device copy
        int slices = (int)((total + COPY_SLICE - 1) / COPY_SLICE);
        if (par) vk_exec_par(copy_down, &j, slices, 2);
        else copy_down(&j, 0, slices);
    }
    vmaFlushAllocation(vk_ctx()->vma, a->alloc, 0, total);   // a no-op on coherent memory
}

// NX2NAVI_REPLAY_ASYNC, the submitting thread before the submission is queued for the replay: the uniform ranges it
// binds are copied now, while they hold what the game submitted. vk_usnap_begin takes the copy over when the replay
// reaches the submission, and leaves out there what GPU writes in flight touch (the replay knows them only then).
static Taken *capture_inventory(const uint64_t *handles, int n) {
    if (!U.mode) U.mode = rt_knob("UBO_SNAPSHOT", "1") + 1;
    if (n <= 0 || !RT_KNOB_ON(U.mode - 1)) return NULL;
    uint64_t t0 = kern_now_ns();
    Taken *t = calloc(1, sizeof *t);
    if (!t) rt_fatal("vk_usnap: out of memory");
    int creg = 0;
    plat_mutex_lock(&gather_lock);
    U.ncol = 0;
    for (int i = 0; i < n; i++)
        if (handles[i]) collect(nvn_op_first(handles[i]), 0);
    sort_col();
    for (int i = 0; i < U.ncol;) {   // merged, keeping what lies wholly in one imported pool
        uint64_t lo = U.col[i].lo, hi = U.col[i].hi;
        for (i++; i < U.ncol && U.col[i].lo <= hi; i++)
            if (U.col[i].hi > hi) hi = U.col[i].hi;
        VkMemSpan sp;
        if (!vk_mem_resolve(lo, hi - lo, &sp) || sp.alloc || !sp.pool || sp.avail < hi - lo ||
            (sp.cls != VK_MCLS_HOST_CACHED && sp.cls != VK_MCLS_HOST_UNC)) {
            t->refused++;
            continue;
        }
        if (t->nreg == creg) t->reg = grow(t->reg, &creg, sizeof *t->reg);
        t->reg[t->nreg++] = (Reg){lo, hi, t->total, 0};
        t->total += (hi - lo + ALIGN - 1) & ~(uint64_t)(ALIGN - 1);
    }
    plat_mutex_unlock(&gather_lock);
    t->ns = kern_now_ns() - t0;
    return t;
}

static void taken_free(Taken *t);
VkUsnapCapture *vk_usnap_take(const uint64_t *handles, int n) {
    for (;;) {
        if (vk_sync_stopping() || vk_device_is_lost()) return NULL;
        Taken *t = capture_inventory(handles, n);
        if (!t) return NULL;
        VkResult result = VK_SUCCESS;
        RcAdmissionVector peak = {{0}};
        if (t->nreg) t->arena = arena_try_get(t->total, &result, &peak);
        if (result == VK_SUCCESS) {
            if (t->arena) {
                if (t->arena->cpu_needed) t->owners = motion_owner_acquire();
                copy_regions(t->arena, t->reg, t->nreg, t->total, 0);
            }
            t->copied = 1;
            return t;
        }
        // Keep command ownership, not an unpinned guest mapping inventory, across capacity waits.
        // The next attempt resolves the submitted ranges again before observing any bytes.
        taken_free(t);
        if (result != VK_NOT_READY)
            rt_fatal("vk_usnap: required snapshot allocation failed (%d); inputs were not replaced with live memory", (int)result);
        vk_queue_lock();
        vk_queue_unlock();
        RcBudgetProgress progress;
        resource_core_budget_service(1, &peak, &progress);
        if (!(progress.reclaim & RC_BUDGET_RECLAIM_DESTROYED))
            resource_core_budget_wait_since(progress.event, 16);
    }
}

static void taken_free(Taken *t) {
    if (!t) return;
    if (t->arena) arena_return(t->arena, ARENA_CAPTURED);
    motion_owner_release(t->owners);
    free(t->reg);
    free(t);
}

// Runs before recording, while the submission inventory is serialized. This attempt never waits: on refusal
// the submission owner drops its lock, services pressure, then rebuilds the inventory before trying again.
VkResult vk_usnap_preflight(const uint64_t *handles, int n, RcAdmissionVector *refused_peak) {
    *refused_peak = (RcAdmissionVector){{0}};
    if (selected_capture) return VK_SUCCESS;
    Taken *t = capture_inventory(handles, n);
    if (!t) return VK_SUCCESS;
    VkResult result = VK_SUCCESS;
    if (t->nreg) t->arena = arena_try_get(t->total, &result, refused_peak);
    if (result != VK_SUCCESS) { taken_free(t); return result; }
    selected_capture = t;
    return VK_SUCCESS;
}

void vk_usnap_cancel(VkUsnapCapture *capture) { taken_free(capture); }
void vk_usnap_select(VkUsnapCapture *capture) {
    if (capture && selected_capture) rt_fatal("vk_usnap: replacing an unconsumed submission capture");
    // Clearing a selection cancels a submission that did not enter snapshot replay (for example an empty one).
    if (!capture) taken_free(selected_capture);
    selected_capture = capture;
}

// The copy vk_usnap_take made for this submission becomes the replay's. 0: none was taken.
static int adopt(void) {
    Taken *t = selected_capture;
    selected_capture = NULL;
    if (!t) return 0;
    U.refused += t->refused;
    if (t->arena) {
        // Synchronous preflight reserved capacity and inventory only. The caller has now frozen the CPU event
        // cutoff, so this is the original observation boundary; a pressure wait never captures bytes too early.
        if (!t->copied) {
            if (t->arena->cpu_needed) t->owners = motion_owner_acquire();
            copy_regions(t->arena, t->reg, t->nreg, t->total, 1);
        }
        wr_prune();
        while (U.creg < t->nreg) U.reg = grow(U.reg, &U.creg, sizeof *U.reg);
        memcpy(U.reg, t->reg, (size_t)t->nreg * sizeof *U.reg);
        U.nreg = t->nreg;
        for (int i = 0; i < U.nreg; i++)   // a GPU write in flight: the mirror holds those bytes, not guest memory
            if (wr_hits(U.reg[i].lo, U.reg[i].hi)) U.reg[i].dropped = 1, U.inflight++;
        U.arena = t->arena, t->arena = NULL;
        if (U.arena->state != ARENA_CAPTURED) rt_fatal("vk_usnap: invalid queued capture owner");
        U.arena->state = ARENA_RECORDING;
        U.on = 1;
        U.owners = t->owners, t->owners = NULL;
        U.subs++, U.regions += (uint64_t)U.nreg, U.bytes += t->total, U.copy_ns += t->ns;
    }
    taken_free(t);
    return 1;
}

void vk_usnap_begin(const uint64_t *handles, int n, uint64_t fence) {
    RP_SCOPE(rp_snapshot, RP_USNAP_BEGIN);
    RP_VALUE(RPK_HANDLES, n);
    if (U.arena) rt_fatal("vk_usnap: previous recording still owns its arena");
    U.proofs = resource_prep_mode() != 0;   // fixed process mode, established before replay workers start
    if (!U.mode) U.mode = rt_knob("UBO_SNAPSHOT", "1") + 1;   // stored +1: 0 is "not read yet"
    motion_owner_release(U.owners), U.owners = NULL;
    U.on = 0, U.fence = fence, U.gen++, U.capture++;
    if (!U.capture) rt_fatal("vk_usnap: capture identity exhausted");
    summary();
    if (!RT_KNOB_ON(U.mode - 1)) {
        RP_VALUE(RPK_OUTCOME, RPO_DISABLED);
        U.off_subs++;
        wr_prune();   // vk_usnap_drop goes on listing the GPU's writes with snapshots off: without this the list only grew
        return;
    }
    if (RP_CALL(RP_USNAP_ADOPT, adopt())) {
        RP_VALUE(RPK_OUTCOME, RPO_ADOPTED);
        return;
    }
    if (!gfx_replay_async() && vk_dlaa_available()) U.owners = motion_owner_acquire();
    uint64_t t0 = kern_now_ns();
    RP_CALL(RP_USNAP_GATHER_LOCK, plat_mutex_lock(&gather_lock));
    RP_SCOPE(rp_gather, RP_USNAP_GATHER);
    U.ncol = 0;
    for (int i = 0; i < n; i++)
        if (handles[i]) collect(nvn_op_first(handles[i]), 0);
    RP_VALUE(RPK_REGIONS_IN, U.ncol);
    RP_END(rp_gather);
    { RP_SCOPE(rp_sort, RP_USNAP_SORT); sort_col(); wr_prune(); }
    // merge, keeping only what lies wholly in one imported pool and no GPU write in flight touches
    RP_SCOPE(rp_validate, RP_USNAP_VALIDATE);
#if NX2NAVI_REPLAY_PHASES
    uint64_t rp_refused = U.refused, rp_inflight = U.inflight;
#endif
    U.nreg = 0;
    uint64_t total = 0;
    for (int i = 0; i < U.ncol;) {
        uint64_t lo = U.col[i].lo, hi = U.col[i].hi;
        for (i++; i < U.ncol && U.col[i].lo <= hi; i++)
            if (U.col[i].hi > hi) hi = U.col[i].hi;
        VkMemSpan sp;
        if (!vk_mem_lookup(lo, hi - lo, &sp) || sp.alloc || !sp.pool || sp.avail < hi - lo ||
            (sp.cls != VK_MCLS_HOST_CACHED && sp.cls != VK_MCLS_HOST_UNC)) {
            U.refused++;
            continue;
        }
        if (wr_hits(lo, hi)) {
            U.inflight++;
            continue;
        }
        if (U.nreg == U.creg) U.reg = grow(U.reg, &U.creg, sizeof *U.reg);
        U.reg[U.nreg++] = (Reg){lo, hi, total, 0};
        total += (hi - lo + ALIGN - 1) & ~(uint64_t)(ALIGN - 1);
    }
    RP_VALUE(RPK_REGIONS_KEPT, U.nreg);
    RP_VALUE(RPK_BYTES, total);
    RP_VALUE(RPK_REFUSED, U.refused - rp_refused);
    RP_VALUE(RPK_INFLIGHT, U.inflight - rp_inflight);
    RP_END(rp_validate);
    plat_mutex_unlock(&gather_lock);
    if (!U.nreg) { RP_VALUE(RPK_OUTCOME, RPO_NO_REGIONS); return; }
    VkResult allocation_result;
    RcAdmissionVector refused_peak;
    U.arena = RP_CALL(RP_USNAP_ARENA, arena_try_get(total, &allocation_result, &refused_peak));
    if (!U.arena)
        rt_fatal("vk_usnap: recording reached an unprepared snapshot (%d); admission must precede recording",
                 (int)allocation_result);
    RP_CALL(RP_USNAP_COPY, copy_regions(U.arena, U.reg, U.nreg, total, 1));   // the replay thread at the submission's start
    U.arena->state = ARENA_RECORDING;
    RP_VALUE(RPK_OUTCOME, RPO_FRESH_COPY);
    U.on = 1;
    U.subs++, U.regions += (uint64_t)U.nreg, U.bytes += total, U.copy_ns += kern_now_ns() - t0;
}

void vk_usnap_end(uint64_t fence) {
    if (U.arena) {
        Arena *a = U.arena;
        if (a->state != ARENA_RECORDING) rt_fatal("vk_usnap: submitting an unowned arena");
        U.arena = NULL;
        a->state = ARENA_SUBMITTED;
        vk_completion_add_owned(fence, arena_done, arena_cancel, a);
    }
    motion_owner_release(U.owners), U.owners = NULL;
    U.on = 0, U.gen++;
    // The next begin advances capture even if it reuses the same arena and region indices.
}

// First region whose end is above a.
static int first_above(uint64_t a) {
    int lo = 0, hi = U.nreg;
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (U.reg[m].hi <= a) lo = m + 1;
        else hi = m;
    }
    return lo;
}

int vk_usnap_find_lease(uint64_t addr, uint64_t n, uint64_t align, VkDescriptorBufferInfo *out, VkUsnapLease *lease) {
    if (lease) *lease = (VkUsnapLease){0};
    if (!U.on || !n || !align || n > UINT64_MAX - addr) return 0;
    // Consecutive bindings mostly name the region the last one did: that one is tried before the binary search. The
    // regions are sorted and disjoint, so the region that holds addr is the one first_above finds.
    static _Thread_local int hint;   // per thread: the replay workers look up at once
    int i = hint;
    if (i >= U.nreg || addr < U.reg[i].lo || addr >= U.reg[i].hi) i = first_above(addr);
    if (i >= U.nreg) return 0;
    const Reg *r = &U.reg[i];
    uint64_t dropped = __atomic_load_n(&r->dropped, __ATOMIC_ACQUIRE);
    if ((dropped && dropped <= vk_exec_epoch(0)) || addr < r->lo || addr + n > r->hi) return 0;
    uint64_t off = r->off + (addr - r->lo);
    if (off % align) return 0;
    *out = (VkDescriptorBufferInfo){U.arena->buf, off, n};
    if (lease) *lease = (VkUsnapLease){U.capture, addr, n, align, (uint32_t)i, 0};
    U.hits++;
    hint = i;
    return 1;
}

int vk_usnap_find(uint64_t addr, uint64_t n, uint64_t align, VkDescriptorBufferInfo *out) {
    return vk_usnap_find_lease(addr, n, align, out, NULL);
}

static const Reg *lease_region(const VkUsnapLease *lease) {
    if (!lease || !U.on || !lease->capture || lease->capture != U.capture || lease->region >= (uint32_t)U.nreg)
        return NULL;
    const Reg *r = &U.reg[lease->region];
    return lease->addr >= r->lo && lease->addr < r->hi && lease->size && lease->size <= r->hi - lease->addr &&
           lease->align && !((r->off + lease->addr - r->lo) % lease->align) ? r : NULL;
}

int vk_usnap_lease_valid(const VkUsnapLease *lease) {
    const Reg *r = lease_region(lease);
    if (!r) return 0;
    // Capture lifetime is held by the recording context; only dropped may change under replay workers. The check
    // must use the consumer's epoch every time: an early worker can see a later drop without that drop applying yet.
    uint64_t dropped = __atomic_load_n(&r->dropped, __ATOMIC_ACQUIRE);
    return !(dropped && dropped <= vk_exec_epoch(0));
}

uint64_t vk_usnap_capture(void) { return U.on ? U.capture : 0; }

_Static_assert(VK_USNAP_PROOF_BUCKETS == 64, "snapshot proof buckets must fit the dependency mask");

// The closing acquire fence keeps bucket/region reads before the serial recheck. All concurrently accessed drop
// fields are atomic; capture and region storage cannot change until the submission's replay workers have joined.
static uint64_t proof_serial_after(void) {
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&U.proof_serial, __ATOMIC_RELAXED);
}

void vk_usnap_proof_begin(VkUsnapProof *p) {
    p->sealed = 0, p->buckets = 0, p->horizon = 0;
    p->capture = vk_usnap_capture();
    p->epoch = vk_exec_epoch(0);
    p->serial = __atomic_load_n(&U.proof_serial, __ATOMIC_ACQUIRE);
    p->building = U.proofs && p->capture && !(p->serial & 1);
    // Unused bucket entries are intentionally untouched: an immutable mask determines which ones end initializes.
}

int vk_usnap_proof_add(VkUsnapProof *p, const VkUsnapLease *lease) {
    if (!p->building) return 0;
    const Reg *r = lease_region(lease);
    if (!r || lease->capture != p->capture) return p->building = 0;
    uint64_t dropped = __atomic_load_n(&r->dropped, __ATOMIC_ACQUIRE);
    if (dropped && dropped <= vk_exec_epoch(0)) return p->building = 0;
    if (dropped && (!p->horizon || dropped < p->horizon)) p->horizon = dropped;
    p->buckets |= 1ull << (lease->region % VK_USNAP_PROOF_BUCKETS);
    return 1;
}

int vk_usnap_proof_end_into(VkUsnapProof *p, VkUsnapProof *dst) {
    if (!p->building) return 0;
    p->building = 0;
    for (uint64_t mask = p->buckets; mask; mask &= mask - 1) {
        unsigned k = (unsigned)__builtin_ctzll(mask);
        dst->version[k] = __atomic_load_n(&U.proof_bucket[k], __ATOMIC_ACQUIRE);
    }
    dst->sealed = p->capture == vk_usnap_capture() && p->epoch == vk_exec_epoch(0) && p->serial == proof_serial_after() &&
                  (!p->horizon || vk_exec_epoch(0) < p->horizon);
    if (dst->sealed && p != dst) {
        dst->capture = p->capture;
        dst->serial = p->serial;
        dst->epoch = p->epoch;
        dst->horizon = p->horizon;
        dst->buckets = p->buckets;
        dst->building = 0;
    }
    return dst->sealed;
}

int vk_usnap_proof_end(VkUsnapProof *p) { return vk_usnap_proof_end_into(p, p); }

// Return the publication serial verified by this read. Inheritance needs that serial without changing
// the retained proof. The ordinary guard also caches it after a successful comparison.
static int proof_read_valid(const VkUsnapProof *p, uint64_t *verified) {
    if (!p->sealed || !p->capture || p->capture != vk_usnap_capture() ||
        (p->horizon && vk_exec_epoch(0) >= p->horizon)) return 0;
    uint64_t serial = __atomic_load_n(&U.proof_serial, __ATOMIC_ACQUIRE);
    if (serial & 1) return 0;
    if (serial != p->serial) {
        for (uint64_t mask = p->buckets; mask; mask &= mask - 1) {
            unsigned k = (unsigned)__builtin_ctzll(mask);
            if (p->version[k] != __atomic_load_n(&U.proof_bucket[k], __ATOMIC_ACQUIRE)) return 0;
        }
        if (serial != proof_serial_after()) return 0;
    }
    *verified = serial;
    return 1;
}

int vk_usnap_proof_valid(VkUsnapProof *p) {
    uint64_t serial;
    if (!proof_read_valid(p, &serial)) return 0;
    if (p->serial != serial) p->serial = serial;
    return 1;
}

int vk_usnap_proof_inherit(VkUsnapProof *p, const VkUsnapProof *prior) {
    if (!p->building) return 0;
    if (p == prior) return p->building = 0;
    uint64_t serial;
    if (!proof_read_valid(prior, &serial) || prior->capture != p->capture || serial != p->serial ||
        p->epoch != vk_exec_epoch(0)) return p->building = 0;
    p->buckets |= prior->buckets;
    if (prior->horizon && (!p->horizon || prior->horizon < p->horizon)) p->horizon = prior->horizon;
    return 1;
}

static PlatMutex drop_lock = PLAT_MUTEX_INIT;   // the replay workers' shaders write storage at once

// The replay workers (vk_exec.c NX2NAVI_REPLAY_PIPE) record a group's draws while the submitting thread goes on past
// it: a drop holds from its place in the stream on (vk_exec_epoch), so a chunk does not see the drops of ops after its
// group, and the submitting thread sees every one.
void vk_usnap_drop(uint64_t addr, uint64_t n) {
    if (!U.mode || !n) return;
    uint64_t ep = vk_exec_epoch(1);
    int lk = vk_exec_shared();
    if (lk) plat_mutex_lock(&drop_lock);
    if (U.nwr == U.cwr) U.wr = grow(U.wr, &U.cwr, sizeof *U.wr);
    U.wr[U.nwr++] = (Wrote){addr, addr + n, U.fence, ep};
    uint64_t changed = 0, serial = 0;
    if (U.on)
        for (int i = first_above(addr); i < U.nreg && U.reg[i].lo < addr + n; i++)
            if (!__atomic_load_n(&U.reg[i].dropped, __ATOMIC_RELAXED) ||
                ep < __atomic_load_n(&U.reg[i].dropped, __ATOMIC_RELAXED)) {
                if (U.proofs && !changed) {
                    serial = __atomic_load_n(&U.proof_serial, __ATOMIC_RELAXED);
                    if ((serial & 1) || serial > UINT64_MAX - 2) rt_fatal("vk_usnap: drop publication exhausted");
                    // The acquire/release exchange keeps the region changes after the odd publication as well as
                    // ordering it after an earlier writer. drop_lock serializes writers when replay is shared.
                    __atomic_exchange_n(&U.proof_serial, serial + 1, __ATOMIC_ACQ_REL);
                }
                if (U.proofs) changed |= 1ull << ((uint32_t)i % VK_USNAP_PROOF_BUCKETS);
                if (!__atomic_load_n(&U.reg[i].dropped, __ATOMIC_RELAXED)) U.drops++;
                __atomic_store_n(&U.reg[i].dropped, ep, __ATOMIC_RELEASE);
                __atomic_add_fetch(&U.gen, 1, __ATOMIC_RELAXED);
            }
    for (uint64_t mask = changed; mask; mask &= mask - 1)
        __atomic_store_n(&U.proof_bucket[(unsigned)__builtin_ctzll(mask)], serial + 2, __ATOMIC_RELEASE);
    if (changed) __atomic_store_n(&U.proof_serial, serial + 2, __ATOMIC_RELEASE);
    if (lk) plat_mutex_unlock(&drop_lock);
}

uint64_t vk_usnap_gen(void) { return __atomic_load_n(&U.gen, __ATOMIC_RELAXED); }

// A GPU write of a submission not known to be complete touches [lo, hi). A linear scan: vk_usnap_drop appends after
// wr_prune sorted the list, so wr_hits's binary search does not hold here; only called on rare paths.
static int wr_overlaps(uint64_t lo, uint64_t hi) {
    uint64_t ep = vk_exec_epoch(0);
    for (int i = 0; i < U.nwr; i++)
        if (U.wr[i].lo < hi && lo < U.wr[i].hi && U.wr[i].epoch <= ep) return 1;
    return 0;
}

static int cpu_written(uint64_t addr, uint64_t n) {   // the same test vk_usnap_begin keeps regions by
    VkMemSpan sp;
    return vk_mem_lookup(addr, n, &sp) && !sp.alloc && sp.pool && sp.avail >= n &&
           (sp.cls == VK_MCLS_HOST_CACHED || sp.cls == VK_MCLS_HOST_UNC);
}

static int readable_source(uint64_t addr, uint64_t n, const uint8_t **src) {
    const uint8_t *s = vk_usnap_bytes(addr, n);
    if (s) return *src = s, 1;
    if (!n || !cpu_written(addr, n)) return 0;
    int lk = vk_exec_shared();   // a chunk's drop may grow the list
    if (lk) plat_mutex_lock(&drop_lock);
    int w = wr_overlaps(addr, addr + n);
    if (lk) plat_mutex_unlock(&drop_lock);
    if (w) return 0;
    *src = (const uint8_t *)(uintptr_t)addr;
    return 2;
}

int vk_usnap_read(uint64_t addr, uint64_t n, void *dst) {
    const uint8_t *src;
    int origin = readable_source(addr, n, &src);
    if (origin) memcpy(dst, src, n);
    return origin;
}

int vk_usnap_equal_tail(uint64_t addr, uint64_t size, uint64_t skip, const void *expected) {
    const uint8_t *src;
    // Resolve the full original binding so the submission snapshot and pending-write
    // checks use the same range as the initial capture.
    return skip < size && readable_source(addr, size, &src) &&
           !memcmp(src + skip, (const uint8_t *)expected + skip, size - skip);
}

int vk_usnap_why(uint64_t addr, uint64_t n) {
    if (!U.on) return VK_USNAP_NO_SNAPSHOT;
    int i = first_above(addr);
    if (i < U.nreg && addr >= U.reg[i].lo && addr + n <= U.reg[i].hi)
        return U.reg[i].dropped ? VK_USNAP_DROPPED : VK_USNAP_FOUND;
    if (wr_overlaps(addr, addr + n)) return VK_USNAP_IN_FLIGHT;
    if (!cpu_written(addr, n)) return VK_USNAP_NOT_CPU;
    return VK_USNAP_NOT_BOUND;
}

// the host copy where there is one (DLSS), else the device copy
static uint8_t *host_copy(void) { return U.arena->cpu_current ? U.arena->cpu : U.arena->map; }

const uint8_t *vk_usnap_map(void) { return U.arena ? host_copy() : NULL; }

const uint8_t *vk_usnap_bytes(uint64_t addr, uint64_t n) {
    VkDescriptorBufferInfo bi;
    return vk_usnap_find(addr, n, 1, &bi) ? host_copy() + bi.offset : NULL;
}

// The arenas back on the free list (vk_exec_draw_shutdown: the device is idle, every completion ran).
void vk_usnap_shutdown(void) {
    vk_usnap_select(NULL);
    if (U.arena) rt_fatal("vk_usnap: shutdown while snapshot replay still owns an arena");
    motion_owner_shutdown();
    motion_owner_release(U.owners), U.owners = NULL;
    vk_usnap_reclaim_reusable();
}

// NX2NAVI_TRACE=perf "mem: sizes" (perf.c): reusable uniform snapshot arenas and the
// GPU-write list (the replay thread's; read without a lock, a line may be one write behind).
void vk_usnap_sizes(PerfSizes *s) {
    uint64_t n = 0, b = 0;
    plat_mutex_lock(&free_lock);
    for (const Arena *a = free_arenas; a; a = a->next) n++, b += a->size;
    plat_mutex_unlock(&free_lock);
    perf_size(s, "free uniform snapshot arenas", n, 0, b);
    perf_size(s, "uniform snapshot GPU writes", (uint64_t)__atomic_load_n(&U.nwr, __ATOMIC_RELAXED), 0, PERF_SIZE_NONE);
}

// The producer publishes sorted, disjoint ranges. Zero means this binding has no owner.
static unsigned motion_owner_slot(uint64_t address, uint64_t size) {
    unsigned lo = 0, hi = U.owners->count;
    if (!hi || address < U.owners->bindings[0].address) return 0;
    const MotionOwnerBinding *last = &U.owners->bindings[hi - 1];
    if (address >= last->address && address - last->address >= last->size) return 0;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (U.owners->bindings[mid].address <= address) lo = mid + 1;
        else hi = mid;
    }
    if (!lo) return 0;
    const MotionOwnerBinding *b = &U.owners->bindings[lo - 1];
    if (size > b->size || address - b->address > b->size - size) return 0;
    return lo;
}

int vk_usnap_motion_owner(uint64_t address, uint64_t size, MotionOwner *out) {
    if (!U.on || !U.owners || !size || address > UINT64_MAX - size) return 0;
    // Consecutive scene draws often bind the same camera, material and shape data.
    // Ownership is immutable within a capture. Readability is checked separately at the draw's epoch.
    typedef struct { uint64_t capture, address, size; unsigned slot; } OwnerHint;
    static _Thread_local OwnerHint hints[64];
    unsigned index = (unsigned)(((address >> 8) * UINT64_C(0x9e3779b97f4a7c15)) >> 58);
    OwnerHint *hint = &hints[index];
    if (hint->capture != U.capture || hint->address != address || hint->size != size) {
        *hint = (OwnerHint){U.capture, address, size, motion_owner_slot(address, size)};
    }
    if (!hint->slot) return 0;
    *out = U.owners->bindings[hint->slot - 1].owner;
    return 1;
}
