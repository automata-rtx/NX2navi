#include <assert.h>
#include <stdio.h>
#define RC_BUDGET_TEST
#include "vk_mesh_fb.c"

#define HANDLE(type, n) ((type)(uintptr_t)(n))

#define GPU RC_BUDGET_GPU_FIRST
#define HOST_GPU (GPU + 1)
static VkCtx device;
static RcBudgetSample telemetry;
static uint64_t clock_ns = UINT64_C(1000000000);
typedef struct {
    void (*complete)(void *);
    void (*cancel)(void *, int);
    void *arg;
} Result;
static Result result[16];
static int stopped, lock_depth, missing_map, missing_push, fail_scan, map_coherent;
static unsigned plan_calls, scan_calls, scan_destroys, buffer_attempts, fail_buffer, destroyed, idles, invalidates, barriers, copies;
static unsigned active_buffers, buffer_index;
static VkResult idle_result = VK_SUCCESS;
static uint32_t reports[MESHFB_RECS * 2];
static RcBudgetTicket owned[MFB_BUFFERS];
static VkBufferCopy report_copy;
volatile int32_t vk_lost;

VkCtx *vk_ctx(void) { return &device; }
int vk_sync_stopping(void) { return stopped; }
void vk_completion_add_result_owned(uint64_t scene, void (*complete)(void *), void (*cancel)(void *, int), void *arg) {
    assert(scene < 16 && !result[scene].arg);
    result[scene] = (Result){complete, cancel, arg};
}
VkResult vk_device_wait_idle(void) { idles++; return idle_result; }
int cfg_int(const char *name) { assert(!strcmp(name, "NX2NAVI_MESH_FALLBACK_MB")); return 128; }
void rt_log(const char *fmt, ...) { assert(fmt); }
void rt_fatal(const char *fmt, ...) { fprintf(stderr,"%s\n",fmt); abort(); }
uint64_t rc_budget_test_now_ns(void) { return clock_ns; }
void rc_budget_test_lock(void) { assert(!lock_depth++); }
void rc_budget_test_unlock(void) { assert(lock_depth-- == 1); }
void rc_budget_test_sample(RcBudgetSample *out) { assert(lock_depth == 1); *out = telemetry; }
void rc_budget_test_wait(uint32_t ms) { (void)ms; abort(); }
#include "resource_core_budget.c"

