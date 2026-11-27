// Uniform blocks as of the submit call. NVN starts the GPU when nvnQueueSubmitCommands returns and the GPU reads the
// constants soon after; here the replay records for several milliseconds, and the GPU reads a pool's bytes when it
// runs the part that uses them (the VRAM mirror's sync copies run then, vk_memory.c "VRAM mirror"). Meanwhile the game,
// having handed the frame over, rewrites per-object uniform blocks on other threads with no fence: late draws read
// another object's matrix (phantom rocks, a flat far field; NX2navi 1.2.1's producer f_70008c6460, 14-24 ms after the
// submit). So at the start of a submission's recording every uniform range it binds is copied into an arena of its own,
// and the uniform bindings of the replay use the copy.
// - Only ranges of imported pools (memory the CPU writes) are copied, aligned out to 256 bytes (the largest
//   minUniformBufferOffsetAlignment) and at most 64 KiB from the bound address, overlapping ones merged.
// - Immutable copied bytes retain their mapping and a pre-copy producer observation. Each binding checks its actual
//   ordered input position, including preceding GPU writes to aliased ranges and writes that settled after the copy.
// - The arena goes back to a free list after final graphics completion or cancellation with no outstanding GPU users.
// Synchronous preflight reserves capacity; vk_exec_record takes the copy at its observation cutoff. With
// NX2NAVI_REPLAY_ASYNC the submitting thread copies before queuing the exact capture for replay, which can lag up to
// a frame. Copying on that thread's later replay would observe intervening guest writes: in a
// graveyard the block of the shadow pass came out with another block's values in the frame its allocator moved on to
// the next stretch of memory, about every 364 frames, and that frame's sunlight was all in shadow (a dark frame with
// the interface intact). NX2NAVI_UBO_SNAPSHOT=0 binds live memory as before; =ab alternates (NX2NAVI_AB).
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "nvn_api.h"
#include "resource_core_vma.h"
#include "resource_host_write.h"
#include "vk.h"
#include "vk_exec.h"
#include "motion_owner.h"
#include "replay_phase_trace.h"
#include "vk_dlaa.h"
#include "platform/platform.h"

#define ALIGN 256u
#define MAX_RANGE (64u << 10)
#define ARENA_MIN (4u << 20)
#define CALL_DEPTH 16

enum {
    ARENA_REUSABLE, ARENA_RESERVED, ARENA_CAPTURING, ARENA_QUEUED, ARENA_RECORDING,
    ARENA_PENDING_COMPLETION, ARENA_RETIRING
};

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
typedef struct {
    uint64_t lo, hi, off;
    MemBackingCapture *mapping;
    VkMemSpanCapture *import;
    unsigned unavailable;
} Reg;
typedef struct {
    RcRegistryGpuCapture read;
    RcSourceRange *coverage;
    uint32_t count;
} ProducerObservation;

static struct {
    int mode;                   // rt_knob: 0 off, 1 on, 2 ab
    MotionOwnerSnapshot *owners;
    int on;                     // this submission has a snapshot
    uint64_t fence, gen, capture;
    Arena *arena;
    Rng *col;                   // collected ranges
    int ncol, ccol;
    Rng *sort_tmp;
    int sort_cap;
    Reg *reg;                   // merged, sorted by lo, disjoint
    int nreg;
    ProducerObservation producer;
    // since the last summary
    uint64_t subs, regions, bytes, copy_ns, hits, refused, off_subs;
} U;

static Arena *free_arenas;
static PlatMutex free_lock = PLAT_MUTEX_INIT;
static PlatCond free_idle = PLAT_COND_INIT;
static unsigned retiring_lists;
static int arenas_stopped;
// Inventory collection uses shared sort scratch and a shared neighbour cache.
static PlatMutex gather_lock = PLAT_MUTEX_INIT;

// This owner travels with one replay request. Its identity survives queueing without depending on the final fence.
struct VkUsnapCapture {
    MotionOwnerSnapshot *owners;
    Arena *arena;
    Reg *reg;
    ProducerObservation producer;
    int nreg, enabled;
    unsigned state;
    uint64_t id, total, refused, ns;
};
static uint64_t next_capture_id;

static int by_backing_offset(const void *left, const void *right) {
    const RcSourceRange *a = left, *b = right;
    if (a->backing != b->backing) return a->backing < b->backing ? -1 : 1;
    return a->offset < b->offset ? -1 : a->offset > b->offset;
}

static uint32_t normalize_ranges(RcSourceRange *ranges, uint32_t count) {
    if (count < 2) return count;
    qsort(ranges, count, sizeof *ranges, by_backing_offset);
    uint32_t n = 1;
    for (uint32_t i = 1; i < count; i++) {
        RcSourceRange *tail = &ranges[n - 1], next = ranges[i];
        if (tail->backing == next.backing && next.offset <= tail->offset + tail->size) {
            uint64_t end = next.offset + next.size;
            if (end > tail->offset + tail->size) tail->size = end - tail->offset;
        } else ranges[n++] = next;
    }
    return n;
}

static void producer_begin(ProducerObservation *observation, const Reg *regions, int nreg) {
    uint32_t count = 0;
    for (int i = 0; i < nreg; i++) {
        uint32_t n;
        mem_backing_intervals(regions[i].mapping, &n);
        if (n > UINT32_MAX - count) return;
        count += n;
    }
    if (!count || (uint64_t)count * sizeof(RcSourceRange) > SIZE_MAX) return;
    RcSourceRange *ranges = malloc((size_t)count * sizeof *ranges);
    if (!ranges) return;
    uint32_t at = 0;
    for (int i = 0; i < nreg; i++) {
        uint32_t n;
        const RcInterval *mapped = mem_backing_intervals(regions[i].mapping, &n);
        for (uint32_t j = 0; j < n; j++) ranges[at++] = mapped[j].range;
    }
    count = normalize_ranges(ranges, count);
    if (rc_registry_gpu_capture_begin(rc_registry_runtime(), ranges, count, &observation->read) == RC_REGISTRY_OK) {
        observation->coverage = ranges;
        observation->count = count;
    } else free(ranges);
}

static void producer_end(ProducerObservation *observation) {
    if (observation->read.id &&
        rc_registry_gpu_capture_end(rc_registry_runtime(), &observation->read) != RC_REGISTRY_OK)
        rt_fatal("vk_usnap: releasing a producer observation without ownership");
    free(observation->coverage);
    *observation = (ProducerObservation){0};
}

static void source_release(Reg *source) {
    vk_mem_span_capture_release(&source->import);
    mem_backing_release(&source->mapping);
}

static void regions_release(Reg *regions, int count) {
    for (int i = 0; i < count; i++) source_release(&regions[i]);
    free(regions);
}

static int cpu_pool_span(uint64_t addr, uint64_t size, VkMemSpan *span) {
    return size && size <= UINT64_MAX - addr && vk_mem_lookup(addr, size, span) && !span->alloc && span->pool &&
        span->avail >= size && (span->cls == VK_MCLS_HOST_CACHED || span->cls == VK_MCLS_HOST_UNC);
}

