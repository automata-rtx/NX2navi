// Snapshot lookup and prepared-binding leases against an independent interval oracle. The actual snapshot code runs
// with host allocations in place of Vulkan arenas, so capture, drop ordering and asynchronous adoption need no GPU.
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <stdarg.h>
#include "../runtime/vk_usnap.c"

static uint64_t epoch = 1, completed, ticks;
static VkCtx ctx;
static uint8_t *guest;
static size_t guest_size;
static int indexed, preparation = 1;
static RcAdmission budget;
static RcAdmissionRecord budget_records[32];
static unsigned allocations, destructions, host_reservations, host_materializations, flushes;
static uint64_t handed;
static int omit_device_mapping, first_range_unmapped, snapshot_mode = 1;
static int reject_first_hold, ab_phase;
static unsigned read_holds, failed_holds;
static RcBudgetReclaimFn snapshot_reclaimer;
static int model_gpu_peak;
static uint32_t known_heaps;
static unsigned alternate_creates;
static RcAdmissionStatus primary_admission, alternate_admission;
struct VkDrawScratchCredit {
    RcAdmissionVector cost;
    RcBudgetTicket ticket;
};
static unsigned scratch_materializations, scratch_ready;
static int joint_testing, expect_scratch_ready, drain_older;
static VmaAllocation joint_native;
static RcBudgetTicket joint_native_ticket;
static RcAdmissionVector joint_native_cost;
typedef struct {
    uint64_t fence;
    void (*done)(void *);
    void (*cancel)(void *, int);
    void *arg;
} SnapshotCallback;
static SnapshotCallback callbacks[16];
static unsigned ncallbacks;
volatile int32_t vk_lost;
enum { PRESSURE_STOP = 1, PRESSURE_RETRY };
static int stopping, pressure_action;
static unsigned queue_flushes, pressure_calls;
int vk_sync_stopping(void) { return stopping; }
void vk_queue_lock(void) { queue_flushes++; }
void vk_queue_unlock(void) {}
RcAdmissionStatus resource_core_budget_register_reclaimer(RcBudgetProducer p, uint32_t domains,
                                                         RcBudgetReclaimFn fn, void *context) {
    assert(p == RC_BUDGET_SNAPSHOT && domains && fn && !context && !snapshot_reclaimer);
    snapshot_reclaimer = fn;
    return RC_ADMISSION_OK;
}
void resource_core_budget_progress(void) {}
void resource_core_budget_snapshot(RcBudgetSnapshot *out) {
    *out = (RcBudgetSnapshot){0};
    out->sample.known_mask = known_heaps;
    for (unsigned d = RC_BUDGET_RAM; d <= RC_BUDGET_COMMIT; d++) {
        uint64_t held = budget.reserved.amount[d] + budget.retained.amount[d] + budget.pending.amount[d];
        uint64_t limit = budget.domain[d].limit;
        out->available.amount[d] = limit > held ? limit - held : 0;
    }
}
void resource_core_budget_readiness(int required, RcBudgetReadiness *out) {
    assert(required);
    RcBudgetSnapshot snapshot;
    resource_core_budget_snapshot(&snapshot);
    *out = (RcBudgetReadiness){.available = snapshot.available, .usable_mask = (1u << budget.domain_count) - 1,
                              .records_available = budget.free_head != UINT32_MAX};
}
void resource_core_budget_service(int required, const RcAdmissionVector *peak, RcBudgetProgress *out) {
    assert(required && pressure_action && peak->amount[RC_BUDGET_RAM]);
    pressure_calls++;
    *out = (RcBudgetProgress){.event = 1, .blocked_mask = 1};
    if (pressure_action == PRESSURE_STOP) {
        stopping = 1;
    } else {
        budget.domain[RC_BUDGET_RAM].limit = UINT64_MAX;
        first_range_unmapped = 1;
        memset(guest, 0x72, guest_size);
        out->blocked_mask = 0;
        out->reclaim = RC_BUDGET_RECLAIM_DESTROYED;
    }
}
void resource_core_budget_wait_since(uint64_t event, uint32_t ms) {
    assert(event == 1 && ms && pressure_action == PRESSURE_STOP && stopping);
}
RcAdmissionStatus resource_core_vma_allocation_cost(VmaAllocation allocation, RcAdmissionVector *out) {
    assert(allocation);
    *out = allocation == joint_native ? joint_native_cost : (RcAdmissionVector){{0}};
    return RC_ADMISSION_OK;
}
int resource_prep_mode(void) { return preparation; }
static size_t uniform_offsets[] = {8, 8 + 8 + sizeof(p_bind_buf)};
static struct {
    uint64_t handle, bytes;
    const size_t *offsets;
    size_t noffsets;
    unsigned ordered_reads;
} projection_record;
VkCtx *vk_ctx(void) { return &ctx; }
int vk_exec_shared(void) { return 1; }
uint64_t vk_exec_epoch(int write) { (void)write; return epoch; }
uint64_t vk_sync_fence_done(void) { return completed; }
uint64_t kern_now_ns(void) { return ++ticks; }
int rt_knob(const char *name, const char *def) { (void)name; (void)def; return snapshot_mode; }
int rt_ab(void) { return ab_phase; }
static int temporal, async_replay, owner_acquires;
static MotionOwnerSnapshot owner_snapshot;
int vk_dlaa_available(void) { return temporal; }
int gfx_replay_async(void) { return async_replay; }
MotionOwnerSnapshot *motion_owner_acquire(void) {
    owner_acquires++;
    owner_snapshot.refs++;
    return &owner_snapshot;
}
void motion_owner_release(MotionOwnerSnapshot *snapshot) {
    if (snapshot) {
        assert(snapshot == &owner_snapshot && snapshot->refs);
        snapshot->refs--;
    }
}
void motion_owner_shutdown(void) { assert(!owner_snapshot.refs); }
uint64_t vk_mvprev_step(int stage, int index, uint64_t size) { (void)stage; (void)index; (void)size; return 0; }
uint64_t vk_mem_gen(void) { return 1; }
int vk_mem_lookup(uint64_t addr, uint64_t n, VkMemSpan *out) {
    uint64_t lo = (uintptr_t)guest;
    if (addr < lo || addr - lo >= guest_size || n > guest_size - (addr - lo)) return 0;
    if (first_range_unmapped && addr - lo < 1024) return 0;
    *out = (VkMemSpan){.pool = (void *)guest, .avail = guest_size - (addr - lo), .cls = VK_MCLS_HOST_CACHED};
    return 1;
}
int vk_mem_resolve(uint64_t a, uint64_t n, VkMemSpan *out) { return vk_mem_lookup(a, n, out); }
int mem_read_hold(uint64_t addr, uint64_t n) {
    if (joint_testing) assert(scratch_ready == (unsigned)expect_scratch_ready && joint_native && free_arenas == NULL);
    VkMemSpan span;
    if (!vk_mem_lookup(addr, n, &span) || (reject_first_hold && addr == (uintptr_t)guest)) {
        failed_holds++;
        return 0;
    }
    read_holds++;
    return 1;
}
void mem_read_release(void) { assert(read_holds); read_holds--; }
void vk_device_lost_check(VkResult result, const char *where) {
    assert(result != VK_ERROR_DEVICE_LOST && where);
}
int nvn_record_plan(uint64_t h, NvnRecordPlan *out) {
    *out = (NvnRecordPlan){0};
    if (projection_record.handle && h == projection_record.handle && projection_record.offsets) {
        out->commands = (const uint8_t *)(uintptr_t)h;
        out->bytes = (size_t)projection_record.bytes;
        out->capture_offsets = projection_record.offsets;
        out->ncapture = 2; // The unique capture index has no entry for the repeated last binding.
        return 1;
    }
    if (!indexed) return 0;
    out->commands = (const uint8_t *)(uintptr_t)h;
    out->capture_offsets = uniform_offsets;
    out->ncapture = 2;
    return 1;
}
uint64_t nvn_submission_handle_bytes(uint64_t handle) {
    return handle == projection_record.handle ? projection_record.bytes : 0;
}
int nvn_record_uniform_offsets(uint64_t handle, const size_t **offsets, size_t *count) {
    if (handle != projection_record.handle || !projection_record.offsets) return 0;
    projection_record.ordered_reads++;
    *offsets = projection_record.offsets;
    *count = projection_record.noffsets;
    return 1;
}
void vk_exec_par(void (*fn)(void *, int, int), void *arg, int n, int slice) { (void)slice; fn(arg, 0, n); }
void vk_completion_add_owned(uint64_t fence, void (*fn)(void *), void (*cancel)(void *, int), void *arg) {
    assert(fence > completed && fn && cancel && ncallbacks < sizeof callbacks / sizeof callbacks[0]);
    callbacks[ncallbacks++] = (SnapshotCallback){fence, fn, cancel, arg};
}

