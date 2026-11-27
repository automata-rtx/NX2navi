from pathlib import Path
import difflib
base=Path('build/private-native-storage-pointer')
patch=[]

def once(s,a,b):
 assert s.count(a)==1,(s.count(a),a[:145]);return s.replace(a,b,1)
def api(s):
 a='RcRegistryResult rc_registry_read_range_at(RcRegistry *, RcSourceRange, RcRegistryPosition);'
 return once(s,a,a+'''
// The caller retains an actual single device-memory buffer whose canonical backing owns these byte ranges.
// Earlier ordered buffer producers can supply native bytes without establishing CPU visibility.
RcRegistryResult rc_registry_read_device_buffer_at(RcRegistry *, const RcInterval *, uint32_t count,
                                                   RcRegistryPosition);''')
def registry(s):
 a='static uint32_t gpu_capture_range('
 i=s.index(a)
 return s[:i]+'''static int device_buffer_read_blocker(RcRegistry *r, uint32_t index, void *data) {
    const Writer *writer = &r->writers[index];
    const RcRegistryPosition *read = data;
    if (writer->state == WRITE_PENDING && rc_registry_position_valid(writer->position) &&
        rc_registry_position_compare(writer->position, *read) > 0) return 0;
    // A native copy sees ordered writes to this very allocation, including completed device-only writes.
    // Unknown ranges, image ownership and unpositioned/mixed effects do not identify that provider.
    return writer->guard || writer->unordered || writer->state == WRITE_HOLD ||
        writer->kinds != (1u << RC_REGISTRY_BUFFER) ||
        !rc_registry_position_valid(writer->visibility_latest) ||
        rc_registry_position_compare(writer->visibility_latest, *read) >= 0;
}

RcRegistryResult rc_registry_read_device_buffer_at(RcRegistry *r, const RcInterval *ranges, uint32_t count,
                                                   RcRegistryPosition read) {
    if (!r || !ranges || !count || !rc_registry_position_valid(read)) return RC_REGISTRY_INVALID;
    for (uint32_t i = 0; i < count; i++)
        if (!rc_range_valid(ranges[i].range) || !ranges[i].mapping || ranges[i].range.backing == RC_GUEST_COMPATIBILITY_BACKING)
            return RC_REGISTRY_INVALID;
    lock_registry(r);
    RcRegistryResult result = RC_REGISTRY_OK;
    if (r->stats.fail_closed || !read_position_open(r, read)) result = RC_REGISTRY_BLOCKED;
    for (uint32_t i = 0; i < count && result == RC_REGISTRY_OK; i++)
        if (authority_overlaps(r, ranges[i].range, device_buffer_read_blocker, &read)) result = RC_REGISTRY_BLOCKED;
    unlock_registry(r);
    return result;
}

'''+s[i:]

def exec_h(s):
 a='int vk_exec_recording_failed(void);'
 if s.count(a)!=1:
  a='VkMemMirrorInputPolicy vk_exec_mirror_input_policy(const VkExec *, int ordered);'
 return once(s,a,a+'''
VkSyncProgressResult vk_exec_read_device_pointer(VkExec *, uint64_t address, const VkMemSpan *, VkMemSpanCapture *,
                                                 const RcInterval *, uint32_t count, RcRegistryPosition read, uint64_t *value);''')