static int source_retain(Reg *source) {
    VkMemSpan span;
    uint64_t size = source->hi - source->lo;
    if (!cpu_pool_span(source->lo, size, &span)) return 0;
    source->import = vk_mem_span_capture(source->lo, size, &span);
    if (source->import && mem_backing_capture(source->lo, size, &source->mapping) == RC_BACKING_OK &&
        vk_mem_canonical_source_qualify_expected(source->mapping, source->import) == RC_REGISTRY_OK) return 1;
    source_release(source);
    return 0;
}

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
static void arena_cancel_host_reservation(Arena *a) {
    if (a->host_budget.token.ledger && resource_core_budget_cancel(&a->host_budget) != RC_ADMISSION_OK)
        rt_fatal("vk_usnap: CPU snapshot reservation cancellation failed");
}
static void arena_retire(Arena *a) {
    if (a->state != ARENA_REUSABLE) rt_fatal("vk_usnap: retiring an arena with a capture owner");
    a->state = ARENA_RETIRING;
}
static void arena_destroy(Arena *a) {
    if (a->state != ARENA_RETIRING) rt_fatal("vk_usnap: destroying an arena before retirement");
    if (a->cpu) {
        if (resource_core_budget_retire(&a->host_budget) != RC_ADMISSION_OK)
            rt_fatal("vk_usnap: CPU snapshot lost its capacity owner");
        free(a->cpu);
        if (resource_core_budget_destroyed(&a->host_budget) != RC_ADMISSION_OK)
            rt_fatal("vk_usnap: CPU snapshot capacity destruction failed");
    } else arena_cancel_host_reservation(a);
    resource_core_vma_destroy_buffer(vk_ctx()->vma, a->buf, a->alloc);
    free(a);
}
// free_lock held. Once detached, the list owns its allocations until all native destroys have returned.
static Arena *arena_detach_all(void) {
    Arena *list = free_arenas;
    free_arenas = NULL;
    if (list) {
        retiring_lists++;
        for (Arena *a = list; a; a = a->next) arena_retire(a);
    }
    return list;
}
static uint64_t arena_destroy_list(Arena *list) {
    if (!list) return 0;
    uint64_t count = 0;
    while (list) {
        Arena *next = list->next;
        arena_destroy(list);
        list = next;
        count++;
    }
    plat_mutex_lock(&free_lock);
    if (!--retiring_lists) plat_cond_broadcast(&free_idle);
    plat_mutex_unlock(&free_lock);
    return count;
}
// Detach under the reuse lock and destroy outside it. The count is diagnostic; OS/heap samples establish relief.
uint64_t vk_usnap_reclaim_reusable(void) {
    plat_mutex_lock(&free_lock);
    Arena *list = arenas_stopped ? NULL : arena_detach_all();
    plat_mutex_unlock(&free_lock);
    return arena_destroy_list(list);
}

static void arena_shutdown(void) {
    plat_mutex_lock(&free_lock);
    arenas_stopped = 1;
    while (retiring_lists) plat_cond_wait(&free_idle, &free_lock);
    Arena *list = arena_detach_all();
    plat_mutex_unlock(&free_lock);
    arena_destroy_list(list);
}
static unsigned arena_reclaim(void *context, const RcAdmissionVector *deficit) {
    (void)context;
    RcAdmissionVector remaining = *deficit;
    Arena *victims = NULL;
    plat_mutex_lock(&free_lock);
    if (arenas_stopped) {
        plat_mutex_unlock(&free_lock);
        return RC_BUDGET_RECLAIM_NONE;
    }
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
        arena_retire(a);
        a->next = victims; victims = a;
        // This bounds victim selection only. The service must observe actual relief before admitting work.
        for (unsigned d = 0; d < RC_ADMISSION_MAX_DOMAINS; d++)
            remaining.amount[d] = remaining.amount[d] > cost.amount[d] ? remaining.amount[d] - cost.amount[d] : 0;
    }
    if (victims) retiring_lists++;
    plat_mutex_unlock(&free_lock);
    return arena_destroy_list(victims) ? RC_BUDGET_RECLAIM_DESTROYED : RC_BUDGET_RECLAIM_NONE;
}
static void arena_register_reclaimer(void *unused) {
    (void)unused;
    uint32_t domains = ((1u << RC_ADMISSION_MAX_DOMAINS) - 1) & ~(1u << RC_BUDGET_STAGING);
    if (resource_core_budget_register_reclaimer(RC_BUDGET_SNAPSHOT, domains, arena_reclaim, NULL) != RC_ADMISSION_OK)
        rt_fatal("vk_usnap: registering snapshot reclamation failed");
}

static int arena_host_materialize(Arena *a) {
    uint8_t *cpu = malloc((size_t)a->size);
    if (!cpu) {
        arena_cancel_host_reservation(a);
        return 0;
    }
    // Touch each page while its RAM allowance is still reserved. A refresh between preflight and capture
    // could otherwise observe an untouched malloc and clear the unobserved charge for its working set.
    volatile uint8_t *pages = cpu;
    for (uint64_t off = 0; off < a->size; off += 4096) pages[off] = 0;
    pages[a->size - 1] = 0;
    RcAdmissionVector actual = arena_host_cost(a->size);
    if (!rc_admission_accounted(resource_core_budget_materialize(&a->host_budget, &actual)))
        rt_fatal("vk_usnap: CPU snapshot capacity settlement failed");
    a->cpu = cpu;
    return 1;
}
static VkResult arena_admission_failure(RcAdmissionStatus status) {
    if (status == RC_ADMISSION_REFUSED) return VK_NOT_READY;
    // The pressure service only resolves byte deficits. A full owner table cannot wait on a zero-byte request.
    if (status == RC_ADMISSION_NO_RECORDS) return VK_ERROR_TOO_MANY_OBJECTS;
    if (status == RC_ADMISSION_UNSUPPORTED) return VK_ERROR_FEATURE_NOT_PRESENT;
    return VK_ERROR_INITIALIZATION_FAILED;
}
static int arena_gpu_growth_blocked(const RcAdmissionVector *peak, uint64_t shadow_bytes) {
    RcBudgetSnapshot budget;
    resource_core_budget_snapshot(&budget);
    if (shadow_bytes > budget.available.amount[RC_BUDGET_RAM] ||
        shadow_bytes > budget.available.amount[RC_BUDGET_COMMIT]) return 0;
    for (unsigned d = RC_BUDGET_GPU_FIRST; d < RC_ADMISSION_MAX_DOMAINS; d++)
        if ((budget.sample.known_mask & (1u << d)) && peak->amount[d] > budget.available.amount[d]) return 1;
    return 0;
}
static void arena_return(Arena *a, unsigned from);