static VKAPI_ATTR void VKAPI_CALL mock_push(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout,
                                          uint32_t set, uint32_t n, const VkWriteDescriptorSet *w) {
    (void)cb; (void)bp; (void)layout; (void)set; (void)n; (void)w; abort();
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL get_proc(VkDevice d, const char *name) {
    assert(d == device.device && !strcmp(name, "vkCmdPushDescriptorSetKHR") && !lock_depth);
    return missing_push ? NULL : (PFN_vkVoidFunction)mock_push;
}
PFN_vkGetDeviceProcAddr vk_dpa = get_proc;
static void assert_native_permit(void) {
    RcBudgetSnapshot ledger;
    assert(!lock_depth);
    resource_core_budget_snapshot(&ledger);
    assert(ledger.producer[RC_BUDGET_PIPELINE].reserved.amount[RC_BUDGET_RAM] == 64 * MIB);
    assert(!ledger.producer[RC_BUDGET_BUFFER].reserved.amount[GPU]);
}
VKAPI_ATTR VkResult VKAPI_CALL vkCreateDescriptorSetLayout(VkDevice d, const VkDescriptorSetLayoutCreateInfo *ci,
        const VkAllocationCallbacks *a, VkDescriptorSetLayout *out) {
    assert_native_permit();
    assert(d == device.device && ci->bindingCount == 4 && !a);
    scan_calls++;
    *out = HANDLE(VkDescriptorSetLayout, 1);
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL vkCreatePipelineLayout(VkDevice d, const VkPipelineLayoutCreateInfo *ci,
        const VkAllocationCallbacks *a, VkPipelineLayout *out) {
    assert_native_permit();
    assert(d == device.device && ci->setLayoutCount == 1 && ci->pPushConstantRanges->size == 24 && !a);
    *out = HANDLE(VkPipelineLayout, 2);
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL vkCreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci,
        const VkAllocationCallbacks *a, VkShaderModule *out) {
    assert_native_permit();
    assert(d == device.device && ci->codeSize && !a);
    *out = HANDLE(VkShaderModule, 3);
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL vkCreateComputePipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
        const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out) {
    assert_native_permit();
    assert(d == device.device && !cache && n == 1 && ci->stage.module == HANDLE(VkShaderModule, 3) && !a);
    if (fail_scan) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    *out = HANDLE(VkPipeline, 4);
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL vkDestroyShaderModule(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a) {
    assert(d == device.device && m == HANDLE(VkShaderModule, 3) && !a);
}
VKAPI_ATTR void VKAPI_CALL vkDestroyPipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks *a) {
    assert(d == device.device && p == HANDLE(VkPipeline, 4) && !a);
    scan_destroys++;
}
VKAPI_ATTR void VKAPI_CALL vkDestroyPipelineLayout(VkDevice d, VkPipelineLayout l, const VkAllocationCallbacks *a) {
    assert(d == device.device && l == HANDLE(VkPipelineLayout, 2) && !a);
}
VKAPI_ATTR void VKAPI_CALL vkDestroyDescriptorSetLayout(VkDevice d, VkDescriptorSetLayout s, const VkAllocationCallbacks *a) {
    assert(d == device.device && s == HANDLE(VkDescriptorSetLayout, 1) && !a);
}

static RcAdmissionVector exact_cost(const VkBufferCreateInfo *ci, int host) {
    RcAdmissionVector cost = {{0}};
    cost.amount[host ? HOST_GPU : GPU] = ci->size;
    if (host) cost.amount[RC_BUDGET_RAM] = cost.amount[RC_BUDGET_COMMIT] = ci->size;
    return cost;
}
VkResult resource_core_vma_buffer_peak(const RcVmaRequest *request, const VkBufferCreateInfo *ci,
    const VmaAllocationCreateInfo *allocation, VmaAllocationCreateInfo *placement, RcAdmissionVector *peak) {
    assert(request->required && request->producer == RC_BUDGET_BUFFER && !request->peak_ticket && !lock_depth);
    assert(allocation->flags & VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT);
    static const uint64_t sizes[] = {16 * MIB, 112 * MIB, 112 * MIB / 128, MESHFB_RECS * REC_BYTES, MESHFB_RECS * STAT_BYTES};
    unsigned i = plan_calls++ % MFB_BUFFERS;
    assert(ci->size == sizes[i]);
    assert((i == MFB_STAT) == !!(allocation->flags & VMA_ALLOCATION_CREATE_MAPPED_BIT));
    *placement = *allocation;
    placement->memoryTypeBits = i == MFB_STAT ? 2 : 1;
    *peak = exact_cost(ci, i == MFB_STAT);
    return VK_SUCCESS;
}
VkResult resource_core_vma_create_buffer(const RcVmaRequest *request, VmaAllocator allocator,
    const VkBufferCreateInfo *ci, const VmaAllocationCreateInfo *placement, VkBuffer *out, VmaAllocation *memory,
    VmaAllocationInfo *info, RcAdmissionStatus *admission) {
    assert(allocator == device.vma && request->peak_ticket && request->dependency && !lock_depth);
    RcBudgetSnapshot ledger;
    resource_core_budget_snapshot(&ledger);
    assert(!ledger.producer[RC_BUDGET_PIPELINE].reserved.amount[RC_BUDGET_RAM]);
    unsigned i = buffer_index++;
    assert(i < MFB_BUFFERS && placement->memoryTypeBits == (i == MFB_STAT ? 2u : 1u));
    buffer_attempts++;
    if (fail_buffer == i + 1) {
        *admission = RC_ADMISSION_NO_RECORDS;
        *request->dependency = (RcVmaDependency){.owner_full = 1};
        return VK_NOT_READY;
    }
    RcAdmissionVector cost = exact_cost(ci, i == MFB_STAT);
    assert(resource_core_budget_split(request->peak_ticket, &cost, request->producer, &owned[i]) == RC_ADMISSION_OK);
    assert(resource_core_budget_materialize(&owned[i], &cost) == RC_ADMISSION_OK);
    *admission = RC_ADMISSION_OK;
    *out = HANDLE(VkBuffer, 10 + i);
    *memory = HANDLE(VmaAllocation, 20 + i);
    *info = (VmaAllocationInfo){.memoryType = i == MFB_STAT, .size = ci->size,
                                 .pMappedData = i == MFB_STAT && !missing_map ? reports : NULL};
    if (i == MFB_STAT) assert(device.mem_props.memoryTypes[1].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    active_buffers++;
    return VK_SUCCESS;
}
void resource_core_vma_destroy_buffer(VmaAllocator allocator, VkBuffer buffer, VmaAllocation memory) {
    unsigned i = (unsigned)(uintptr_t)buffer - 10;
    assert(i < MFB_BUFFERS && allocator == device.vma && memory == HANDLE(VmaAllocation,20 + i));
    assert(resource_core_budget_retire(&owned[i]) == RC_ADMISSION_OK);
    assert(resource_core_budget_destroyed(&owned[i]) == RC_ADMISSION_OK);
    active_buffers--;
    destroyed++;
}

VMA_CALL_PRE VkResult VMA_CALL_POST vmaInvalidateAllocation(VmaAllocator allocator, VmaAllocation alloc,
                                                          VkDeviceSize at, VkDeviceSize size) {
    assert(allocator == device.vma && alloc == HANDLE(VmaAllocation,20 + MFB_STAT) && !map_coherent);
    assert(at % STAT_BYTES == 0 && size == STAT_BYTES);
    invalidates++;
    return VK_SUCCESS;
}
void rc_vkCmdCopyBuffer(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, uint32_t n, const VkBufferCopy *r) {
    assert(cb && src == M.storage.buffer[MFB_REC] && dst == M.storage.buffer[MFB_STAT] && n == 1);
    assert(r->srcOffset % REC_BYTES == 48 && r->dstOffset == r->srcOffset / REC_BYTES * STAT_BYTES && r->size == STAT_BYTES);
    report_copy = *r;
    copies++;
}
void rc_vkCmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *d) {
    assert(cb && d->bufferMemoryBarrierCount == 1 && copies == barriers + 1);
    const VkBufferMemoryBarrier2 *b = d->pBufferMemoryBarriers;
    assert(b->srcStageMask == VK_PIPELINE_STAGE_2_COPY_BIT && b->srcAccessMask == VK_ACCESS_2_TRANSFER_WRITE_BIT);
    assert(b->dstStageMask == VK_PIPELINE_STAGE_2_HOST_BIT && b->dstAccessMask == VK_ACCESS_2_HOST_READ_BIT);
    assert(b->buffer == M.storage.buffer[MFB_STAT] && b->offset == report_copy.dstOffset && b->size == report_copy.size);
    barriers++;
}
void rc_vkCmdFillBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkDeviceSize n, uint32_t v) {
    (void)v;
    assert(cb && b == M.storage.buffer[MFB_REC] && (o % 4 == 0) && n);
}
void rc_vkCmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) { (void)cb; (void)bp; (void)p; abort(); }
void rc_vkCmdPushConstants(VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags st, uint32_t o, uint32_t n, const void *v) {
    (void)cb; (void)l; (void)st; (void)o; (void)n; (void)v; abort();
}
void rc_vkCmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) { (void)cb; (void)x; (void)y; (void)z; abort(); }
void rec_push(PFN_vkCmdPushDescriptorSetKHR fn, VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l,
              uint32_t set, uint32_t n, const VkWriteDescriptorSet *w) { (void)fn; (void)cb; (void)bp; (void)l; (void)set; (void)n; (void)w; abort(); }

