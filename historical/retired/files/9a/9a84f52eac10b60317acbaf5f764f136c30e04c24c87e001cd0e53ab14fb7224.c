// Snapshot lookup and prepared-binding leases against an independent interval oracle. The actual snapshot code runs
// with host allocations in place of Vulkan arenas, so capture, drop ordering and asynchronous adoption need no GPU.
#include <assert.h>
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
static unsigned allocations, destructions, host_reservations, delay_completion;
static struct {void (*done)(void *);void (*cancel)(void *,int);void *arg;} callbacks[16];
static unsigned ncallbacks;
volatile int32_t vk_lost;
static int stopping, pressure_stop;
static unsigned queue_flushes, pressure_calls;
int vk_sync_stopping(void) { return stopping; }
void vk_queue_lock(void) { queue_flushes++; }
void vk_queue_unlock(void) {}
RcAdmissionStatus resource_core_budget_register_reclaimer(RcBudgetProducer p, uint32_t domains,
                                                         RcBudgetReclaimFn fn, void *context) {
    assert(p == RC_BUDGET_SNAPSHOT && domains && fn && !context);
    return RC_ADMISSION_OK;
}
void resource_core_budget_progress(void) {}
void resource_core_budget_service(int required, const RcAdmissionVector *peak, RcBudgetProgress *out) {
    assert(required && pressure_stop && peak->amount[RC_BUDGET_RAM]);
    pressure_calls++;
    stopping=1;
    *out=(RcBudgetProgress){.event=1,.blocked_mask=1};
}
void resource_core_budget_wait_since(uint64_t event, uint32_t ms) {
    assert(event==1 && ms && pressure_stop && stopping);
}
RcAdmissionStatus resource_core_vma_allocation_cost(VmaAllocation allocation, RcAdmissionVector *out) {
    assert(allocation); *out = (RcAdmissionVector){{0}};
    return RC_ADMISSION_OK;
}
int resource_prep_mode(void) { return preparation; }
static size_t uniform_offsets[] = {8, 8 + 8 + sizeof(p_bind_buf)};
VkCtx *vk_ctx(void) { return &ctx; }
int vk_exec_shared(void) { return 1; }
uint64_t vk_exec_epoch(int write) { (void)write; return epoch; }
uint64_t vk_sync_fence_done(void) { return completed; }
uint64_t kern_now_ns(void) { return ++ticks; }
int rt_knob(const char *name, const char *def) { (void)name; (void)def; return 1; }
int rt_ab(void) { return 0; }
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
    *out = (VkMemSpan){.pool = (void *)guest, .avail = guest_size - (addr - lo), .cls = VK_MCLS_HOST_CACHED};
    return 1;
}
int vk_mem_resolve(uint64_t a, uint64_t n, VkMemSpan *out) { return vk_mem_lookup(a, n, out); }
int nvn_record_plan(uint64_t h, NvnRecordPlan *out) {
    *out = (NvnRecordPlan){0};
    if (!indexed) return 0;
    out->commands = (const uint8_t *)(uintptr_t)h;
    out->capture_offsets = uniform_offsets;
    out->ncapture = 2;
    return 1;
}
void vk_exec_par(void (*fn)(void *, int, int), void *arg, int n, int slice) { (void)slice; fn(arg, 0, n); }
void vk_completion_add(uint64_t fence, void (*fn)(void *), void *arg) { (void)fence; fn(arg); }
void vk_completion_add_owned(uint64_t fence, void (*fn)(void *), void (*cancel)(void *,int), void *arg) {
    (void)fence;
    if (delay_completion) { assert(ncallbacks<16); callbacks[ncallbacks++]=(__typeof__(callbacks[0])){fn,cancel,arg}; }
    else fn(arg);
}
static void finish_callback(int cancel,int may_have_executed) {
    assert(ncallbacks); __typeof__(callbacks[0]) c=callbacks[--ncallbacks];
    if(cancel)c.cancel(c.arg,may_have_executed);else c.done(c.arg);
}
RcAdmissionStatus resource_core_budget_reserve(RcBudgetProducer p,int required,const RcAdmissionVector *cost,RcBudgetTicket *t) {
    assert(required && !t->token.ledger); host_reservations++;
    RcAdmissionStatus s=rc_admission_reserve(&budget,p,cost,&t->token);if(s==RC_ADMISSION_OK)t->producer=p;return s;
}
RcAdmissionStatus resource_core_budget_materialize(RcBudgetTicket *t,const RcAdmissionVector *cost) {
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
void plat_mutex_lock(PlatMutex *p) { (void)p; }
void plat_mutex_unlock(PlatMutex *p) { (void)p; }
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
    info->pMappedData = data;
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL vmaDestroyBuffer(VmaAllocator a, VkBuffer b, VmaAllocation allocation) {
    (void)a; (void)b; destructions++; free(allocation);
}
VkResult resource_core_vma_create_buffer(const RcVmaRequest *request,VmaAllocator allocator,
        const VkBufferCreateInfo *bi,const VmaAllocationCreateInfo *ai,VkBuffer *b,VmaAllocation *a,
        VmaAllocationInfo *info,RcAdmissionStatus *admission) {
    assert(request->producer==RC_BUDGET_SNAPSHOT && request->required);
    RcAdmissionStatus status=RC_ADMISSION_OK;
    if(request->host_bytes) {
        RcAdmissionVector cost=arena_host_cost(request->host_bytes);
        if(request->refused_peak)*request->refused_peak=cost;
        status=resource_core_budget_reserve(request->producer,request->required,&cost,request->host_ticket);
    }
    if(admission)*admission=status;
    if(status!=RC_ADMISSION_OK)return VK_NOT_READY;
    return vmaCreateBuffer(allocator,bi,ai,b,a,info);
}
void resource_core_vma_destroy_buffer(VmaAllocator allocator,VkBuffer b,VmaAllocation a) {
    vmaDestroyBuffer(allocator,b,a);
}
VKAPI_ATTR VkResult VKAPI_CALL vmaFlushAllocation(VmaAllocator a, VmaAllocation allocation, VkDeviceSize off, VkDeviceSize n) {
    (void)a; (void)allocation; (void)off; (void)n; return VK_SUCCESS;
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
    VkDescriptorBufferInfo bi;
    VkUsnapLease lease;
    vk_usnap_begin(&handle, 1, 1);
    assert(vk_usnap_find_lease((uintptr_t)guest + 256, 128, 256, &bi, &lease));
    assert(vk_usnap_lease_valid(&lease) && bi.range == 128 && bi.offset == 256);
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
    vk_usnap_end(1);
    assert(!vk_usnap_capture() && !vk_usnap_lease_valid(&lease));
    assert(!vk_usnap_proof_valid(&proof));

    // Reusing an arena and the exact same region index cannot revive an old lease. Indexed gathering must produce
    // the same capture as the raw command walk, including its bytes and alignment rules.
    completed = 1, indexed = 1, epoch = 1;
    memset(guest, 0x22, guest_size);
    vk_usnap_begin(&handle, 1, 2);
    assert(vk_usnap_capture() != capture && !vk_usnap_lease_valid(&lease));
    assert(!vk_usnap_proof_valid(&proof));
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
    vk_usnap_end(2);

    // Async capture is taken before the game overwrites its uniform block and adopted later by the replay.
    completed = 2;
    vk_usnap_select(vk_usnap_take(&handle, 1));
    memset(guest, 0x33, guest_size);
    vk_usnap_begin(&handle, 1, 3);
    assert(vk_usnap_bytes((uintptr_t)guest, 1)[0] == 0x22);
    assert(!vk_usnap_lease_valid(&lease));
    vk_usnap_end(3);

    // Reference mode retains ordinary drops and lookup validity without publishing aggregate proof metadata.
    completed = 3, preparation = 0;
    vk_usnap_begin(&handle, 1, 4);
    assert(vk_usnap_find_lease((uintptr_t)guest, 1024, 256, &bi, &lease));
    vk_usnap_proof_begin(&proof);
    assert(!vk_usnap_proof_add(&proof, &lease) && !vk_usnap_proof_end(&proof));
    uint64_t reference_serial = U.proof_serial, reference_gen = vk_usnap_gen();
    vk_usnap_drop((uintptr_t)guest, 4);
    assert(!vk_usnap_lease_valid(&lease) && vk_usnap_gen() != reference_gen && U.proof_serial == reference_serial);
    vk_usnap_end(4);

    // More regions than dependency buckets exercise a conservative collision: the original lease remains valid,
    // but its aggregate must fall back when a different region sharing the bucket changes.
    struct { op_hdr begin; struct { op_hdr bind; p_bind_buf buffer; } binds[65]; op_hdr end; } many = {
        .begin = {OP_BEGIN, sizeof(op_hdr)}, .end = {OP_END, sizeof(op_hdr)}};
    for (unsigned i = 0; i < 65; i++) {
        many.binds[i].bind = (op_hdr){OP_BIND_UBO, sizeof many.binds[i]};
        many.binds[i].buffer = (p_bind_buf){.stage = 0, .index = 3, .addr = (uintptr_t)guest + i * 768, .size = 128};
    }
    uint64_t many_handle = (uintptr_t)&many;
    completed = 4, preparation = 1, indexed = 0;
    vk_usnap_begin(&many_handle, 1, 5);
    assert(vk_usnap_find_lease((uintptr_t)guest, 128, 256, &bi, &lease));
    vk_usnap_proof_begin(&proof);
    assert(vk_usnap_proof_add(&proof, &lease) && vk_usnap_proof_end(&proof));
    vk_usnap_drop((uintptr_t)guest + 64 * 768, 4);
    assert(vk_usnap_lease_valid(&lease) && !vk_usnap_proof_valid(&proof));
    vk_usnap_proof_begin(&proof);
    assert(vk_usnap_proof_add(&proof, &lease) && vk_usnap_proof_end(&proof));
    assert(vk_usnap_proof_valid(&proof));
    vk_usnap_end(5);

    // Incremental renewal inherits unchanged members only inside a new publication bracket. Added members and
    // conservative old dependencies must both reject a later drop; no old proof is mutated during inheritance.
    completed = 5, epoch = 1;
    vk_usnap_begin(&many_handle, 1, 6);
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
    vk_usnap_end(6);
    completed = 6;
    vk_usnap_begin(&many_handle, 1, 7);
    vk_usnap_proof_begin(&invalid_proof);
    assert(!vk_usnap_proof_inherit(&invalid_proof, &proof));
    vk_usnap_proof_begin(&invalid_proof);
    assert(!vk_usnap_proof_inherit(&invalid_proof, &invalid_proof));
    vk_usnap_end(7);
    assert(owner_acquires == 0);
    temporal = 1;
    vk_usnap_begin(&handle, 1, 8);
    assert(U.owners == &owner_snapshot && owner_snapshot.refs == 1);
    vk_usnap_end(8);
    async_replay = 1;
    vk_usnap_select(vk_usnap_take(&handle, 1));
    vk_usnap_begin(&handle, 1, 9);
    assert(U.owners == &owner_snapshot && owner_snapshot.refs == 1 && owner_acquires == 2);
    vk_usnap_end(9);

    // Identical command handles are not capture identity. Each queue item owns the bytes it took, even when
    // another item is canceled, and neither capture is allowed to reuse the other's arena before discharge.
    memset(guest,0x41,guest_size);
    VkUsnapCapture *first=vk_usnap_take(&handle,1);
    memset(guest,0x42,guest_size);
    VkUsnapCapture *second=vk_usnap_take(&handle,1);
    assert(first && second && first->arena!=second->arena);
    memset(guest,0x43,guest_size);
    VkUsnapCapture *canceled=vk_usnap_take(&handle,1);
    vk_usnap_cancel(canceled);
    vk_usnap_select(first);vk_usnap_begin(&handle,1,10);
    assert(vk_usnap_bytes((uintptr_t)guest,1)[0]==0x41);
    delay_completion=1;vk_usnap_end(10);
    vk_usnap_select(second);vk_usnap_begin(&handle,1,11);
    assert(vk_usnap_bytes((uintptr_t)guest,1)[0]==0x42);
    vk_usnap_end(11);
    assert(ncallbacks==2);
    unsigned before_destroy=destructions;
    assert(vk_usnap_reclaim_reusable()==1 && destructions==before_destroy+1);
    assert(ncallbacks==2); // reclamation did not touch either GPU/recording completion owner
    finish_callback(1,0); // never submitted: explicit cancellation returns its owned arena
    assert(vk_usnap_reclaim_reusable()==1);
    finish_callback(1,1); // abandoned partial scene: completion service already supplied physical idle proof
    assert(vk_usnap_reclaim_reusable()==1 && !ncallbacks);
    assert(!budget.retained.amount[RC_BUDGET_RAM] && !budget.pending.amount[RC_BUDGET_RAM]);

    // Clearing unused selection releases the exact capture without looking at the command handle queue.
    vk_usnap_select(vk_usnap_take(&handle,1));
    vk_usnap_select(NULL);
    assert(!owner_snapshot.refs && vk_usnap_reclaim_reusable()==1);

    // Retained GPU capacity can be reused without another charge. A later CPU shadow needs its own admission;
    // refusal preserves reusable storage rather than creating an uncharged shadow or destroying a live capture.
    temporal=0;delay_completion=0;
    vk_usnap_begin(&handle,1,12);vk_usnap_end(12);
    unsigned before_alloc=allocations,before_host=host_reservations;
    temporal=1;budget.domain[RC_BUDGET_RAM].limit=0;
    VkResult refused;
    RcAdmissionVector peak;
    assert(!arena_try_get(1024, &refused, &peak) && refused==VK_NOT_READY && free_arenas && allocations==before_alloc);
    budget.domain[RC_BUDGET_RAM].limit=UINT64_MAX;
    vk_usnap_begin(&handle,1,13);
    assert(allocations==before_alloc && host_reservations==before_host+2);
    assert(U.arena->cpu && budget.retained.amount[RC_BUDGET_RAM]==U.arena->size);
    vk_usnap_end(13);
    before_host=host_reservations;
    vk_usnap_begin(&handle,1,14);vk_usnap_end(14);
    assert(host_reservations==before_host);

    // Switching off host-reading consumers must not expose the previous arena's stale CPU-side copy.
    temporal=0;memset(guest,0x55,guest_size);
    vk_usnap_begin(&handle,1,15);
    assert(U.arena->cpu && !U.arena->cpu_current && vk_usnap_bytes((uintptr_t)guest,1)[0]==0x55);
    vk_usnap_end(15);
    // Synchronous preflight owns capacity, not old guest bytes. Copy occurs at the recording observation cutoff.
    memset(guest,0x61,guest_size);
    assert(vk_usnap_preflight(&handle,1,&peak)==VK_SUCCESS && selected_capture && !selected_capture->copied);
    memset(guest,0x62,guest_size);
    vk_usnap_begin(&handle,1,16);
    assert(vk_usnap_bytes((uintptr_t)guest,1)[0]==0x62);
    vk_usnap_end(16);
    // A setting change cannot change which companion allocation was admitted for this capture.
    temporal=1;
    assert(vk_usnap_preflight(&handle,1,&peak)==VK_SUCCESS);
    assert(!selected_capture->owners);
    temporal=0;
    memset(guest,0x63,guest_size);
    vk_usnap_begin(&handle,1,17);
    assert(U.arena->cpu_current && U.owners && vk_usnap_bytes((uintptr_t)guest,1)[0]==0x63);
    vk_usnap_end(17);
    vk_usnap_reclaim_reusable();
    // Cancellation interrupts asynchronous required admission without returning a fake/live capture.
    temporal=1;pressure_stop=1;budget.domain[RC_BUDGET_RAM].limit=0;
    assert(!vk_usnap_take(&handle,1) && stopping && pressure_calls==1 && queue_flushes==1);
    assert(!selected_capture && !owner_snapshot.refs && !free_arenas);
    budget.domain[RC_BUDGET_RAM].limit=UINT64_MAX;stopping=pressure_stop=0;
    vk_usnap_shutdown();
    assert(allocations==destructions && !budget.retained.amount[0] && !budget.reserved.amount[0]);
    free(allocation);
    puts("snapshot leases/proofs: intervals, ordered drops, publication, renewal, collisions, capture reuse and async adoption passed");
    return 0;
}