def exec_c(s):
 a='VkMemMirrorInputPolicy vk_exec_mirror_input_policy(const VkExec *ex, int ordered) {'
 i=s.index(a)
 return s[:i]+'''typedef struct {
    VkPreparedStaging stage;
    uint32_t owners;
} DevicePointerReadback;

static void device_pointer_readback_drop(void *arg) {
    DevicePointerReadback *readback = arg;
    if (__atomic_sub_fetch(&readback->owners, 1, __ATOMIC_ACQ_REL)) return;
    vk_staging_prepare_cancel(&readback->stage);
    free(readback);
}

static void device_pointer_readback_cancel(void *arg, int may_have_executed) {
    (void)may_have_executed; // VkSync retains uncertain handed owners until actual completion or idle.
    device_pointer_readback_drop(arg);
}

static int device_pointer_current(const VkMemSpan *span, const VkMemSpanCapture *capture,
                                  const RcInterval *ranges, uint32_t count, RcRegistryPosition read) {
    return !rc_registry_position_compare(read, vk_exec_resource_position()) &&
        vk_mem_span_capture_current(capture, span) &&
        rc_registry_read_device_buffer_at(rc_registry_runtime(), ranges, count, read) == RC_REGISTRY_OK;
}

VkSyncProgressResult vk_exec_read_device_pointer(VkExec *ex, uint64_t address, const VkMemSpan *span,
                                                 VkMemSpanCapture *capture, const RcInterval *ranges, uint32_t count,
                                                 RcRegistryPosition read, uint64_t *value) {
    if (vk_sync_stopping() || vk_device_is_lost()) return VK_SYNC_PROGRESS_STOPPED;
    if (!ex || x_cur != ex || rw_chunk || !value || !span || !capture || !span->alloc || !ranges || !count ||
        span->cls != VK_MCLS_DEVICE || !nvn_gpu_only(address) || (span->offset & 3) ||
        !rc_registry_provisional_read_current(rc_registry_runtime(), read)) return VK_SYNC_PROGRESS_UNAVAILABLE;
    group_drain(ex, PW_OP);
    if (vk_exec_recording_failed()) return VK_SYNC_PROGRESS_STOPPED;
    if (!device_pointer_current(span, capture, ranges, count, read)) return VK_SYNC_PROGRESS_UNAVAILABLE;
    DevicePointerReadback *readback = calloc(1, sizeof *readback);
    if (!readback) return VK_SYNC_PROGRESS_UNAVAILABLE;
    readback->owners = 1;
    RcAdmissionVector peak;
    VkResult staged = vk_staging_prepare_plan(sizeof *value, &readback->stage, &peak);
    if (staged == VK_SUCCESS) staged = vk_staging_prepare_allocate(&readback->stage, NULL, 1);
    if (staged == VK_NOT_READY || staged == VK_ERROR_OUT_OF_DEVICE_MEMORY || staged == VK_ERROR_OUT_OF_HOST_MEMORY) {
        uint64_t supplier = vk_staging_prepare_supplier(sizeof *value, 0);
        if (supplier && vk_staging_prepare_wait(supplier) && device_pointer_current(span, capture, ranges, count, read)) {
            vk_staging_prepare_cancel(&readback->stage);
            staged = vk_staging_prepare_plan(sizeof *value, &readback->stage, &peak);
            if (staged == VK_SUCCESS) staged = vk_staging_prepare_allocate(&readback->stage, NULL, 1);
        }
    }
    if (staged != VK_SUCCESS || !device_pointer_current(span, capture, ranges, count, read)) {
        if (staged == VK_ERROR_DEVICE_LOST) vk_device_lost_check(staged, "preparing ordered storage pointer readback");
        device_pointer_readback_drop(readback);
        return vk_sync_stopping() || vk_device_is_lost() ? VK_SYNC_PROGRESS_STOPPED : VK_SYNC_PROGRESS_UNAVAILABLE;
    }
    vk_exec_pass_end(ex);
    if (vk_exec_recording_failed() || !device_pointer_current(span, capture, ranges, count, read) ||
        !vk_mem_span_record_input(capture, span)) {
        device_pointer_readback_drop(readback);
        return vk_exec_recording_failed() ? VK_SYNC_PROGRESS_STOPPED : VK_SYNC_PROGRESS_UNAVAILABLE;
    }
    VkMemSpanCapture *native = vk_mem_span_capture_retain(capture);
    vk_exec_record_native_input_provider(ex, &native);
    readback->owners++;
    vk_completion_add_owned(ex->fence, device_pointer_readback_drop, device_pointer_readback_cancel, readback);
    vk_exec_barrier(ex);
    VkBufferCopy copy = {span->offset, 0, sizeof *value};
    vkCmdCopyBuffer(ex->cb, span->buffer, readback->stage.buffer, 1, &copy);
    VkBufferMemoryBarrier2 host = {.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask=VK_PIPELINE_STAGE_2_COPY_BIT, .srcAccessMask=VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask=VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask=VK_ACCESS_2_HOST_READ_BIT,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .buffer=readback->stage.buffer, .size=sizeof *value};
    VkDependencyInfo dependency = {.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .bufferMemoryBarrierCount=1, .pBufferMemoryBarriers=&host};
    vkCmdPipelineBarrier2(ex->cb, &dependency);
    ex->recorded++;
    VkSyncProgressResult progress = vk_exec_graphics_pool_progress(ex, 0);
    if (progress == VK_SYNC_PROGRESS_COMPLETE) {
        VkResult visible = vmaInvalidateAllocation(vk_ctx()->vma, readback->stage.allocation, 0, sizeof *value);
        uint64_t decoded = 0;
        if (visible == VK_SUCCESS) memcpy(&decoded, readback->stage.map, sizeof decoded);
        else vk_device_lost_check(visible, "invalidating ordered storage pointer readback");
        if (visible == VK_SUCCESS && device_pointer_current(span, capture, ranges, count, read)) *value = decoded;
        else progress = VK_SYNC_PROGRESS_UNAVAILABLE;
        // Actual native prefix completion covers the copy independently of the scene's eventual final fence.
        vk_staging_prepare_cancel(&readback->stage);
    }
    device_pointer_readback_drop(readback);
    return progress;
}

'''+s[i:]

def edit(name,fn):
 p=Path(name);a=p.read_text();b=fn(a);assert a!=b
 q=base/p;q.parent.mkdir(parents=True,exist_ok=True);q.write_text(b,encoding='utf-8')
 patch.extend(difflib.unified_diff(a.splitlines(keepends=True),b.splitlines(keepends=True),'a/'+name,'b/'+name))
edit('runtime/resource_core_registry.h',api)
edit('runtime/resource_core_registry.c',registry)
edit('runtime/vk_exec.h',exec_h)
edit('runtime/vk_exec.c',exec_c)
(base/'scalar.patch').write_bytes(''.join(patch).encode())