static void refresh(void) { clock_ns += UINT64_C(1000000000); resource_core_budget_refresh(); }
static void reset(void) {
    assert(vk_meshfb_shutdown() == VK_SUCCESS && !active_buffers);
    resource_core_budget_test_reset();
    stopped = vk_lost = missing_map = missing_push = fail_scan = map_coherent = 0;
    plan_calls = scan_calls = scan_destroys = buffer_attempts = fail_buffer = destroyed = idles = copies = barriers = invalidates = buffer_index = 0;
    memset(reports, 0, sizeof reports);
    telemetry = (RcBudgetSample){.known_mask = (1u << (HOST_GPU + 1)) - 1};
    for (uint32_t i = 0; i <= HOST_GPU; i++) {
        telemetry.total.amount[i] = 8192 * MIB;
        telemetry.free.amount[i] = 4096 * MIB;
    }
    device = (VkCtx){.device = HANDLE(VkDevice,1), .vma = HANDLE(VmaAllocator,2)};
    device.mem_props.memoryTypeCount = 2;
    device.mem_props.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    device.props.limits.maxStorageBufferRange = 128 * MIB;
    device.props.limits.nonCoherentAtomSize = 16;
    idle_result = VK_SUCCESS;
    memset(result, 0, sizeof result);
    refresh();
}

