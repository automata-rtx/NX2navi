from pathlib import Path
import difflib

work = Path(__file__).resolve().parent
root = work.parents[1]
paths = ('runtime/vk_exec.c', 'runtime/vk_exec.h', 'tests/device_pointer_readback_check.py')
original = {p: (root / p).read_text(encoding='utf-8') for p in paths}
files = original.copy()


def edit(path, old, new):
    assert files[path].count(old) == 1, (path, old[:100])
    files[path] = files[path].replace(old, new, 1)


c = paths[0]
edit(c, '''typedef struct {
    VkPreparedStaging stage;
    uint32_t owners;
} DevicePointerReadback;''', '''struct VkExecPointerReadback {
    VkPreparedStaging stage;
    uint32_t owners;
};''')
files[c] = files[c].replace('DevicePointerReadback', 'VkExecPointerReadback')
begin = files[c].index('    VkMemSpanCapture *native = vk_mem_span_capture_retain(capture);', files[c].index('VkSyncProgressResult vk_exec_read_device_pointer('))
end = files[c].index('    VkSyncProgressResult progress = vk_exec_graphics_pool_progress(ex, 0);', begin)
original_record = files[c][begin:end]
edit(c, original_record, '    device_pointer_record_copy(ex, span, capture, readback);\n')
edit(c, 'VkSyncProgressResult vk_exec_read_device_pointer(VkExec *ex, uint64_t address, const VkMemSpan *span,\n',
     '''static void device_pointer_record_copy(VkExec *ex, const VkMemSpan *span, VkMemSpanCapture *capture,
                                       VkExecPointerReadback *readback) {
''' + original_record.replace('sizeof *value', 'sizeof(uint64_t)') + '''}

VkSyncProgressResult vk_exec_read_device_pointer(VkExec *ex, uint64_t address, const VkMemSpan *span,
''')

anchor = 'void vk_exec_resource_handoff(uint64_t fence) {\n'
edit(c, anchor, '''VkResult vk_exec_pointer_phase_prepare(VkExecPointerReadback **out) {
    if (*out) return VK_SUCCESS;
    VkExecPointerReadback *readback = calloc(1, sizeof *readback);
    if (!readback) return VK_ERROR_OUT_OF_HOST_MEMORY;
    readback->owners = 1;
    RcAdmissionVector peak;
    VkResult staged = vk_staging_prepare_plan(sizeof(uint64_t), &readback->stage, &peak);
    if (staged == VK_SUCCESS) staged = vk_staging_prepare_allocate(&readback->stage, NULL, 1);
    if (staged != VK_SUCCESS) device_pointer_readback_drop(readback);
    else *out = readback;
    return staged;
}

void vk_exec_pointer_phase_cancel(VkExecPointerReadback **readback) {
    if (!*readback) return;
    device_pointer_readback_drop(*readback);
    *readback = NULL;
}

VkSyncProgressResult vk_exec_read_device_pointer_phase(VkExec *ex, VkExecPointerReadback **staging,
    const VkMemSpan *span, VkMemSpanCapture *capture, const RcInterval *input, uint32_t input_count,
    const RcRegistryBufferPhaseExtent *task, uint32_t count, RcRegistryPosition read, uint64_t *value) {
    if (vk_sync_stopping() || vk_device_is_lost()) return VK_SYNC_PROGRESS_STOPPED;
    if (!ex || x_cur != ex || rw_chunk || !staging || !*staging || !span || !capture || !span->alloc ||
        !input || !input_count || !task || !count || !value || span->cls != VK_MCLS_DEVICE || (span->offset & 3) ||
        !ex->resource_op || ex->resource_next != ex->resource_op || ex->in_pass || ex->recorded == part_start)
        return VK_SYNC_PROGRESS_UNAVAILABLE;
    group_drain(ex, PW_SPLIT);
    if (vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed()) return VK_SYNC_PROGRESS_STOPPED;
    if (!device_pointer_current(span, capture, input, input_count, read) || !vk_mem_span_record_input(capture, span))
        return VK_SYNC_PROGRESS_UNAVAILABLE;
    VkExecPointerReadback *readback = *staging;
    *staging = NULL;
    device_pointer_record_copy(ex, span, capture, readback);
    VkCommandBuffer tail = VK_NULL_HANDLE;
    VkSyncProgressResult result = vk_sync_progress_split_before(ex, &tail, read.ordinal);
    if (tail) progress_adopt_tail(ex, tail);
    if (result == VK_SYNC_PROGRESS_COMPLETE || result == VK_SYNC_PROGRESS_STOPPED_AFTER_CUT) {
        RcRegistryBufferPhaseOutcome outcome = result == VK_SYNC_PROGRESS_COMPLETE ?
            RC_REGISTRY_BUFFER_PHASE_COMPLETED : RC_REGISTRY_BUFFER_PHASE_POSSIBLY_ISSUED;
        if (rc_registry_buffer_phase_note(rc_registry_runtime(), task, count, read, outcome) != RC_REGISTRY_OK)
            rt_fatal("vk: the submitted task phase lost its exact buffer writer");
    }
    if (result == VK_SYNC_PROGRESS_COMPLETE) {
        VkResult visible = vmaInvalidateAllocation(vk_ctx()->vma, readback->stage.allocation, 0, sizeof *value);
        if (visible != VK_SUCCESS) vk_device_lost_check(visible, "invalidating completed task pointer readback");
        if (visible == VK_SUCCESS && device_pointer_current(span, capture, input, input_count, read) &&
            rc_registry_read_device_buffer_phase(rc_registry_runtime(), input, input_count, task, count, read) == RC_REGISTRY_OK)
            memcpy(value, readback->stage.map, sizeof *value);
        else result = VK_SYNC_PROGRESS_UNAVAILABLE;
        // The private semaphore is the staging lifetime proof even if the operation's tail cannot issue.
        vk_staging_prepare_cancel(&readback->stage);
    }
    device_pointer_readback_drop(readback);
    return result;
}

''' + anchor)

h = paths[1]
edit(h, 'typedef void (*VkExecNativeInputCopyRecord)(uint64_t fence, void *context);\n',
     '''typedef struct VkExecPointerReadback VkExecPointerReadback;
VkResult vk_exec_pointer_phase_prepare(VkExecPointerReadback **);
void vk_exec_pointer_phase_cancel(VkExecPointerReadback **);
VkSyncProgressResult vk_exec_read_device_pointer_phase(VkExec *, VkExecPointerReadback **,
    const VkMemSpan *, VkMemSpanCapture *, const RcInterval *, uint32_t,
    const RcRegistryBufferPhaseExtent *, uint32_t, RcRegistryPosition, uint64_t *);
typedef void (*VkExecNativeInputCopyRecord)(uint64_t fence, void *context);
''')
t = paths[2]
edit(t, "start = text.index('typedef struct {\\n    VkPreparedStaging stage;\\n    uint32_t owners;')",
     "start = text.index('struct VkExecPointerReadback {\\n    VkPreparedStaging stage;\\n    uint32_t owners;')")

for path in paths:
    target = work / 'phase-read' / path
    target.parent.mkdir(exist_ok=True, parents=True)
    target.write_text(files[path], encoding='utf-8', newline='\n')
(work / 'phase-read.patch').write_text(''.join(
    ''.join(difflib.unified_diff(original[p].splitlines(keepends=True),files[p].splitlines(keepends=True),'a/'+p,'b/'+p))
    for p in paths),encoding='utf-8',newline='\n')