static SnapshotCallback remove_callback(unsigned i) {
    assert(i < ncallbacks);
    SnapshotCallback callback = callbacks[i];
    --ncallbacks;
    memmove(callbacks + i, callbacks + i + 1, (ncallbacks - i) * sizeof *callbacks);
    return callback;
}

static void complete_snapshots(uint64_t fence) {
    assert(completed <= fence && fence <= handed);
    while (ncallbacks && callbacks[0].fence <= fence) {
        SnapshotCallback callback = remove_callback(0);
        callback.done(callback.arg);
    }
    completed = fence;
}

static void cancel_snapshot(unsigned i, int idle) {
    SnapshotCallback callback = remove_callback(i);
    assert(callback.fence > completed && (callback.fence > handed || idle));
    callback.cancel(callback.arg, callback.fence <= handed);
}

static void begin_snapshot(const uint64_t *handles, int n, uint64_t fence) {
    VkUsnapCapture *capture = NULL;
    RcAdmissionVector peak;
    const VkUsnapInputs inputs = {.handles = handles, .nhandles = n};
    assert(vk_usnap_preflight(&inputs, &capture, &peak) == VK_SUCCESS);
    vk_usnap_begin(&capture, n, fence);
    assert(!capture);
}

static void end_completed_snapshot(uint64_t fence) {
    vk_usnap_end(fence);
    handed = fence;
    complete_snapshots(fence);
}
RcAdmissionStatus resource_core_budget_reserve(RcBudgetProducer p,int required,const RcAdmissionVector *cost,RcBudgetTicket *t) {
    assert(required && !t->token.ledger); host_reservations++;
    RcAdmissionStatus s=rc_admission_reserve(&budget,p,cost,&t->token);if(s==RC_ADMISSION_OK)t->producer=p;return s;
}
RcAdmissionStatus resource_core_budget_split(RcBudgetTicket *parent, const RcAdmissionVector *portion,
                                             RcBudgetProducer owner, RcBudgetTicket *child) {
    assert(parent->token.ledger && !child->token.ledger);
    RcAdmissionStatus status = rc_admission_split(&budget, parent->token, parent->producer, portion, owner,
                                                   &child->token);
    if (status == RC_ADMISSION_OK) child->producer = owner;
    return status;
}
RcAdmissionStatus resource_core_budget_materialize(RcBudgetTicket *t,const RcAdmissionVector *cost) {
    host_materializations++;
    return rc_admission_materialize(&budget,t->token,t->producer,cost,&t->token);
}
RcAdmissionStatus resource_core_budget_cancel(RcBudgetTicket *t) {
    RcAdmissionStatus s=rc_admission_cancel(&budget,t->token,t->producer);if(s==RC_ADMISSION_OK)*t=(RcBudgetTicket){0};return s;
}
RcAdmissionStatus resource_core_budget_retire(RcBudgetTicket *t) {
    return rc_admission_retire(&budget,t->token,t->producer,&t->token);
}
RcAdmissionStatus resource_core_budget_destroyed(RcBudgetTicket *t) {
    RcAdmissionStatus s=rc_admission_destroyed(&budget,t->token,t->producer);if(s==RC_ADMISSION_OK)*t=(RcBudgetTicket){0};return s;
}
VkResult vk_exec_draw_update_credit_plan(uint64_t bytes, VkDrawScratchCredit **credit,
                                        RcAdmissionVector *peak, int *drain) {
    assert(joint_testing && !*credit && !scratch_ready);
    *peak = (RcAdmissionVector){0};
    *drain = drain_older;
    if (*drain) return VK_NOT_READY;
    if (!bytes) return VK_SUCCESS;
    *credit = calloc(1, sizeof **credit);
    assert(*credit);
    *peak = (*credit)->cost = arena_host_cost(bytes);
    return VK_SUCCESS;
}
VkResult vk_exec_draw_update_credit_materialize(VkDrawScratchCredit *credit, RcBudgetTicket *joint) {
    assert(joint_testing && credit && !scratch_ready && !read_holds);
    assert(resource_core_budget_split(joint, &credit->cost, RC_BUDGET_BUFFER, &credit->ticket) == RC_ADMISSION_OK);
    assert(resource_core_budget_materialize(&credit->ticket, &credit->cost) == RC_ADMISSION_OK);
    scratch_materializations++;
    scratch_ready++;
    memset(guest, 0x35, guest_size);
    return VK_SUCCESS;
}
void vk_exec_draw_update_credit_cancel(VkDrawScratchCredit *credit) {
    assert(joint_testing && credit);
    if (credit->ticket.token.ledger) {
        assert(scratch_ready == 1);
        assert(resource_core_budget_retire(&credit->ticket) == RC_ADMISSION_OK);
        assert(resource_core_budget_destroyed(&credit->ticket) == RC_ADMISSION_OK);
        scratch_ready--;
    }
    free(credit);
}
void plat_mutex_lock(PlatMutex *p) { (void)p; }
void plat_mutex_unlock(PlatMutex *p) { (void)p; }
void plat_once(PlatOnce *once, void (*fn)(void *), void *arg) {
    if (!once->state) {
        fn(arg);
        once->state = 2;
    }
}
void plat_cond_wait(PlatCond *cv, PlatMutex *lock) { (void)cv; (void)lock; assert(0); }
void plat_cond_broadcast(PlatCond *cv) { (void)cv; }
void rt_log(const char *fmt, ...) { (void)fmt; }
_Noreturn void rt_fatal(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    abort();
}
void perf_size(PerfSizes *s, const char *name, uint64_t count, uint64_t limit, uint64_t bytes) {
    (void)s; (void)name; (void)count; (void)limit; (void)bytes;
}
VKAPI_ATTR VkResult VKAPI_CALL vmaCreateBuffer(VmaAllocator a, const VkBufferCreateInfo *bi,
        const VmaAllocationCreateInfo *ai, VkBuffer *b, VmaAllocation *allocation, VmaAllocationInfo *info) {
    (void)a; (void)ai;
    void *data = malloc((size_t)bi->size);
    assert(data);
    allocations++;
    *b = (VkBuffer)data, *allocation = (VmaAllocation)data;
    memset(info, 0, sizeof *info);
    info->pMappedData = omit_device_mapping ? NULL : data;
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL vmaDestroyBuffer(VmaAllocator a, VkBuffer b, VmaAllocation allocation) {
    (void)a; (void)b; destructions++; free(allocation);
}
VkResult resource_core_vma_buffer_peak(const RcVmaRequest *request, const VkBufferCreateInfo *bi,
                                      const VmaAllocationCreateInfo *ai, VmaAllocationCreateInfo *placement,
                                      RcAdmissionVector *peak) {
    assert(joint_testing && request->producer == RC_BUDGET_SNAPSHOT && request->required && !request->host_bytes);
    assert(ai->flags & VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT);
    *placement = *ai;
    placement->memoryTypeBits = 1;
    *peak = arena_host_cost(bi->size);
    return VK_SUCCESS;
}
VkResult resource_core_vma_create_buffer(const RcVmaRequest *request,VmaAllocator allocator,
        const VkBufferCreateInfo *bi,const VmaAllocationCreateInfo *ai,VkBuffer *b,VmaAllocation *a,
        VmaAllocationInfo *info,RcAdmissionStatus *admission) {
    assert(request->producer == RC_BUDGET_SNAPSHOT && request->required);
    assert(ai->flags & VMA_ALLOCATION_CREATE_MAPPED_BIT);
    assert(ai->flags & VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
    int alternate = ai->usage == VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    if (alternate) {
        assert(model_gpu_peak && (ai->flags & VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT));
        alternate_creates++;
    } else {
        assert(ai->usage == VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE);
    }
    RcAdmissionVector host_cost = arena_host_cost(request->host_bytes);
    if (request->peak_ticket) {
        assert(joint_testing && !joint_native && ai->memoryTypeBits == 1 &&
               (ai->flags & VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT));
        assert(scratch_ready == (unsigned)expect_scratch_ready);
        joint_native_cost = arena_host_cost(bi->size);
        RcAdmissionVector cost;
        assert(peak_sum(&cost, &joint_native_cost, &host_cost));
        if (request->refused_peak) *request->refused_peak = cost;
        assert(resource_core_budget_split(request->peak_ticket, &cost, request->producer, &joint_native_ticket) ==
               RC_ADMISSION_OK);
        if (request->host_bytes)
            assert(resource_core_budget_split(&joint_native_ticket, &host_cost, request->producer, request->host_ticket) ==
                   RC_ADMISSION_OK);
        assert(vmaCreateBuffer(allocator, bi, ai, b, a, info) == VK_SUCCESS);
        joint_native = *a;
        assert(resource_core_budget_materialize(&joint_native_ticket, &joint_native_cost) == RC_ADMISSION_OK);
        if (admission) *admission = RC_ADMISSION_OK;
        return VK_SUCCESS;
    }
    RcAdmissionVector peak = host_cost;
    if (model_gpu_peak) peak.amount[RC_BUDGET_GPU_FIRST + (unsigned)alternate] = bi->size;
    if (request->refused_peak) *request->refused_peak = peak;
    RcAdmissionStatus status = alternate ? alternate_admission : primary_admission;
    if (status == RC_ADMISSION_OK && request->host_bytes)
        status = resource_core_budget_reserve(request->producer, request->required, &host_cost, request->host_ticket);
    if (admission) *admission = status;
    if (status == RC_ADMISSION_UNSUPPORTED) return VK_ERROR_FEATURE_NOT_PRESENT;
    if (status != RC_ADMISSION_OK) return VK_NOT_READY;
    return vmaCreateBuffer(allocator, bi, ai, b, a, info);
}
void resource_core_vma_destroy_buffer(VmaAllocator allocator,VkBuffer b,VmaAllocation a) {
    if (a == joint_native) {
        assert(joint_native);
        assert(resource_core_budget_retire(&joint_native_ticket) == RC_ADMISSION_OK);
        assert(resource_core_budget_destroyed(&joint_native_ticket) == RC_ADMISSION_OK);
        joint_native = NULL;
    }
    vmaDestroyBuffer(allocator,b,a);
}
VKAPI_ATTR VkResult VKAPI_CALL vmaFlushAllocation(VmaAllocator a, VmaAllocation allocation, VkDeviceSize off, VkDeviceSize n) {
    (void)a;
    assert(allocation && off == 0 && n);
    flushes++;
    return VK_SUCCESS;
}

static void check_host_placement(const VkUsnapInputs *inputs) {
    assert(temporal && !free_arenas);
    VkUsnapCapture *capture = NULL;
    RcAdmissionVector peak;
    unsigned before_alloc = allocations, before_alternate = alternate_creates;
    model_gpu_peak = 1;
    known_heaps = 3u << RC_BUDGET_GPU_FIRST;
    primary_admission = RC_ADMISSION_REFUSED;

    // A known device-heap deficit permits one independently admitted host-visible placement.
    assert(vk_usnap_preflight(inputs, &capture, &peak) == VK_SUCCESS);
    assert(capture && capture->arena->cpu && allocations == before_alloc + 1);
    assert(alternate_creates == before_alternate + 1);
    vk_usnap_cancel(capture);
    capture = NULL;
    assert(vk_usnap_reclaim_reusable() == 1);

    // If both placements are refused, the pressure request describes the alternate's footprint.
    alternate_admission = RC_ADMISSION_REFUSED;
    assert(vk_usnap_preflight(inputs, &capture, &peak) == VK_NOT_READY);
    assert(!capture && !peak.amount[RC_BUDGET_GPU_FIRST] && peak.amount[RC_BUDGET_GPU_FIRST + 1] == ARENA_MIN);
    assert(alternate_creates == before_alternate + 2 && allocations == before_alloc + 1);

    alternate_admission = RC_ADMISSION_UNSUPPORTED;
    assert(vk_usnap_preflight(inputs, &capture, &peak) == VK_NOT_READY);
    assert(!capture && peak.amount[RC_BUDGET_GPU_FIRST] == ARENA_MIN && !peak.amount[RC_BUDGET_GPU_FIRST + 1]);
    assert(alternate_creates == before_alternate + 3);

    known_heaps = 0;
    assert(vk_usnap_preflight(inputs, &capture, &peak) == VK_NOT_READY);
    known_heaps = 3u << RC_BUDGET_GPU_FIRST;
    budget.domain[RC_BUDGET_COMMIT].limit = 0;
    assert(vk_usnap_preflight(inputs, &capture, &peak) == VK_NOT_READY);
    budget.domain[RC_BUDGET_COMMIT].limit = UINT64_MAX;
    primary_admission = RC_ADMISSION_NO_RECORDS;
    assert(vk_usnap_preflight(inputs, &capture, &peak) == VK_ERROR_TOO_MANY_OBJECTS);
    assert(!capture && alternate_creates == before_alternate + 3 && allocations == before_alloc + 1);
    assert(!budget.reserved.amount[RC_BUDGET_RAM] && !budget.retained.amount[RC_BUDGET_RAM]);
    model_gpu_peak = 0;
    known_heaps = 0;
    primary_admission = alternate_admission = RC_ADMISSION_OK;
}

static void check_inherited_snapshot(void) {
    const op_hdr commands[] = {{OP_BEGIN, sizeof(op_hdr)}, {OP_END, sizeof(op_hdr)}};
    const uint64_t handle = (uintptr_t)commands;
    const uint64_t addr = (uintptr_t)guest + 4096;
    const p_bind_buf inherited = {.stage = 0, .index = 3, .addr = addr, .size = 256};
    const VkUsnapInputs sync = {.inherited = &inherited, .ninherited = 1};
    const VkUsnapInputs async = {.handles = &handle, .nhandles = 1, .inherited = &inherited, .ninherited = 1};
    const VkUsnapInputs control = {.handles = &handle, .nhandles = 1};
    VkUsnapCapture *capture = NULL;
    RcAdmissionVector peak;
    VkDescriptorBufferInfo buffer;
    VkUsnapLease lease;

    // A continuation can carry an inherited UBO with no incoming commands.
    uint64_t sync_fence = completed + 1;
    memset(guest + 4096, 0x81, 256);
    unsigned before_flush = flushes;
    assert(vk_usnap_preflight(&sync, &capture, &peak) == VK_SUCCESS && capture);
    assert(flushes == before_flush);
    memset(guest + 4096, 0x82, 256);
    vk_usnap_begin(&capture, 0, sync_fence);
    assert(!capture && flushes == before_flush + 1);
    assert(vk_usnap_find_lease(addr, 256, 256, &buffer, &lease) && vk_usnap_lease_valid(&lease));
    assert(vk_usnap_bytes(addr, 1)[0] == 0x82);
    end_completed_snapshot(sync_fence);
    assert(!vk_usnap_lease_valid(&lease));

    // The same empty command handle without inherited bindings carries no snapshot bytes.
    VkUsnapCapture *empty = vk_usnap_take(&control);
    assert(empty && !empty->arena && flushes == before_flush + 1);
    vk_usnap_cancel(empty);

    memset(guest + 4096, 0x83, 256);
    capture = vk_usnap_take(&async);
    memset(guest + 4096, 0x84, 256);
    VkUsnapCapture *canceled = vk_usnap_take(&async);
    assert(capture && canceled && capture->arena && canceled->arena != capture->arena);
    vk_usnap_cancel(canceled);
    assert(vk_usnap_reclaim_reusable() == 1);

    uint64_t async_fence = sync_fence + 1;
    memset(guest + 4096, 0x85, 256);
    vk_usnap_begin(&capture, 1, async_fence);
    assert(!capture && flushes == before_flush + 3 && !vk_usnap_lease_valid(&lease));
    assert(vk_usnap_find_lease(addr, 256, 256, &buffer, &lease) && vk_usnap_lease_valid(&lease));
    assert(vk_usnap_bytes(addr, 1)[0] == 0x83);
    end_completed_snapshot(async_fence);
    assert(!vk_usnap_lease_valid(&lease));
}

static void check_projected_snapshot(void) {
    typedef struct {
        op_hdr begin;
        struct {
            op_hdr header;
            p_bind_buf binding;
        } binds[3];
        op_hdr end;
    } Commands;
    const uint64_t addr_a = (uintptr_t)guest + 8192;
    const uint64_t addr_b = (uintptr_t)guest + 12288;
    const p_bind_buf a = {.stage = 0, .index = 3, .addr = addr_a, .size = 256};
    const p_bind_buf b = {.stage = 0, .index = 3, .addr = addr_b, .size = 256};
    Commands commands = {
        .begin = {OP_BEGIN, sizeof(op_hdr)},
        .binds = {
            {{OP_BIND_UBO, sizeof commands.binds[0]}, a},
            {{OP_BIND_UBO, sizeof commands.binds[1]}, b},
            {{OP_BIND_UBO, sizeof commands.binds[2]}, a},
        },
        .end = {OP_END, sizeof(op_hdr)},
    };
    const uint64_t handle = (uintptr_t)&commands;
    size_t offsets[] = {offsetof(Commands, binds[0]), offsetof(Commands, binds[1]), offsetof(Commands, binds[2])};
    projection_record = (typeof(projection_record)){
        .handle = handle, .bytes = sizeof commands, .offsets = offsets, .noffsets = 3,
    };
    VkUsnapBindingState candidate = {0};

    // The unique capture inventory contains A and B, while final state requires the last A.
    assert(vk_usnap_project(&handle, 1, &candidate));
    assert(projection_record.ordered_reads && candidate.slots[a.index].addr == addr_a);

    // The queued command contains no binding and imports only the projected last value.
    const op_hdr next[] = {{OP_BEGIN, sizeof(op_hdr)}, {OP_END, sizeof(op_hdr)}};
    const uint64_t next_handle = (uintptr_t)next;
    const VkUsnapInputs queued = {
        .handles = &next_handle, .nhandles = 1,
        .inherited = candidate.slots, .ninherited = sizeof candidate.slots / sizeof candidate.slots[0],
    };
    memset(guest + 8192, 0x91, 256);
    memset(guest + 12288, 0x92, 256);
    VkUsnapCapture *capture = vk_usnap_take(&queued);
    assert(capture);
    memset(guest + 8192, 0x93, 256);
    uint64_t fence = completed + 1;
    vk_usnap_begin(&capture, 1, fence);
    assert(!capture && vk_usnap_bytes(addr_a, 1)[0] == 0x91 && !vk_usnap_bytes(addr_b, 1));
    end_completed_snapshot(fence);

    // The bounded fallback produces the same ordered result and observes an explicit unbind.
    projection_record.offsets = NULL;
    candidate.slots[a.index] = b;
    assert(vk_usnap_project(&handle, 1, &candidate) && candidate.slots[a.index].addr == addr_a);
    commands.binds[2].binding.addr = 0;
    commands.binds[2].binding.size = 0;
    assert(vk_usnap_project(&handle, 1, &candidate));
    assert(!candidate.slots[a.index].addr && !candidate.slots[a.index].size);
    commands.binds[2].binding = a;

    // A later failure discards staged updates, including a valid preceding command stream.
    const uint64_t mixed[] = {handle, 1};
    candidate.slots[a.index] = b;
    assert(!vk_usnap_project(mixed, 2, &candidate) && candidate.slots[a.index].addr == addr_b);
    projection_record.bytes = sizeof commands - sizeof commands.end;
    assert(!vk_usnap_project(&handle, 1, &candidate) && candidate.slots[a.index].addr == addr_b);
    projection_record.bytes = sizeof commands;
    commands.binds[2].header.op = OP_COUNT_;
    assert(!vk_usnap_project(&handle, 1, &candidate) && candidate.slots[a.index].addr == addr_b);
    commands.binds[2].header.op = OP_BIND_UBO;
    commands.binds[2].header.size = sizeof(op_hdr);
    assert(!vk_usnap_project(&handle, 1, &candidate) && candidate.slots[a.index].addr == addr_b);
    commands.binds[2].header.size = sizeof commands.binds[2];

    projection_record.offsets = offsets;
    offsets[2] = offsets[1];
    assert(!vk_usnap_project(&handle, 1, &candidate) && candidate.slots[a.index].addr == addr_b);
    projection_record = (typeof(projection_record)){0};
}

static void check_queue_bundle(const VkUsnapInputs *inputs) {
    U.mode = 0;
    snapshot_mode = temporal = joint_testing = expect_scratch_ready = 1;
    first_range_unmapped = reject_first_hold = 0;
    vk_usnap_reclaim_reusable();
    VkReplayCaptureBundle bundle = {0};
    VkReplayCaptureWait wait;
    unsigned before_reserves = host_reservations, before_allocations = allocations;
    unsigned before_flushes = flushes, before_materializations = scratch_materializations;
    memset(guest, 0x19, guest_size);

    // Each resource fits separately. Their simultaneous peak is refused before any copy or allocation.
    budget.domain[RC_BUDGET_RAM].limit = 2 * ARENA_MIN;
    assert(vk_usnap_queue_bundle(inputs, ARENA_MIN, &bundle, &wait) == VK_NOT_READY);
    assert(wait.peak.amount[RC_BUDGET_RAM] == 3 * ARENA_MIN && !wait.drain_older);
    assert(wait.before.available.amount[RC_BUDGET_RAM] == 2 * ARENA_MIN);
    assert(!bundle.snapshot && !bundle.scratch && !scratch_ready && !joint_native);
    assert(host_reservations == before_reserves + 1 && flushes == before_flushes);
    assert(allocations == before_allocations && scratch_materializations == before_materializations);
    assert(!budget.reserved.amount[RC_BUDGET_RAM] && !budget.retained.amount[RC_BUDGET_RAM] && guest[0] == 0x19);
    budget.domain[RC_BUDGET_RAM].limit = UINT64_MAX;

    drain_older = 1;
    assert(vk_usnap_queue_bundle(inputs, ARENA_MIN, &bundle, &wait) == VK_NOT_READY);
    assert(wait.drain_older && !bundle.snapshot && !bundle.scratch);
    assert(host_reservations == before_reserves + 1 && allocations == before_allocations && flushes == before_flushes);
    drain_older = 0;

    // Scratch settles first. Failure to map the second allocation discharges both native and scratch ownership.
    unsigned before_destroy = destructions;
    omit_device_mapping = 1;
    assert(vk_usnap_queue_bundle(inputs, ARENA_MIN, &bundle, &wait) == VK_ERROR_MEMORY_MAP_FAILED);
    assert(!bundle.snapshot && !bundle.scratch && !scratch_ready && !joint_native);
    assert(allocations == before_allocations + 1 && destructions == before_destroy + 1 && flushes == before_flushes);
    assert(scratch_materializations == before_materializations + 1 && host_reservations == before_reserves + 2);
    assert(!budget.reserved.amount[RC_BUDGET_RAM] && !budget.retained.amount[RC_BUDGET_RAM]);
    omit_device_mapping = 0;

    assert(vk_usnap_queue_bundle(inputs, ARENA_MIN, &bundle, &wait) == VK_SUCCESS);
    assert(bundle.snapshot && bundle.snapshot->arena->cpu && bundle.scratch && scratch_ready);
    assert(host_reservations == before_reserves + 3 && flushes == before_flushes + 1);
    assert(!budget.reserved.amount[RC_BUDGET_RAM] && budget.retained.amount[RC_BUDGET_RAM] == 3 * ARENA_MIN);
    memset(guest, 0x61, guest_size);
    uint64_t fence = completed + 1;
    vk_usnap_begin(&bundle.snapshot, inputs->nhandles, fence);
    assert(!bundle.snapshot && vk_usnap_bytes((uintptr_t)guest, 1)[0] == 0x35);
    end_completed_snapshot(fence);
    vk_usnap_queue_bundle_cancel(&bundle);
    vk_usnap_queue_bundle_cancel(&bundle);
    assert(!scratch_ready && free_arenas && budget.retained.amount[RC_BUDGET_RAM] == 2 * ARENA_MIN);

    before_allocations = allocations;
    before_reserves = host_reservations;
    assert(vk_usnap_queue_bundle(inputs, ARENA_MIN, &bundle, &wait) == VK_SUCCESS);
    assert(wait.peak.amount[RC_BUDGET_RAM] == ARENA_MIN && allocations == before_allocations);
    assert(host_reservations == before_reserves + 1 && budget.retained.amount[RC_BUDGET_RAM] == 3 * ARENA_MIN);
    vk_usnap_queue_bundle_cancel(&bundle);

    expect_scratch_ready = 0;
    before_reserves = host_reservations;
    assert(vk_usnap_queue_bundle(inputs, 0, &bundle, &wait) == VK_SUCCESS && bundle.snapshot && !bundle.scratch);
    assert(!wait.peak.amount[RC_BUDGET_RAM] && host_reservations == before_reserves && allocations == before_allocations);
    vk_usnap_queue_bundle_cancel(&bundle);
    assert(vk_usnap_reclaim_reusable() == 1 && !joint_native);

    U.mode = 0;
    snapshot_mode = ab_phase = 0;
    before_flushes = flushes;
    assert(vk_usnap_queue_bundle(inputs, ARENA_MIN, &bundle, &wait) == VK_SUCCESS);
    assert(bundle.snapshot && !bundle.snapshot->enabled && !bundle.snapshot->arena && bundle.scratch);
    assert(flushes == before_flushes);
    vk_usnap_queue_bundle_cancel(&bundle);
    before_reserves = host_reservations;
    assert(vk_usnap_queue_bundle(&(VkUsnapInputs){0}, 0, &bundle, &wait) == VK_SUCCESS);
    assert(!bundle.snapshot && !bundle.scratch && host_reservations == before_reserves && flushes == before_flushes);

    stopping = 1;
    assert(vk_usnap_queue_bundle(inputs, ARENA_MIN, &bundle, &wait) == VK_ERROR_INITIALIZATION_FAILED);
    assert(!bundle.snapshot && !bundle.scratch && host_reservations == before_reserves);
    assert(!budget.reserved.amount[RC_BUDGET_RAM] && !budget.retained.amount[RC_BUDGET_RAM]);
    stopping = joint_testing = U.mode = 0;
    snapshot_mode = 1;
}

int main(void) {
    RcAdmissionDomain domains[]={{RC_ADMISSION_RAM,0,UINT64_MAX},{RC_ADMISSION_COMMIT,0,UINT64_MAX}};
    assert(rc_admission_init(&budget,1,domains,2,budget_records,32)==RC_ADMISSION_OK);
    guest_size = 65536;
    uint8_t *allocation = malloc(guest_size + ALIGN);
    assert(allocation);
    guest = (uint8_t *)(((uintptr_t)allocation + ALIGN - 1) & ~(uintptr_t)(ALIGN - 1));
    memset(guest, 0x11, guest_size);
    struct { op_hdr begin, bind; p_bind_buf b; op_hdr bind2; p_bind_buf b2; op_hdr end; } cmd = {
        {OP_BEGIN, 8}, {OP_BIND_UBO, 8 + sizeof(p_bind_buf)}, {0, 3, (uintptr_t)guest, 1024},
        {OP_BIND_UBO, 8 + sizeof(p_bind_buf)}, {0, 4, (uintptr_t)guest + 2048, 512}, {OP_END, 8}};
    uint64_t handle = (uintptr_t)&cmd;
    const VkUsnapInputs inputs = {.handles = &handle, .nhandles = 1};
    VkDescriptorBufferInfo bi;
    VkUsnapLease lease;
    begin_snapshot(&handle, 1, 1);
    assert(vk_usnap_find_lease((uintptr_t)guest + 256, 128, 256, &bi, &lease));
    assert(vk_usnap_lease_valid(&lease) && bi.range == 128 && bi.offset == 256);
    VkBuffer first_buffer = bi.buffer;
    assert(vk_usnap_bytes((uintptr_t)guest, 1)[0] == 0x11);
    VkUsnapProof proof;
    vk_usnap_proof_begin(&proof);
    assert(vk_usnap_proof_add(&proof, &lease) && vk_usnap_proof_end(&proof));
    assert(vk_usnap_proof_valid(&proof));
    VkUsnapProof invalid_proof;
    VkUsnapLease invalid_lease = lease;
    invalid_lease.region = UINT32_MAX;
    vk_usnap_proof_begin(&invalid_proof);
    assert(!vk_usnap_proof_add(&invalid_proof, &invalid_lease) && !vk_usnap_proof_end(&invalid_proof));
    uint64_t sealed_serial = proof.serial;
    uint64_t capture = vk_usnap_capture(), gen = vk_usnap_gen();
    vk_usnap_drop((uintptr_t)guest + 2048, 64);
    assert(vk_usnap_capture() == capture && vk_usnap_gen() != gen && vk_usnap_lease_valid(&lease));
    // A different dependency bucket changed: keep the aggregate without rechecking the descriptor's lease.
    assert(vk_usnap_proof_valid(&proof) && proof.serial != sealed_serial);
    gen = vk_usnap_gen();

    // The main replay may reach a later write while a worker is preparing an earlier draw. Both lookup and lease
    // validation must still read the old snapshot for that worker, then reject it once its own epoch reaches the write.
    epoch = 20;
    vk_usnap_drop((uintptr_t)guest + 300, 4);
    assert(vk_usnap_capture() == capture && vk_usnap_gen() != gen);
    assert(!vk_usnap_proof_valid(&proof));
    epoch = 1;
    vk_usnap_proof_begin(&proof);
    assert(vk_usnap_proof_add(&proof, &lease) && vk_usnap_proof_end(&proof));
    assert(proof.horizon == 20);
    for (epoch = 1; epoch <= 30; epoch++) {
        int expected = epoch < 20;
        VkUsnapLease another;
        assert(vk_usnap_lease_valid(&lease) == expected);
        assert(vk_usnap_proof_valid(&proof) == expected);
        assert(vk_usnap_find_lease(lease.addr, lease.size, lease.align, &bi, &another) == expected);
        if (!expected) assert(!another.capture);
    }
    // Moving an already recorded drop earlier must publish another invalidation, even though it is still in the
    // future of the current consumer. The replacement proof must remember the earlier horizon.
    epoch = 10;
    vk_usnap_drop((uintptr_t)guest + 300, 4);
    epoch = 1;
    assert(!vk_usnap_proof_valid(&proof));
    vk_usnap_proof_begin(&proof);
    assert(vk_usnap_proof_add(&proof, &lease) && vk_usnap_proof_end(&proof) && proof.horizon == 10);
    epoch = 10;
    assert(!vk_usnap_proof_valid(&proof));
    epoch = 1;
    vk_usnap_proof_begin(&proof);
    assert(vk_usnap_proof_add(&proof, &lease));
    epoch = 2;
    assert(!vk_usnap_proof_end(&proof));   // construction cannot cross a consumer ordering boundary
    epoch = 1;
    vk_usnap_proof_begin(&proof);
    assert(vk_usnap_proof_add(&proof, &lease));
    epoch = 5;
    vk_usnap_drop((uintptr_t)guest + 300, 4);
    epoch = 1;
    assert(!vk_usnap_proof_end(&proof));   // construction cannot mix publication states
    vk_usnap_proof_begin(&proof);
    assert(vk_usnap_proof_add(&proof, &lease) && vk_usnap_proof_end(&proof));
    end_completed_snapshot(1);
    assert(!vk_usnap_capture() && !vk_usnap_lease_valid(&lease));
    assert(!vk_usnap_proof_valid(&proof));

    // Reusing an arena and the exact same region index cannot revive an old lease. Indexed gathering must produce
    // the same capture as the raw command walk, including its bytes and alignment rules.
    indexed = 1, epoch = 1;
    memset(guest, 0x22, guest_size);
    begin_snapshot(&handle, 1, 2);
    assert(vk_usnap_capture() != capture && !vk_usnap_lease_valid(&lease));
    assert(!vk_usnap_proof_valid(&proof));
    VkUsnapLease same_region;
    assert(vk_usnap_find_lease(lease.addr, lease.size, lease.align, &bi, &same_region));
    assert(bi.buffer == first_buffer && same_region.region == lease.region && same_region.capture != lease.capture);
    assert(vk_usnap_find_lease((uintptr_t)guest, 1024, 256, &bi, &lease));
    assert(vk_usnap_bytes((uintptr_t)guest, 1)[0] == 0x22);
    for (uint64_t off = 0; off < 1400; off += 7) {
        for (uint64_t n = 0; n < 600; n += 13) {
            int expected = n && off + n <= 1024 && off % 16 == 0;
            VkUsnapLease probe;
            int got = vk_usnap_find_lease((uintptr_t)guest + off, n, 16, &bi, &probe);
            assert(got == expected && vk_usnap_lease_valid(&probe) == expected);
        }
    }
    VkUsnapLease bad;
    assert(!vk_usnap_find_lease(UINT64_MAX - 7, 32, 16, &bi, &bad));
    assert(!vk_usnap_find_lease((uintptr_t)guest, 16, 0, &bi, &bad));
    end_completed_snapshot(2);

    // Async capture is taken before the game overwrites its uniform block and adopted later by the replay.
    VkUsnapCapture *queued = vk_usnap_take(&inputs);
    assert(queued);
    memset(guest, 0x33, guest_size);
    vk_usnap_begin(&queued, 1, 3);
    assert(!queued);
    assert(vk_usnap_bytes((uintptr_t)guest, 1)[0] == 0x22);
    assert(!vk_usnap_lease_valid(&lease));
    end_completed_snapshot(3);

    // Reference mode retains ordinary drops and lookup validity without publishing aggregate proof metadata.
    preparation = 0;
    begin_snapshot(&handle, 1, 4);
    assert(vk_usnap_find_lease((uintptr_t)guest, 1024, 256, &bi, &lease));
    vk_usnap_proof_begin(&proof);
    assert(!vk_usnap_proof_add(&proof, &lease) && !vk_usnap_proof_end(&proof));
    uint64_t reference_serial = U.proof_serial, reference_gen = vk_usnap_gen();
    vk_usnap_drop((uintptr_t)guest, 4);
    assert(!vk_usnap_lease_valid(&lease) && vk_usnap_gen() != reference_gen && U.proof_serial == reference_serial);
    end_completed_snapshot(4);

    // More regions than dependency buckets exercise a conservative collision: the original lease remains valid,
    // but its aggregate must fall back when a different region sharing the bucket changes.
    struct { op_hdr begin; struct { op_hdr bind; p_bind_buf buffer; } binds[65]; op_hdr end; } many = {
        .begin = {OP_BEGIN, sizeof(op_hdr)}, .end = {OP_END, sizeof(op_hdr)}};
    for (unsigned i = 0; i < 65; i++) {
        many.binds[i].bind = (op_hdr){OP_BIND_UBO, sizeof many.binds[i]};
        many.binds[i].buffer = (p_bind_buf){.stage = 0, .index = 3, .addr = (uintptr_t)guest + i * 768, .size = 128};
    }
    uint64_t many_handle = (uintptr_t)&many;
    preparation = 1, indexed = 0;
    begin_snapshot(&many_handle, 1, 5);
    assert(vk_usnap_find_lease((uintptr_t)guest, 128, 256, &bi, &lease));
    vk_usnap_proof_begin(&proof);
    assert(vk_usnap_proof_add(&proof, &lease) && vk_usnap_proof_end(&proof));
    vk_usnap_drop((uintptr_t)guest + 64 * 768, 4);
    assert(vk_usnap_lease_valid(&lease) && !vk_usnap_proof_valid(&proof));
    vk_usnap_proof_begin(&proof);
    assert(vk_usnap_proof_add(&proof, &lease) && vk_usnap_proof_end(&proof));
    assert(vk_usnap_proof_valid(&proof));
    end_completed_snapshot(5);

    // Incremental renewal inherits unchanged members only inside a new publication bracket. Added members and
    // conservative old dependencies must both reject a later drop; no old proof is mutated during inheritance.
    epoch = 1;
    begin_snapshot(&many_handle, 1, 6);
    VkUsnapLease added;
    assert(vk_usnap_find_lease((uintptr_t)guest, 128, 256, &bi, &lease));
    assert(vk_usnap_find_lease((uintptr_t)guest + 768, 128, 256, &bi, &added));
    vk_usnap_proof_begin(&proof);
    assert(vk_usnap_proof_add(&proof, &lease) && vk_usnap_proof_end(&proof));
    VkUsnapProof renewal = {0}, building;
    vk_usnap_proof_begin(&building);
    assert(vk_usnap_proof_inherit(&building, &proof));
    assert(vk_usnap_proof_add(&building, &added) && vk_usnap_proof_end_into(&building, &renewal));
    assert(renewal.buckets == (proof.buckets | (1ull << (added.region % VK_USNAP_PROOF_BUCKETS))));
    uint64_t old_serial = proof.serial;
    vk_usnap_proof_begin(&invalid_proof);
    vk_usnap_drop((uintptr_t)guest + 2 * 768, 4);
    assert(!vk_usnap_proof_inherit(&invalid_proof, &proof) && !vk_usnap_proof_end(&invalid_proof));
    vk_usnap_proof_begin(&invalid_proof);
    assert(vk_usnap_proof_inherit(&invalid_proof, &proof) && vk_usnap_proof_end(&invalid_proof));
    assert(proof.serial == old_serial);   // inheritance must not advance the donor's publication serial
    assert(vk_usnap_proof_valid(&renewal));
    epoch = 3;
    vk_usnap_drop((uintptr_t)guest + 768, 4);
    epoch = 1;
    assert(!vk_usnap_proof_valid(&renewal) && vk_usnap_proof_valid(&proof));
    vk_usnap_proof_begin(&renewal);
    assert(vk_usnap_proof_inherit(&renewal, &proof));
    assert(vk_usnap_proof_add(&renewal, &added) && vk_usnap_proof_end(&renewal));
    assert(renewal.horizon == 3);
    vk_usnap_proof_begin(&invalid_proof);
    epoch = 2;
    assert(!vk_usnap_proof_inherit(&invalid_proof, &proof));
    epoch = 3;
    assert(!vk_usnap_proof_valid(&renewal) && vk_usnap_proof_valid(&proof));
    epoch = 1;
    vk_usnap_proof_begin(&invalid_proof);
    assert(vk_usnap_proof_inherit(&invalid_proof, &proof));
    vk_usnap_drop((uintptr_t)guest + 3 * 768, 4);
    assert(!vk_usnap_proof_end(&invalid_proof));
    epoch = 4;
    vk_usnap_drop((uintptr_t)guest, 4);
    epoch = 1;
    vk_usnap_proof_begin(&invalid_proof);
    assert(!vk_usnap_proof_inherit(&invalid_proof, &proof));
    vk_usnap_proof_begin(&proof);
    assert(vk_usnap_proof_add(&proof, &lease) && vk_usnap_proof_end(&proof));
    vk_usnap_proof_begin(&renewal);
    assert(vk_usnap_proof_inherit(&renewal, &proof));
    assert(vk_usnap_proof_add(&renewal, &added) && vk_usnap_proof_end(&renewal) && renewal.horizon == 3);
    end_completed_snapshot(6);
    begin_snapshot(&many_handle, 1, 7);
    vk_usnap_proof_begin(&invalid_proof);
    assert(!vk_usnap_proof_inherit(&invalid_proof, &proof));
    vk_usnap_proof_begin(&invalid_proof);
    assert(!vk_usnap_proof_inherit(&invalid_proof, &invalid_proof));
    end_completed_snapshot(7);
    assert(owner_acquires == 0);
    temporal = 1;
    begin_snapshot(&handle, 1, 8);
    assert(U.owners == &owner_snapshot && owner_snapshot.refs == 1);
    end_completed_snapshot(8);
    async_replay = 1;
    VkUsnapCapture *queued_owner = vk_usnap_take(&inputs);
    assert(queued_owner);
    vk_usnap_begin(&queued_owner, 1, 9);
    assert(!queued_owner);
    assert(U.owners == &owner_snapshot && owner_snapshot.refs == 1 && owner_acquires == 2);
    end_completed_snapshot(9);

    // Each queue item owns its bytes even when adjacent items reuse the same command handles.
    memset(guest, 0x41, guest_size);
    VkUsnapCapture *first = vk_usnap_take(&inputs);
    memset(guest, 0x42, guest_size);
    VkUsnapCapture *second = vk_usnap_take(&inputs);
    assert(first && second && first->id != second->id && first->arena != second->arena);
    memset(guest, 0x43, guest_size);
    VkUsnapCapture *canceled = vk_usnap_take(&inputs);
    assert(canceled && canceled->arena != first->arena && canceled->arena != second->arena);
    vk_usnap_cancel(canceled);
    vk_usnap_begin(&first, 1, 10);
    assert(!first && vk_usnap_bytes((uintptr_t)guest, 1)[0] == 0x41);
    vk_usnap_end(10);
    vk_usnap_begin(&second, 1, 11);
    assert(!second && vk_usnap_bytes((uintptr_t)guest, 1)[0] == 0x42);
    vk_usnap_end(11);
    assert(ncallbacks == 2 && callbacks[0].fence == 10 && callbacks[1].fence == 11);
    unsigned before_destroy = destructions;
    assert(vk_usnap_reclaim_reusable() == 1 && destructions == before_destroy + 1);
    assert(ncallbacks == 2 && !vk_usnap_reclaim_reusable());
    handed = 10; // A split part reached the driver without signaling its scene fence.
    cancel_snapshot(1, 0); // Fence 11 never reached the driver.
    assert(vk_usnap_reclaim_reusable() == 1);
    assert(ncallbacks == 1 && !vk_usnap_reclaim_reusable());
    cancel_snapshot(0, 1); // Physical device idle discharges fence 10.
    assert(vk_usnap_reclaim_reusable() == 1 && !ncallbacks);
    assert(!budget.retained.amount[RC_BUDGET_RAM] && !budget.pending.amount[RC_BUDGET_RAM]);

    VkUsnapCapture *unrecorded = vk_usnap_take(&inputs);
    assert(unrecorded && owner_snapshot.refs == 1);
    vk_usnap_cancel(unrecorded);
    assert(!owner_snapshot.refs && vk_usnap_reclaim_reusable() == 1);

    // A shadowless arena can keep its native allocation when a new CPU shadow is refused.
    temporal = 0;
    begin_snapshot(&handle, 1, 12);
    Arena *shadowless = U.arena;
    end_completed_snapshot(12);
    unsigned before_alloc = allocations, before_host = host_reservations;
    unsigned before_flush = flushes, before_materialize = host_materializations;
    temporal = 1;
    budget.domain[RC_BUDGET_RAM].limit = 0;
    RcAdmissionVector peak;
    VkUsnapCapture *preflight = NULL;
    assert(vk_usnap_preflight(&inputs, &preflight, &peak) == VK_NOT_READY);
    assert(!preflight && free_arenas == shadowless && allocations == before_alloc);
    assert(flushes == before_flush && host_materializations == before_materialize);
    assert(peak.amount[RC_BUDGET_RAM] == shadowless->size &&
           peak.amount[RC_BUDGET_COMMIT] == shadowless->size &&
           !budget.reserved.amount[RC_BUDGET_RAM] && !budget.retained.amount[RC_BUDGET_RAM]);
    budget.domain[RC_BUDGET_RAM].limit = UINT64_MAX;
    begin_snapshot(&handle, 1, 13);
    assert(allocations == before_alloc && host_reservations == before_host + 2);
    assert(U.arena == shadowless && U.arena->cpu && budget.retained.amount[RC_BUDGET_RAM] == U.arena->size);
    assert(U.arena->cpu[0] == U.arena->map[0] && host_materializations == before_materialize + 1);
    end_completed_snapshot(13);
    before_host = host_reservations;
    begin_snapshot(&handle, 1, 14);
    end_completed_snapshot(14);
    assert(host_reservations == before_host);

    // Hold the complete arena while obtaining a shadowless sibling, then return the sibling last.
    VkUsnapCapture *ready = vk_usnap_take(&inputs);
    assert(ready && ready->arena == shadowless);
    temporal = 0;
    VkUsnapCapture *bare = vk_usnap_take(&inputs);
    assert(bare && !bare->arena->cpu && bare->arena != ready->arena);
    Arena *bare_arena = bare->arena;
    vk_usnap_cancel(ready);
    vk_usnap_cancel(bare);
    assert(free_arenas == bare_arena);
    before_alloc = allocations;
    before_host = host_reservations;
    temporal = 1;
    budget.domain[RC_BUDGET_RAM].limit = budget.retained.amount[RC_BUDGET_RAM];
    assert(vk_usnap_preflight(&inputs, &preflight, &peak) == VK_SUCCESS);
    assert(preflight && preflight->arena == shadowless && allocations == before_alloc &&
           host_reservations == before_host);
    vk_usnap_cancel(preflight);
    preflight = NULL;
    budget.domain[RC_BUDGET_RAM].limit = UINT64_MAX;

    // A synchronous reservation copies bytes only when recording reaches the observation cutoff.
    memset(guest, 0x61, guest_size);
    before_flush = flushes;
    assert(vk_usnap_preflight(&inputs, &preflight, &peak) == VK_SUCCESS && preflight);
    assert(!preflight->owners && flushes == before_flush);
    temporal = 0;
    memset(guest, 0x62, guest_size);
    vk_usnap_begin(&preflight, 1, 15);
    assert(!preflight && U.arena->cpu_current && U.owners && flushes == before_flush + 1);
    assert(vk_usnap_bytes((uintptr_t)guest, 1)[0] == 0x62 && U.arena->map[0] == 0x62);
    end_completed_snapshot(15);

    // An arena with an old shadow returns its current mapped bytes when there are no host readers.
    memset(guest, 0x55, guest_size);
    begin_snapshot(&handle, 1, 16);
    assert(U.arena == shadowless && U.arena->cpu && !U.arena->cpu_current);
    assert(vk_usnap_bytes((uintptr_t)guest, 1)[0] == 0x55);
    end_completed_snapshot(16);

    // A capture made during an earlier write cannot expose its pre-write bytes after completion.
    // A newer capture of the same range after completion may expose the writeback bytes.
    epoch = 20;
    memset(guest, 0x71, guest_size);
    begin_snapshot(&handle, 1, 17);
    vk_usnap_drop((uintptr_t)guest, 1024);
    vk_usnap_end(17);
    handed = 17;
    VkUsnapCapture *before_writeback = vk_usnap_take(&inputs);
    assert(before_writeback && completed == 16);
    memset(guest, 0x73, 1024);
    complete_snapshots(17);
    VkUsnapCapture *after_writeback = vk_usnap_take(&inputs);
    assert(after_writeback && after_writeback->id != before_writeback->id);
    vk_usnap_begin(&after_writeback, 1, 18);
    assert(!after_writeback && vk_usnap_bytes((uintptr_t)guest, 1)[0] == 0x73);
    end_completed_snapshot(18);
    vk_usnap_begin(&before_writeback, 1, 19);
    assert(!before_writeback && !vk_usnap_bytes((uintptr_t)guest, 1));
    assert(vk_usnap_bytes((uintptr_t)guest + 2048, 1)[0] == 0x71);
    end_completed_snapshot(19);
    vk_usnap_reclaim_reusable();

    // A native success with no mapping discharges the unmaterialized CPU reservation and native object.
    temporal = 1;
    omit_device_mapping = 1;
    before_alloc = allocations;
    before_destroy = destructions;
    before_materialize = host_materializations;
    before_flush = flushes;
    assert(vk_usnap_preflight(&inputs, &preflight, &peak) == VK_ERROR_MEMORY_MAP_FAILED);
    assert(!preflight && allocations == before_alloc + 1 && destructions == before_destroy + 1);
    assert(host_materializations == before_materialize && flushes == before_flush && !free_arenas);
    assert(!budget.reserved.amount[RC_BUDGET_RAM] && !budget.retained.amount[RC_BUDGET_RAM]);

    // A demand-pressure retry observes changed input mappings and bytes before taking the capture.
    omit_device_mapping = 0;
    pressure_action = PRESSURE_RETRY;
    budget.domain[RC_BUDGET_RAM].limit = 0;
    VkUsnapCapture *retried = vk_usnap_take(&inputs);
    assert(retried && pressure_calls == 1 && queue_flushes == 1 && flushes == before_flush + 1);
    vk_usnap_begin(&retried, 1, 20);
    assert(!retried && !vk_usnap_bytes((uintptr_t)guest, 1));
    assert(vk_usnap_bytes((uintptr_t)guest + 2048, 1)[0] == 0x72);
    end_completed_snapshot(20);
    vk_usnap_reclaim_reusable();

    pressure_action = PRESSURE_STOP;
    budget.domain[RC_BUDGET_RAM].limit = 0;
    assert(!vk_usnap_take(&inputs) && stopping && pressure_calls == 2 && queue_flushes == 2);
    assert(!owner_snapshot.refs && !free_arenas);
    budget.domain[RC_BUDGET_RAM].limit = UINT64_MAX;
    stopping = pressure_action = 0;

    // Disabled replay transports an explicit item with no captured bytes.
    U.mode = 0;
    snapshot_mode = 2;
    VkUsnapCapture *disabled = vk_usnap_take(&inputs);
    assert(disabled && !disabled->arena && !vk_usnap_take(&(VkUsnapInputs){0}));
    before_alloc = allocations;
    ab_phase = 1;
    vk_usnap_begin(&disabled, 1, 21);
    assert(!disabled && !vk_usnap_capture() && allocations == before_alloc);
    end_completed_snapshot(21);

    // Successful preflight cannot authorize dereferencing a range whose mapping hold later fails.
    first_range_unmapped = 0;
    assert(vk_usnap_preflight(&inputs, &preflight, &peak) == VK_SUCCESS && preflight);
    unsigned before_failed_hold = failed_holds;
    reject_first_hold = 1;
    vk_usnap_begin(&preflight, 1, 22);
    assert(!preflight && failed_holds == before_failed_hold + 1 && !read_holds);
    assert(!vk_usnap_bytes((uintptr_t)guest, 1));
    assert(vk_usnap_bytes((uintptr_t)guest + 2048, 1)[0] == 0x72);
    end_completed_snapshot(22);
    vk_usnap_reclaim_reusable();
    check_host_placement(&inputs);
    check_inherited_snapshot();
    check_projected_snapshot();
    check_queue_bundle(&inputs);

    vk_usnap_shutdown();
    assert(snapshot_reclaimer && snapshot_reclaimer(NULL, &peak) == RC_BUDGET_RECLAIM_NONE);
    assert(allocations == destructions && !budget.retained.amount[RC_BUDGET_RAM] &&
           !budget.reserved.amount[RC_BUDGET_RAM] && !budget.pending.amount[RC_BUDGET_RAM]);
    free(allocation);
    puts("snapshot leases: capture identity, ordered drops, completion, joint admission and observation passed");
    return 0;
}