static void joint_and_stats(void) {
    reset();
    VkMeshFbFailure failure;
    telemetry.free.amount[RC_BUDGET_RAM] = 144 * MIB;
    telemetry.free.amount[GPU] = 192 * MIB;
    refresh();
    assert(vk_meshfb_prepare(0,&failure) == VK_MESHFB_PENDING && !plan_calls && !scan_calls);
    assert(vk_meshfb_prepare(1,&failure) == VK_MESHFB_PENDING && plan_calls == 5 && !scan_calls && !buffer_attempts);
    assert(failure.admission == RC_ADMISSION_REFUSED && failure.peak.amount[RC_BUDGET_RAM] == 64 * MIB);
    telemetry.free.amount[RC_BUDGET_RAM] = 4096 * MIB;
    refresh();
    assert(vk_meshfb_prepare(1,&failure) == VK_MESHFB_PENDING && plan_calls == 5 && scan_calls == 1 && !buffer_attempts);
    assert(failure.before.available.amount[GPU] == 128 * MIB && failure.peak.amount[GPU] == 128 * MIB + 112 * MIB / 128 + MESHFB_RECS * REC_BYTES);
    assert(failure.peak.amount[HOST_GPU] == MESHFB_RECS * STAT_BYTES);
    telemetry.free.amount[GPU] = 4096 * MIB;
    refresh();
    fail_buffer = 3;
    assert(vk_meshfb_prepare(1,&failure) == VK_MESHFB_PENDING && !active_buffers && destroyed == 2);
    assert(failure.admission == RC_ADMISSION_NO_RECORDS && failure.child.owner_full && scan_calls == 1 && !scan_destroys);
    assert(vk_meshfb_prepare(0,&failure) == VK_MESHFB_PENDING && scan_calls == 1);
    refresh();
    fail_buffer = buffer_index = 0;
    assert(vk_meshfb_prepare(1,&failure) == VK_MESHFB_READY && plan_calls == 5 && active_buffers == 5);
    assert(vk_meshfb_prepare(0,&failure) == VK_MESHFB_READY && scan_calls == 1);
    assert(vk_meshfb_mesh_words() == 112 * MIB / 4);
    assert(vk_meshfb_buffer(MESHFB_CB_TASK).range == 16 * MIB);
    assert(vk_meshfb_buffer(MESHFB_CB_LIST).range == 112 * MIB / 128);
    VkCommandBuffer cb = HANDLE(VkCommandBuffer,99);
    VkBuffer rec;
    int cmds;
    assert(vk_meshfb_record(cb, VK_NULL_HANDLE, 0, 1, 0, 3, 512, &rec, &cmds) == 0);
    assert(vk_meshfb_note_for_scene(cb, 0, 1) == 2);
    assert(vk_meshfb_record(cb, VK_NULL_HANDLE, 0, 1, 0, 3, 512, &rec, &cmds) == REC_BYTES);
    assert(vk_meshfb_note_for_scene(cb, REC_BYTES, 2) == 2);
    reports[0] = UINT32_MAX;
    result[1].complete(result[1].arg);
    assert(!vk_meshfb_short() && !invalidates);  // The same noncoherent atom still receives scene 2 writes.
    result[2].complete(result[2].arg);
    assert(vk_meshfb_short() == 1 && invalidates == 2);
    assert(vk_meshfb_short() == 1 && invalidates == 2);
    assert(vk_meshfb_note_for_scene(cb, 0, 3) == 2);
    M.next = MESHFB_RECS;
    assert(vk_meshfb_record(cb, VK_NULL_HANDLE, 0, 1, 0, 3, 512, &rec, &cmds) == 0);
    assert(M.reports_lost == 1 && vk_meshfb_short() == 1 && invalidates == 2);
    assert(vk_meshfb_note_for_scene(cb, 0, 4) == 0 && !result[4].arg);
    result[3].cancel(result[3].arg, 0);
    assert(vk_meshfb_note_for_scene(cb, 0, 5) == 2);
    result[5].cancel(result[5].arg, 1);
    assert(vk_meshfb_note_for_scene(cb, 0, 6) == 0 && !result[6].arg);
    assert(vk_meshfb_note_for_scene(cb, REC_BYTES, 7) == 2);
    result[7].complete(result[7].arg);
    // A later completion leaves canceled or ambiguous copies unproved and the shared atom unsafe.
    assert(vk_meshfb_short() == 1 && invalidates == 2);
    idle_result = VK_TIMEOUT;
    assert(vk_meshfb_shutdown() == VK_TIMEOUT && active_buffers == 5 && !scan_destroys && idles == 1);
    vk_lost = 1;
    assert(vk_meshfb_shutdown() == VK_ERROR_DEVICE_LOST && active_buffers == 5 && idles == 1);
    vk_lost = 0;
    idle_result = VK_SUCCESS;
    assert(vk_meshfb_shutdown() == VK_SUCCESS && !active_buffers && scan_destroys == 1 && idles == 2);
    assert(vk_meshfb_shutdown() == VK_SUCCESS && idles == 2);
}