static VkResult arena_take_reusable(uint64_t need, int host, Arena **out) {
    static PlatOnce reclaimer_once = PLAT_ONCE_INIT;
    plat_once(&reclaimer_once, arena_register_reclaimer, NULL);
    *out = NULL;
    if (!need || need > SIZE_MAX - ((1u << 20) - 1)) return VK_ERROR_OUT_OF_HOST_MEMORY;
    plat_mutex_lock(&free_lock);
    if (arenas_stopped) {
        plat_mutex_unlock(&free_lock);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    Arena **fit = &free_arenas, **without_shadow = NULL;
    for (; *fit; fit = &(*fit)->next) {
        Arena *candidate = *fit;
        if (candidate->size < need) continue;
        if (!host || candidate->cpu) break;
        if (!without_shadow || candidate->size < (*without_shadow)->size) without_shadow = fit;
    }
    if (!*fit && without_shadow) fit = without_shadow;
    Arena *a = *fit;
    if (a) {
        *fit = a->next;
        a->next = NULL;
        a->cpu_needed = host;
        a->state = ARENA_RESERVED;
    }
    plat_mutex_unlock(&free_lock);
    *out = a;
    return VK_SUCCESS;
}

static VkBufferCreateInfo arena_buffer_info(uint64_t need) {
    uint64_t size = need < ARENA_MIN ? ARENA_MIN : (need + (1u << 20) - 1) & ~(uint64_t)((1u << 20) - 1);
    // Transfer source lets DLAA copy out the camera block.
    return (VkBufferCreateInfo){.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
        .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
}

static VmaAllocationCreateInfo arena_allocation_info(void) {
    // Prefer device-local memory through the BAR; the GPU reads this on every draw.
    return (VmaAllocationCreateInfo){.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
}

static VkResult arena_fill_shadow(Arena *a, RcBudgetTicket *joint, RcAdmissionVector *refused_peak) {
    if (!a->cpu_needed || a->cpu) return VK_SUCCESS;
    RcAdmissionVector cost = arena_host_cost(a->size);
    *refused_peak = cost;
    RcAdmissionStatus admitted = joint
        ? resource_core_budget_split(joint, &cost, RC_BUDGET_SNAPSHOT, &a->host_budget)
        : resource_core_budget_reserve(RC_BUDGET_SNAPSHOT, 1, &cost, &a->host_budget);
    if (admitted != RC_ADMISSION_OK) return arena_admission_failure(admitted);
    return arena_host_materialize(a) ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}

static VkResult arena_create(const VkBufferCreateInfo *bi, VmaAllocationCreateInfo ai, int host,
                             RcBudgetTicket *joint, RcAdmissionVector *refused_peak, Arena **out) {
    Arena *a = calloc(1, sizeof *a);
    if (!a) return VK_ERROR_OUT_OF_HOST_MEMORY;
    a->size = bi->size;
    VmaAllocationInfo info;
    RcVmaRequest request = {.producer = RC_BUDGET_SNAPSHOT, .required = 1,
        .host_bytes = host ? a->size : 0, .host_ticket = host ? &a->host_budget : NULL,
        .refused_peak = refused_peak, .peak_ticket = joint};
    RcAdmissionStatus admitted;
    VmaAllocator allocator = vk_ctx()->vma;
    VkResult result = resource_core_vma_create_buffer(&request, allocator, bi, &ai, &a->buf, &a->alloc, &info, &admitted);
    if (!joint && result == VK_NOT_READY && admitted == RC_ADMISSION_REFUSED &&
        arena_gpu_growth_blocked(refused_peak, request.host_bytes)) {
        // Standalone admission can retry with a dedicated host-preferred placement.
        RcAdmissionVector primary_peak = *refused_peak;
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        ai.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        result = resource_core_vma_create_buffer(&request, allocator, bi, &ai, &a->buf, &a->alloc, &info, &admitted);
        if (result == VK_ERROR_FEATURE_NOT_PRESENT) {
            *refused_peak = primary_peak;
            result = VK_NOT_READY;
            admitted = RC_ADMISSION_REFUSED;
        }
    }
    if (result != VK_SUCCESS) {
        free(a);
        return result == VK_NOT_READY ? arena_admission_failure(admitted) : result;
    }
    a->map = info.pMappedData;
    if (!a->map || (host && !arena_host_materialize(a))) {
        result = a->map ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_ERROR_MEMORY_MAP_FAILED;
        arena_retire(a);
        arena_destroy(a);
        return result;
    }
    if (resource_core_vma_allocation_cost(a->alloc, &a->native_cost) != RC_ADMISSION_OK)
        rt_fatal("vk_usnap: native snapshot lost its capacity owner");
    a->cpu_needed = host;
    a->state = ARENA_RESERVED;
    rt_log("vk_usnap: new arena of %.1f MiB", a->size / 1048576.0);
    *out = a;
    return VK_SUCCESS;
}

static Arena *arena_try_get(uint64_t need, VkResult *result, RcAdmissionVector *refused_peak) {
    *refused_peak = (RcAdmissionVector){{0}};
    int host = vk_dlaa_available();
    Arena *a;
    *result = arena_take_reusable(need, host, &a);
    if (*result != VK_SUCCESS) return NULL;
    if (a) {
        *result = arena_fill_shadow(a, NULL, refused_peak);
        if (*result == VK_SUCCESS) return a;
        arena_return(a, ARENA_RESERVED);
        return NULL;
    }
    VkBufferCreateInfo buffer = arena_buffer_info(need);
    *result = arena_create(&buffer, arena_allocation_info(), host, NULL, refused_peak, &a);
    return a;
}

typedef struct {
    VkBufferCreateInfo buffer;
    VmaAllocationCreateInfo placement;
    int host;
} QueuedArenaPlan;

static int peak_sum(RcAdmissionVector *result, const RcAdmissionVector *left, const RcAdmissionVector *right) {
    RcAdmissionVector sum;
    for (unsigned d = 0; d < RC_ADMISSION_MAX_DOMAINS; d++) {
        if (right->amount[d] > UINT64_MAX - left->amount[d]) return 0;
        sum.amount[d] = left->amount[d] + right->amount[d];
    }
    *result = sum;
    return 1;
}

static VkResult arena_queue_placement(QueuedArenaPlan *plan, VmaMemoryUsage usage, RcAdmissionVector *peak) {
    VmaAllocationCreateInfo preferred = arena_allocation_info();
    preferred.usage = usage;
    preferred.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    RcVmaRequest request = {.producer = RC_BUDGET_SNAPSHOT, .required = 1};
    VkResult result = resource_core_vma_buffer_peak(&request, &plan->buffer, &preferred, &plan->placement, peak);
    if (result != VK_SUCCESS || !plan->host) return result;
    RcAdmissionVector shadow = arena_host_cost(plan->buffer.size);
    return peak_sum(peak, peak, &shadow) ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}

static VkResult arena_queue_plan(VkUsnapCapture *t, QueuedArenaPlan *plan, const RcAdmissionVector *scratch,
                                 const RcBudgetReadiness *before, RcAdmissionVector *peak) {
    if (!t || !t->nreg) return VK_SUCCESS;
    plan->host = vk_dlaa_available();
    VkResult result = arena_take_reusable(t->total, plan->host, &t->arena);
    if (result != VK_SUCCESS) return result;
    if (t->arena) {
        if (!plan->host || t->arena->cpu) return VK_SUCCESS;
        RcAdmissionVector shadow = arena_host_cost(t->arena->size);
        return peak_sum(peak, scratch, &shadow) ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    plan->buffer = arena_buffer_info(t->total);
    RcAdmissionVector native_and_shadow;
    result = arena_queue_placement(plan, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, &native_and_shadow);
    if (result != VK_SUCCESS) return result;
    if (!peak_sum(peak, scratch, &native_and_shadow)) return VK_ERROR_OUT_OF_HOST_MEMORY;
    int gpu_blocked = 0;
    for (unsigned d = RC_BUDGET_GPU_FIRST; d < RC_ADMISSION_MAX_DOMAINS; d++)
        gpu_blocked |= (before->usable_mask & (1u << d)) && peak->amount[d] > before->available.amount[d];
    if (gpu_blocked && !resource_core_budget_peak_ready(peak, before)) {
        // Select at most one alternative before taking the joint grant. The chosen memory type stays pinned.
        QueuedArenaPlan alternate = *plan;
        RcAdmissionVector alt_peak;
        if (arena_queue_placement(&alternate, VMA_MEMORY_USAGE_AUTO_PREFER_HOST, &alt_peak) == VK_SUCCESS &&
            peak_sum(&alt_peak, scratch, &alt_peak) && resource_core_budget_peak_ready(&alt_peak, before)) {
            *plan = alternate;
            *peak = alt_peak;
        }
    }
    return VK_SUCCESS;
}

static VkResult arena_queue_materialize(VkUsnapCapture *t, const QueuedArenaPlan *plan, RcBudgetTicket *joint) {
    if (!t || !t->nreg) return VK_SUCCESS;
    RcAdmissionVector attempted;
    if (t->arena) return arena_fill_shadow(t->arena, joint, &attempted);
    return arena_create(&plan->buffer, plan->placement, plan->host, joint, &attempted, &t->arena);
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
    arena_return(a, ARENA_PENDING_COMPLETION);
}
static void arena_cancel(void *arg, int may_have_executed) {
    // vk_sync only disposes a possibly submitted callback after actual device-idle proof. Device loss retains
    // those callbacks instead; cancellation here must never be used as a substitute for GPU retirement.
    (void)may_have_executed;
    arena_return(arg, ARENA_PENDING_COMPLETION);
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

static void project_binding(VkUsnapBindingState *state, const p_bind_buf *binding) {
    // As in op_bind_ubo, a valid slot is replaced even when this operation unbinds it.
    if (binding->stage >= 0 && binding->stage < 8 && binding->index >= 0 && binding->index < 18)
        state->slots[binding->stage * 18 + binding->index] = *binding;
}

static int project_handle(VkUsnapBindingState *state, uint64_t handle) {
    uintptr_t base = (uintptr_t)handle;
    uint64_t bytes = nvn_submission_handle_bytes(handle);
    if (!base || (uint64_t)base != handle || (base & 7) || (bytes & 7) || bytes < 2 * sizeof(op_hdr) ||
        bytes > UINTPTR_MAX - base) return 0;
    const op_hdr *begin = nvn_op_first(handle);
    const uint8_t *commands = (const uint8_t *)begin;
    size_t last = (size_t)bytes - sizeof(op_hdr);
    const op_hdr *end = (const op_hdr *)(commands + last);
    if (begin->op != OP_BEGIN || begin->size != sizeof *begin || end->op != OP_END || end->size != sizeof *end)
        return 0;

    const size_t *offsets;
    size_t count;
    size_t bind_bytes = sizeof(op_hdr) + sizeof(p_bind_buf);
    if (nvn_record_uniform_offsets(handle, &offsets, &count)) {
        // Indexes contain every bind in command order, including a repeated value after an intervening bind.
        if ((count && !offsets) || count > (last - sizeof *begin) / bind_bytes) return 0;
        size_t after = sizeof *begin;
        for (size_t i = 0; i < count; i++) {
            size_t at = offsets[i];
            if ((at & 7) || at < after || at > last || bind_bytes > last - at) return 0;
            const op_hdr *h = (const op_hdr *)(commands + at);
            if (h->op != OP_BIND_UBO || h->size != bind_bytes) return 0;
            project_binding(state, nvn_op_payload(h));
            after = at + bind_bytes;
        }
        return 1;
    }

    // Only retained flat commands can be projected. The raw interpreter's external call/jump targets
    // have no owned extent here.
    for (size_t at = sizeof *begin; at < last;) {
        size_t remaining = last - at;
        if (remaining < sizeof(op_hdr)) return 0;
        const op_hdr *h = (const op_hdr *)(commands + at);
        if (h->size < sizeof *h || (h->size & 7) || h->size > remaining || h->op >= OP_COUNT_ ||
            h->op == OP_BEGIN || h->op == OP_END || h->op == OP_JUMP || h->op == OP_CALL) return 0;
        if (h->op == OP_BIND_UBO) {
            if (h->size != bind_bytes) return 0;
            project_binding(state, nvn_op_payload(h));
        }
        at += h->size;
    }
    return 1;
}

int vk_usnap_project(const uint64_t *handles, int n, VkUsnapBindingState *candidate) {
    if (!candidate || n < 0 || (n && !handles)) return 0;
    VkUsnapBindingState projected = *candidate;
    for (int i = 0; i < n; i++)
        if (!project_handle(&projected, handles[i])) return 0;
    *candidate = projected;
    return 1;
}

static int by_lo(const void *a, const void *b) {
    uint64_t x = ((const Rng *)a)->lo, y = ((const Rng *)b)->lo;
    return x < y ? -1 : x > y;
}
// Sorts the collected ranges by lo. A town frame binds about 10,000 uniform ranges and qsort took half a millisecond
// of the copy's 0.96 ms on the game thread, so they go through an LSD radix sort on (lo - lowest) / ALIGN, three
// passes of 11 bits; qsort is left for a span that does not fit in 33 bits (2 TiB).
#define RADIX_BITS 11
static void sort_col(void) {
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
    if (U.sort_cap < n) {
        free(U.sort_tmp);
        U.sort_cap = U.ccol;
        U.sort_tmp = malloc((size_t)U.sort_cap * sizeof *U.sort_tmp);
        if (!U.sort_tmp) rt_fatal("vk_usnap: out of memory");
    }
    Rng *src = U.col, *dst = U.sort_tmp;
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

static void summary(void) {
    if (U.subs + U.off_subs < 3600) return;
    double s = U.subs ? (double)U.subs : 1.0;
    rt_log("vk_usnap: %llu submissions with a snapshot, %llu without; per submission %.0f ranges, %.1f KiB copied in "
           "%.3f ms, %.0f uniform bindings from the copy, %.1f ranges without qualified copies",
           (unsigned long long)U.subs, (unsigned long long)U.off_subs, U.regions / s, U.bytes / s / 1024.0,
           U.copy_ns / s / 1e6, U.hits / s, U.refused / s);
    U.subs = U.off_subs = U.regions = U.bytes = U.copy_ns = U.hits = U.refused = 0;
}

// copy_regions's work, sliced for the replay workers (vk_exec_par): regions of the game's memory into the arena, then
// the host copy into the device copy in COPY_SLICE pieces.
#define COPY_SLICE (64u << 10)
typedef struct { uint8_t *dst, *map; Reg *reg; uint64_t total; int canonical; } CopyJob;
static void copy_some(void *arg, int lo, int hi) {
    const CopyJob *j = arg;
    for (int i = lo; i < hi; i++) {
        Reg *r = &j->reg[i];
        uint64_t size = r->hi - r->lo;
        uint64_t padded = (size + ALIGN - 1) & ~(uint64_t)(ALIGN - 1);
        uint8_t *dst = j->dst + r->off;
        int held = j->canonical &&
            vk_mem_canonical_source_qualify_expected(r->mapping, r->import) == RC_REGISTRY_OK &&
            mem_backing_read_hold(r->mapping);
        if (held) {
            memcpy(dst, (const void *)(uintptr_t)r->lo, size);
            mem_read_release();
            memset(dst + size, 0, padded - size);
        } else {
            r->unavailable = 1;
            memset(dst, 0, padded);
        }
    }
}

static void copy_down(void *arg, int lo, int hi) {
    const CopyJob *j = arg;
    uint64_t a = (uint64_t)lo * COPY_SLICE, b = (uint64_t)hi * COPY_SLICE;
    if (b > j->total) b = j->total;
    memcpy(j->map + a, j->dst + a, b - a);
}

// Synchronous replay can split the copy over its workers. Each source stays mapped during memcpy.
static void copy_regions(VkUsnapCapture *t, int par) {
    Arena *a = t->arena;
    if (t->state != ARENA_RESERVED || a->state != ARENA_RESERVED)
        rt_fatal("vk_usnap: copying an arena still owned by another consumer");
    t->state = a->state = ARENA_CAPTURING;
    uint64_t start = kern_now_ns();
    uint8_t *dst = a->map;
    if (a->cpu_needed) {
        if (!a->cpu) rt_fatal("vk_usnap: CPU snapshot was not admitted before capture");
        dst = a->cpu;
        t->owners = motion_owner_acquire();
    }
    producer_begin(&t->producer, t->reg, t->nreg); // before any copy worker reads bytes, with no mapping hold
    CopyJob j = {dst, a->map, t->reg, t->total, !!t->producer.read.id};
    if (par) vk_exec_par(copy_some, &j, t->nreg, 48);
    else copy_some(&j, 0, t->nreg);
    if (dst != a->map) {
        int slices = (int)((t->total + COPY_SLICE - 1) / COPY_SLICE);
        if (par) vk_exec_par(copy_down, &j, slices, 2);
        else copy_down(&j, 0, slices);
    }
    VkResult result = vmaFlushAllocation(vk_ctx()->vma, a->alloc, 0, t->total);
    if (result != VK_SUCCESS) {
        vk_device_lost_check(result, "flushing a uniform snapshot");
        rt_fatal("vk_usnap: failed to flush a uniform snapshot (%d)", (int)result);
    }
    a->cpu_current = dst == a->cpu;
    t->ns += kern_now_ns() - start;
}

static int snapshot_enabled(void) {
    int mode = __atomic_load_n(&U.mode, __ATOMIC_RELAXED);
    if (!mode) {
        int configured = rt_knob("UBO_SNAPSHOT", "1") + 1;
        if (__atomic_compare_exchange_n(&U.mode, &mode, configured, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            mode = configured;
    }
    return RT_KNOB_ON(mode - 1);
}

// Async replay also carries an explicit disabled choice so a later A/B phase cannot change it.
static VkUsnapCapture *capture_inventory(const VkUsnapInputs *inputs, int retain_disabled) {
    if (inputs->nhandles <= 0) {
        size_t i = 0;
        while (i < inputs->ninherited && (!inputs->inherited[i].addr || !inputs->inherited[i].size))
            i++;
        if (i == inputs->ninherited) return NULL;
    }
    int enabled = snapshot_enabled();
    if (!enabled && !retain_disabled) return NULL;
    uint64_t start = kern_now_ns();
    VkUsnapCapture *t = calloc(1, sizeof *t);
    if (!t) rt_fatal("vk_usnap: out of memory");
    t->id = __atomic_add_fetch(&next_capture_id, 1, __ATOMIC_RELAXED);
    if (!t->id) rt_fatal("vk_usnap: capture identity exhausted");
    t->state = ARENA_RESERVED;
    t->enabled = enabled;
    if (!enabled) return t;
    int creg = 0;
    RP_CALL(RP_USNAP_GATHER_LOCK, plat_mutex_lock(&gather_lock));
    {
        RP_SCOPE(rp_gather, RP_USNAP_GATHER);
        U.ncol = 0;
        for (size_t i = 0; i < inputs->ninherited; i++)
            collect_binding(&inputs->inherited[i]);
        for (int i = 0; i < inputs->nhandles; i++)
            if (inputs->handles[i]) collect(nvn_op_first(inputs->handles[i]), 0);
        RP_VALUE(RPK_REGIONS_IN, U.ncol);
    }
    RP_CALL(RP_USNAP_SORT, sort_col());
    RP_SCOPE(rp_validate, RP_USNAP_VALIDATE);
    for (int i = 0; i < U.ncol;) {
        uint64_t lo = U.col[i].lo, hi = U.col[i].hi;
        for (i++; i < U.ncol && U.col[i].lo <= hi; i++)
            if (U.col[i].hi > hi) hi = U.col[i].hi;
        uint64_t size = hi - lo;
        Reg region = {.lo = lo, .hi = hi, .off = t->total};
        if (!source_retain(&region)) {
            t->refused++;
            continue;
        }
        if (size > UINT64_MAX - (ALIGN - 1)) rt_fatal("vk_usnap: range alignment overflow");
        uint64_t padded = (size + ALIGN - 1) & ~(uint64_t)(ALIGN - 1);
        if (padded > SIZE_MAX - t->total) rt_fatal("vk_usnap: snapshot inventory exceeds addressable capacity");
        if (t->nreg == creg) t->reg = grow(t->reg, &creg, sizeof *t->reg);
        t->reg[t->nreg++] = region;
        t->total += padded;
    }
    plat_mutex_unlock(&gather_lock);
    RP_VALUE(RPK_REGIONS_KEPT, t->nreg);
    RP_VALUE(RPK_BYTES, t->total);
    RP_VALUE(RPK_REFUSED, t->refused);
    t->ns = kern_now_ns() - start;
    return t;
}

static void capture_dispose(VkUsnapCapture *t) {
    if (!t) return;
    producer_end(&t->producer);
    if (t->arena) arena_return(t->arena, t->state);
    motion_owner_release(t->owners);
    if (t->reg) regions_release(t->reg, t->nreg);
    free(t);
}

static void capture_queue(VkUsnapCapture *t) {
    if (!t) return;
    if (t->arena) {
        RP_CALL(RP_USNAP_COPY, copy_regions(t, 0));
        t->arena->state = ARENA_QUEUED;
    }
    t->state = ARENA_QUEUED;
}

void vk_usnap_queue_bundle_cancel(VkReplayCaptureBundle *bundle) {
    VkReplayCaptureBundle owned = *bundle;
    *bundle = (VkReplayCaptureBundle){0};
    vk_usnap_cancel(owned.snapshot);
    if (owned.scratch) vk_exec_draw_update_credit_cancel(owned.scratch);
}

VkResult vk_usnap_queue_bundle(const VkUsnapInputs *inputs, uint64_t max_update_bytes,
                              VkReplayCaptureBundle *out, VkReplayCaptureWait *wait) {
    if (out->snapshot || out->scratch) rt_fatal("vk_usnap: queue bundle already owns captures");
    *wait = (VkReplayCaptureWait){0};
    if (vk_device_is_lost()) return VK_ERROR_DEVICE_LOST;
    if (vk_sync_stopping()) return VK_ERROR_INITIALIZATION_FAILED;
    resource_core_budget_readiness(1, &wait->before);

    VkReplayCaptureBundle owned = {0};
    QueuedArenaPlan plan = {0};
    RcAdmissionVector scratch_peak = {{0}};
    RcBudgetTicket joint = {0};
    VkResult result = VK_SUCCESS;
    if (max_update_bytes) {
        result = vk_exec_draw_update_credit_plan(max_update_bytes, &owned.scratch, &scratch_peak, &wait->drain_older);
        wait->peak = scratch_peak;
        if (result == VK_SUCCESS && wait->drain_older) result = VK_NOT_READY;
    }
    if (result == VK_SUCCESS) {
        owned.snapshot = capture_inventory(inputs, 1);
        if (max_update_bytes) {
            result = arena_queue_plan(owned.snapshot, &plan, &scratch_peak, &wait->before, &wait->peak);
        } else if (owned.snapshot && owned.snapshot->nreg) {
            // A standalone request can take compatible existing VMA backing.
            owned.snapshot->arena = arena_try_get(owned.snapshot->total, &result, &wait->peak);
        }
    }
    if (result == VK_SUCCESS && max_update_bytes) {
        int needs_growth = 0;
        for (unsigned d = 0; d < RC_ADMISSION_MAX_DOMAINS; d++) needs_growth |= wait->peak.amount[d] != 0;
        if (needs_growth) {
            RcAdmissionStatus admitted = resource_core_budget_reserve(RC_BUDGET_SNAPSHOT, 1, &wait->peak, &joint);
            if (admitted != RC_ADMISSION_OK) result = arena_admission_failure(admitted);
        }
        if (result == VK_SUCCESS && owned.scratch) result = vk_exec_draw_update_credit_materialize(owned.scratch, &joint);
        if (result == VK_SUCCESS) result = arena_queue_materialize(owned.snapshot, &plan, &joint);
    }
    if (joint.token.ledger && resource_core_budget_cancel(&joint) != RC_ADMISSION_OK)
        rt_fatal("vk_usnap: queue bundle lost its joint capacity reservation");
    if (result == VK_SUCCESS && vk_device_is_lost()) result = VK_ERROR_DEVICE_LOST;
    if (result == VK_SUCCESS && vk_sync_stopping()) result = VK_ERROR_INITIALIZATION_FAILED;
    if (result == VK_SUCCESS) {
        capture_queue(owned.snapshot);
        *out = owned;
    } else vk_usnap_queue_bundle_cancel(&owned);
    return result;
}

VkUsnapCapture *vk_usnap_take(const VkUsnapInputs *inputs) {
    int retried_clear = 0;
    for (;;) {
        if (vk_sync_stopping() || vk_device_is_lost()) return NULL;
        VkUsnapCapture *t = capture_inventory(inputs, 1);
        if (!t) return NULL;
        VkResult result = VK_SUCCESS;
        RcAdmissionVector peak = {{0}};
        if (t->nreg) t->arena = RP_CALL(RP_USNAP_ARENA, arena_try_get(t->total, &result, &peak));
        if (result == VK_SUCCESS) {
            capture_queue(t);
            return t;
        }
        // Rebuild the inventory after the capacity wait because the guest mapping is not pinned across it.
        capture_dispose(t);
        if (result != VK_NOT_READY)
            rt_fatal("vk_usnap: required snapshot allocation failed (%d)", (int)result);
        vk_queue_lock();
        vk_queue_unlock();
        RcBudgetProgress progress;
        resource_core_budget_service(1, &peak, &progress);
        if (!progress.blocked_mask && !retried_clear) retried_clear = 1;
        else {
            resource_core_budget_wait_since(progress.event, 16);
            retried_clear = 0;
        }
    }
}

// Runs before recording, while the submission inventory is serialized. The submission owner handles
// pressure waits outside its lock and retries preflight against the current inventory.
VkResult vk_usnap_preflight(const VkUsnapInputs *inputs, VkUsnapCapture **capture, RcAdmissionVector *refused_peak) {
    *refused_peak = (RcAdmissionVector){{0}};
    if (*capture) {
        if ((*capture)->state != ARENA_QUEUED && (*capture)->state != ARENA_RESERVED)
            rt_fatal("vk_usnap: preflight received a capture already being consumed");
        return VK_SUCCESS;
    }
    VkUsnapCapture *t = capture_inventory(inputs, 0);
    if (!t) return VK_SUCCESS;
    VkResult result = VK_SUCCESS;
    if (t->nreg) t->arena = RP_CALL(RP_USNAP_ARENA, arena_try_get(t->total, &result, refused_peak));
    if (result == VK_SUCCESS) *capture = t;
    else capture_dispose(t);
    return result;
}

void vk_usnap_cancel(VkUsnapCapture *capture) {
    if (capture && capture->state != ARENA_RESERVED && capture->state != ARENA_QUEUED)
        rt_fatal("vk_usnap: canceling a capture already being consumed");
    capture_dispose(capture);
}

void vk_usnap_begin(VkUsnapCapture **capture, int n, uint64_t fence) {
    RP_SCOPE(rp_snapshot, RP_USNAP_BEGIN);
    RP_VALUE(RPK_HANDLES, n);
    (void)n;
    VkUsnapCapture *t = *capture;
    *capture = NULL;
    if (U.arena || U.on || U.owners || U.reg || U.producer.read.id)
        rt_fatal("vk_usnap: previous recording still owns its capture");
    U.fence = fence;
    U.gen++;
    U.capture = 0;
    U.nreg = 0;
    summary();

    int queued = t && t->state == ARENA_QUEUED;
    if (t && !queued && t->state != ARENA_RESERVED)
        rt_fatal("vk_usnap: replay received a capture already being consumed");
    if (t && t->arena && !queued)
        RP_CALL(RP_USNAP_COPY, copy_regions(t, 1)); // after the synchronous event cutoff
    if (!t || !t->arena) {
        U.off_subs += !t || !t->enabled;
        RP_VALUE(RPK_OUTCOME, t && t->enabled ? RPO_NO_REGIONS : RPO_DISABLED);
        if (t) U.refused += t->refused;
        capture_dispose(t);
        return;
    }

    RP_SCOPE(rp_adopt, RP_USNAP_ADOPT);
    U.refused += t->refused;
    for (int i = 0; i < t->nreg; i++) {
        if (t->reg[i].unavailable) U.refused++;
    }
    U.nreg = t->nreg;
    if (U.nreg) {
        if (t->arena->state != t->state) rt_fatal("vk_usnap: invalid recording capture owner");
        U.arena = t->arena;
        U.arena->state = ARENA_RECORDING;
        t->arena = NULL;
        U.reg = t->reg;
        t->reg = NULL;
        U.producer = t->producer;
        t->producer = (ProducerObservation){0};
        U.owners = t->owners;
        t->owners = NULL;
        U.capture = t->id;
        U.on = 1;
        U.subs++;
        U.regions += (uint64_t)U.nreg;
        U.bytes += t->total;
        U.copy_ns += t->ns;
    }
    RP_END(rp_adopt);
    RP_VALUE(RPK_OUTCOME, !U.on ? RPO_NO_REGIONS : queued ? RPO_ADOPTED : RPO_FRESH_COPY);
    capture_dispose(t);
}

void vk_usnap_end(uint64_t fence) {
    if (U.fence != fence) rt_fatal("vk_usnap: recording fence changed before snapshot release");
    Arena *a = U.arena;
    U.arena = NULL;
    U.on = 0;
    U.capture = 0;
    U.gen++;
    producer_end(&U.producer);
    regions_release(U.reg, U.nreg);
    U.reg = NULL;
    U.nreg = 0;
    motion_owner_release(U.owners), U.owners = NULL;
    if (a) {
        if (a->state != ARENA_RECORDING) rt_fatal("vk_usnap: recording lost its arena");
        // Final completion covers every split part. The sync owner also handles cancellation of an abandoned tail.
        a->state = ARENA_PENDING_COMPLETION;
        vk_completion_add_owned(fence, arena_done, arena_cancel, a);
    }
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

static RcRegistryResult region_permission(const Reg *r, uint64_t addr, uint64_t size, RcRegistryPosition read) {
    if (!U.producer.read.id) return RC_REGISTRY_CAPACITY;
    if (!rc_registry_position_valid(read) ||
        vk_mem_canonical_source_qualify_expected(r->mapping, r->import) != RC_REGISTRY_OK)
        return RC_REGISTRY_INVALID;
    uint32_t count;
    const RcInterval *map = mem_backing_intervals(r->mapping, &count);
    RcSourceRange local[8];
    RcSourceRange *ranges = local;
    uint32_t n = 0, first = 0;
    uint64_t end = addr + size;
    while (first < count && map[first].address + map[first].range.size <= addr) first++;
    for (uint32_t i = first; i < count && map[i].address < end; i++) n++;
    if (!n || (uint64_t)n * sizeof *ranges > SIZE_MAX) return RC_REGISTRY_INVALID;
    if (n > sizeof local / sizeof local[0]) {
        ranges = malloc((size_t)n * sizeof *ranges);
        if (!ranges) return RC_REGISTRY_CAPACITY;
    }
    uint64_t covered = addr;
    for (uint32_t i = 0; i < n; i++) {
        const RcInterval *m = &map[first + i];
        uint64_t lo = m->address > addr ? m->address : addr;
        uint64_t hi = m->address + m->range.size;
        if (hi > end) hi = end;
        if (lo != covered || hi <= lo) break;
        ranges[i] = (RcSourceRange){m->range.backing, m->range.offset + (lo - m->address), hi - lo};
        covered = hi;
    }
    RcRegistryResult result = covered == end ?
        rc_registry_gpu_capture_read_at(rc_registry_runtime(), U.producer.read, ranges, n, read) : RC_REGISTRY_INVALID;
    if (ranges != local) free(ranges);
    if ((result == RC_REGISTRY_OK || result == RC_REGISTRY_STALE) &&
        !mem_backing_current_range(r->mapping, addr, size)) result = RC_REGISTRY_INVALID;
    return result;
}

int vk_usnap_find_lease_at(uint64_t addr, uint64_t n, uint64_t align, RcRegistryPosition read,
                          VkDescriptorBufferInfo *out, VkUsnapLease *lease) {
    if (lease) *lease = (VkUsnapLease){0};
    if (!U.on || !n || !align || n > UINT64_MAX - addr) return 0;
    // Consecutive bindings mostly name the region the last one did: that one is tried before the binary search. The
    // regions are sorted and disjoint, so the region that holds addr is the one first_above finds.
    static _Thread_local int hint;   // per thread: the replay workers look up at once
    int i = hint;
    if (i >= U.nreg || addr < U.reg[i].lo || addr >= U.reg[i].hi) i = first_above(addr);
    if (i >= U.nreg) return 0;
    const Reg *r = &U.reg[i];
    if (r->unavailable || addr < r->lo || addr + n > r->hi) return 0;
    uint64_t off = r->off + (addr - r->lo);
    if (off % align || region_permission(r, addr, n, read) != RC_REGISTRY_OK) return 0;
    *out = (VkDescriptorBufferInfo){U.arena->buf, off, n};
    if (lease) *lease = (VkUsnapLease){U.capture, addr, n, align, (uint32_t)i, 0};
    __atomic_add_fetch(&U.hits, 1, __ATOMIC_RELAXED);
    hint = i;
    return 1;
}

int vk_usnap_find_lease(uint64_t addr, uint64_t n, uint64_t align, VkDescriptorBufferInfo *out, VkUsnapLease *lease) {
    return vk_usnap_find_lease_at(addr, n, align, vk_exec_resource_position(), out, lease);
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

int vk_usnap_lease_valid_at(const VkUsnapLease *lease, RcRegistryPosition read) {
    const Reg *r = lease_region(lease);
    return r && !r->unavailable && region_permission(r, lease->addr, lease->size, read) == RC_REGISTRY_OK;
}

int vk_usnap_lease_valid(const VkUsnapLease *lease) {
    return vk_usnap_lease_valid_at(lease, vk_exec_resource_position());
}
uint64_t vk_usnap_capture(void) { return U.on ? U.capture : 0; }

// Keep the descriptor-proof API while prepared consumers move to ordered per-lease checks.
void vk_usnap_proof_begin(VkUsnapProof *p) { p->sealed = p->building = 0; }
int vk_usnap_proof_add(VkUsnapProof *p, const VkUsnapLease *lease) { (void)p; (void)lease; return 0; }
int vk_usnap_proof_end_into(VkUsnapProof *p, VkUsnapProof *dst) { (void)p; dst->sealed = 0; return 0; }
int vk_usnap_proof_end(VkUsnapProof *p) { return vk_usnap_proof_end_into(p, p); }
int vk_usnap_proof_valid(VkUsnapProof *p) { (void)p; return 0; }
int vk_usnap_proof_inherit(VkUsnapProof *p, const VkUsnapProof *prior) { (void)p; (void)prior; return 0; }

void vk_usnap_drop(uint64_t addr, uint64_t n) {
    // Existing descriptor memo users use this generation as a hint. The actual source
    // decision now comes exclusively from the ordered registry and captured mapping.
    if (U.on && n && n <= UINT64_MAX - addr) __atomic_add_fetch(&U.gen, 1, __ATOMIC_RELAXED);
}
uint64_t vk_usnap_gen(void) { return __atomic_load_n(&U.gen, __ATOMIC_RELAXED); }

static int cpu_written(uint64_t addr, uint64_t n) {   // the same test vk_usnap_begin keeps regions by
    VkMemSpan sp;
    return cpu_pool_span(addr, n, &sp);
}

typedef struct {
    ProducerObservation producer;
    Reg source;
    RcRegistryPosition read;
} FreshRead;

static int fresh_current(const FreshRead *source) {
    const ProducerObservation *p = &source->producer;
    return p->read.id && vk_mem_canonical_source_qualify_expected(source->source.mapping, source->source.import) ==
            RC_REGISTRY_OK &&
        rc_registry_gpu_capture_read_at(rc_registry_runtime(), p->read, p->coverage, p->count, source->read) ==
            RC_REGISTRY_OK && mem_backing_current(source->source.mapping);
}

static void fresh_release(FreshRead *source) {
    producer_end(&source->producer);
    source_release(&source->source);
}

static int fresh_begin(uint64_t addr, uint64_t n, FreshRead *source) {
    source->read = vk_exec_resource_position();
    if (!n || n > UINT64_MAX - addr || !rc_registry_position_valid(source->read)) return 0;
    uint64_t end = addr + n;
    source->source = (Reg){.lo = addr, .hi = end};
    if (!source_retain(&source->source)) return 0;
    for (int i = first_above(addr); i < U.nreg && U.reg[i].lo < end; i++) {
        const Reg *r = &U.reg[i];
        uint64_t lo = addr > r->lo ? addr : r->lo, hi = end < r->hi ? end : r->hi;
        // A stale producer can have become CPU-visible. An ambiguous old proof or a
        // remapped original source cannot supply the captured input's identity.
        RcRegistryResult result = region_permission(r, lo, hi - lo, source->read);
        if (result != RC_REGISTRY_OK && result != RC_REGISTRY_STALE) {
            fresh_release(source);
            return 0;
        }
    }
    producer_begin(&source->producer, &source->source, 1);
    if (fresh_current(source)) return 1;
    fresh_release(source);
    return 0;
}

int vk_usnap_read(uint64_t addr, uint64_t n, void *dst) {
    const uint8_t *snapshot = vk_usnap_bytes(addr, n);
    if (snapshot) { memcpy(dst, snapshot, n); return 1; }
    if (n > SIZE_MAX) return 0;
    FreshRead source = {0};
    if (!fresh_begin(addr, n, &source)) return 0;
    uint8_t local[256];
    void *tmp = n <= sizeof local ? local : malloc((size_t)n);
    int ok = tmp && mem_backing_read_hold(source.source.mapping);
    if (ok) {
        memcpy(tmp, (const void *)(uintptr_t)addr, n);
        mem_read_release();
        ok = fresh_current(&source);
    }
    if (ok) memcpy(dst, tmp, n);
    if (tmp != local) free(tmp);
    fresh_release(&source);
    return ok ? 2 : 0;
}

int vk_usnap_equal_tail(uint64_t addr, uint64_t size, uint64_t skip, const void *expected) {
    if (skip >= size || size > SIZE_MAX) return 0;
    const uint8_t *snapshot = vk_usnap_bytes(addr, size);
    if (snapshot) return !memcmp(snapshot + skip, (const uint8_t *)expected + skip, size - skip);
    FreshRead source = {0};
    if (!fresh_begin(addr, size, &source)) return 0;
    int equal = mem_backing_read_hold(source.source.mapping);
    if (equal) {
        equal = !memcmp((const void *)(uintptr_t)(addr + skip), (const uint8_t *)expected + skip, size - skip);
        mem_read_release();
        equal = equal && fresh_current(&source);
    }
    fresh_release(&source);
    return equal;
}

int vk_usnap_why(uint64_t addr, uint64_t n) {
    if (!U.on) return VK_USNAP_NO_SNAPSHOT;
    if (!n || n > UINT64_MAX - addr) return VK_USNAP_NOT_BOUND;
    int i = first_above(addr);
    if (i < U.nreg && addr >= U.reg[i].lo && addr + n <= U.reg[i].hi) {
        const Reg *r = &U.reg[i];
        RcRegistryResult result = region_permission(r, addr, n, vk_exec_resource_position());
        if (result == RC_REGISTRY_BLOCKED) return VK_USNAP_IN_FLIGHT;
        return result == RC_REGISTRY_OK && !r->unavailable ? VK_USNAP_FOUND : VK_USNAP_DROPPED;
    }
    return cpu_written(addr, n) ? VK_USNAP_NOT_BOUND : VK_USNAP_NOT_CPU;
}

// the host copy where there is one (DLSS), else the device copy
static uint8_t *host_copy(void) { return U.arena->cpu_current ? U.arena->cpu : U.arena->map; }

const uint8_t *vk_usnap_map(void) { return U.arena ? host_copy() : NULL; }

const uint8_t *vk_usnap_bytes(uint64_t addr, uint64_t n) {
    VkDescriptorBufferInfo bi;
    return vk_usnap_find(addr, n, 1, &bi) ? host_copy() + bi.offset : NULL;
}

// The caller drains or cancels submission owners before closing the arena pool.
void vk_usnap_shutdown(void) {
    if (U.arena || U.on || U.owners || U.reg || U.producer.read.id)
        rt_fatal("vk_usnap: shutdown while replay still owns a capture");
    motion_owner_shutdown();
    arena_shutdown();
    free(U.col);
    U.col = NULL;
    U.ncol = U.ccol = 0;
    free(U.sort_tmp);
    U.sort_tmp = NULL;
    U.sort_cap = 0;
}

// NX2NAVI_TRACE=perf "mem: sizes" (perf.c): reusable uniform snapshot arenas.
void vk_usnap_sizes(PerfSizes *s) {
    uint64_t n = 0, b = 0;
    plat_mutex_lock(&free_lock);
    for (const Arena *a = free_arenas; a; a = a->next) n++, b += a->size;
    plat_mutex_unlock(&free_lock);
    perf_size(s, "free uniform snapshot arenas", n, 0, b);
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
    // Ownership is immutable within a capture. Readability is checked separately at the draw's position.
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
