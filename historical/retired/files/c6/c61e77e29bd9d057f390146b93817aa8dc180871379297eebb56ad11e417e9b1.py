from hashlib import sha256
from difflib import unified_diff
from pathlib import Path
from zipfile import ZipFile
import json

checkpoints = Path('D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints')
archive = checkpoints/'next-joint-foundation-native'/'source-checkpoint.zip'
stage = Path('build/private-mfb-disjoint/pass-tail')
stage.mkdir(parents=True, exist_ok=True)
edits = {
    'runtime/vk_exec.c': [
        (
'''VkSyncProgressResult vk_exec_read_device_pointer_phase(VkExec *ex, VkExecPointerReadback **staging,
    const VkMemSpan *span, VkMemSpanCapture *capture, const RcInterval *input, uint32_t input_count,
    const RcRegistryBufferPhaseExtent *task, uint32_t count, RcRegistryPosition read, uint64_t *value) {''',
'''// Only the in-order phase split below can move this unopened, post-barrier receipt to a new recorder.
static int graphics_pass_adopt_task_tail(VkExec *ex, VkExecGraphicsPass *pass, VkCommandBuffer prefix,
                                         VkCommandBuffer tail) {
    if (!tail || tail == prefix || ex->cb != tail || pass->barrier_cb != prefix ||
        pass->hook_cb || pass->shape.in_pass || ex->in_pass) return 0;
    pass->barrier_cb = tail;
    if (vk_exec_graphics_pass_current(ex, pass)) return 1;
    pass->barrier_cb = prefix;
    return 0;
}

VkSyncProgressResult vk_exec_read_device_pointer_phase(VkExec *ex, VkExecPointerReadback **staging,
    const VkMemSpan *span, VkMemSpanCapture *capture, const RcInterval *input, uint32_t input_count,
    const RcRegistryBufferPhaseExtent *task, uint32_t count, RcRegistryPosition read, uint64_t *value,
    VkExecGraphicsPass *pass) {'''
        ),
        (
'''    if (!device_pointer_current(span, capture, input, input_count, read) || !vk_mem_span_record_input(capture, span))
        return VK_SYNC_PROGRESS_UNAVAILABLE;
    VkExecPointerReadback *readback = *staging;''',
'''    const VkCommandBuffer prefix = ex->cb;
    if (!pass || !prefix || pass->barrier_cb != prefix || pass->hook_cb || pass->shape.in_pass ||
        !vk_exec_graphics_pass_current(ex, pass) || !device_pointer_current(span, capture, input, input_count, read) ||
        !vk_mem_span_record_input(capture, span)) return VK_SYNC_PROGRESS_UNAVAILABLE;
    VkExecPointerReadback *readback = *staging;'''
        ),
        (
'''        if (visible == VK_SUCCESS && device_pointer_current(span, capture, input, input_count, read) &&
            rc_registry_read_device_buffer_phase(rc_registry_runtime(), input, input_count, task, count, read) == RC_REGISTRY_OK)
            memcpy(value, readback->stage.map, sizeof *value);''',
'''        // Keep the exact target loans/feedback shape. Activation records fresh attachment barriers and LOAD
        // on this tail; no pass was started there as part of this pointer copy.
        if (visible == VK_SUCCESS && device_pointer_current(span, capture, input, input_count, read) &&
            rc_registry_read_device_buffer_phase(rc_registry_runtime(), input, input_count, task, count, read) == RC_REGISTRY_OK &&
            graphics_pass_adopt_task_tail(ex, pass, prefix, tail))
            memcpy(value, readback->stage.map, sizeof *value);'''
        ),
    ],
    'runtime/vk_exec.h': [
        (
'''    const RcRegistryBufferPhaseExtent *, uint32_t, RcRegistryPosition, uint64_t *);
typedef void (*VkExecNativeInputCopyRecord)''',
'''    const RcRegistryBufferPhaseExtent *, uint32_t, RcRegistryPosition, uint64_t *, VkExecGraphicsPass *);
typedef void (*VkExecNativeInputCopyRecord)'''
        ),
    ],
    'runtime/vk_exec_draw.c': [
        (
'''        pointer->capture, pointer->ranges, pointer->count, mfb->task_effects, mfb->task_buffer.mapped_count,
        pointer->read, &pointer->value);''',
'''        pointer->capture, pointer->ranges, pointer->count, mfb->task_effects, mfb->task_buffer.mapped_count,
        pointer->read, &pointer->value, draw->pass);'''
        ),
    ],
}

def gather(base, name):
    before = base(name).decode()
    after = before
    for old, new in edits[name]:
        assert after.count(old) == 1, name
        after = after.replace(old, new)
    return before, after

def emit(base, tag):
    digest = {}
    diff = []
    for name in edits:
        before, after = gather(base, name)
        digest[name] = [sha256(s.encode()).hexdigest() for s in (before, after)]
        path = stage/tag/name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(after.encode())
        diff.extend(unified_diff(before.splitlines(keepends=True), after.splitlines(keepends=True), 'a/'+name, 'b/'+name))
    patch = stage/f'{tag}.patch'
    patch.write_bytes(''.join(diff).encode())
    digest['patch'] = sha256(patch.read_bytes()).hexdigest()
    return digest

with ZipFile(archive) as z:
    info = {'exact-661be258': emit(lambda p: z.read('worktree/'+p), 'exact-661be258'),
            'live-review': emit(lambda p: Path(p).read_bytes(), 'live-review')}
(stage/'hashes.json').write_text(json.dumps(info, indent=2)+'\n')
print(json.dumps(info, indent=2))