static void failures(void) {
    VkMeshFbFailure failure;
    reset();
    missing_map = 1;
    assert(vk_meshfb_prepare(1,&failure) == VK_MESHFB_TERMINAL && failure.error == VK_ERROR_MEMORY_MAP_FAILED);
    assert(destroyed == 5 && !active_buffers && scan_destroys == 1);
    assert(vk_meshfb_prepare(0,&failure) == VK_MESHFB_TERMINAL && failure.error == VK_ERROR_MEMORY_MAP_FAILED);
    reset();
    fail_scan = 1;
    assert(vk_meshfb_prepare(1,&failure) == VK_MESHFB_TERMINAL && failure.error == VK_ERROR_OUT_OF_DEVICE_MEMORY && !buffer_attempts);
    reset();
    missing_push = 1;
    assert(vk_meshfb_prepare(1,&failure) == VK_MESHFB_UNSUPPORTED && failure.error == VK_ERROR_FEATURE_NOT_PRESENT);
    assert(!scan_calls && !buffer_attempts);
    reset();
    stopped = 1;
    assert(vk_meshfb_prepare(1,&failure) == VK_MESHFB_STOPPED && !plan_calls && !scan_calls && !buffer_attempts);
}
int main(void) { joint_and_stats(); failures(); puts("mesh fallback joint VMA, scan, record visibility and checked shutdown passed"); }

