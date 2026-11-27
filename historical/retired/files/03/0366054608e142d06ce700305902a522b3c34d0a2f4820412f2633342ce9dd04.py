"""Tie ordinary guest-visible results to the recorded part that makes them ready."""

from hashlib import sha256
import importlib.util
import json
from pathlib import Path
import sys


HERE = Path(__file__).resolve().parent


def edit(source, before, after):
    if source.count(before) != 1:
        raise ValueError(f'Expected one source anchor: {before[:120]!r}')
    return source.replace(before, after, 1)


def sync(source):
    source = edit(source, '    uint32_t prefix_writers;\n} Pending;', '''    uint32_t prefix_writers;
    TextureEffectPart *result_part;
    int (*result_prefix)(void *);
} Pending;''')
    source = edit(source, 'static void results_run(uint64_t upto);', '''static void results_run(uint64_t upto);
static void results_run_prefix(uint64_t epoch, uint64_t point);
static uint32_t open_result_count;''')
    source = edit(source, '    VkCtx *c = vk_ctx();\n    VkCommandBuffer cb = slots[cur_slot].cb;\n    vk_gpu_passes_part', '''    VkCtx *c = vk_ctx();
    publish_recording_results();
    open_result_count = 0;
    VkCommandBuffer cb = slots[cur_slot].cb;
    vk_gpu_passes_part''')
    source = edit(source, '    if (has_commands || npart_cbs) *tail = split_part(0, through);',
                  '    if (has_commands || npart_cbs || open_result_count) *tail = split_part(0, through);')
    source = edit(source, '''    vk_texture_uses_prefix_complete(point, upload_completed);
    complete_graphics_prefix''', '''    vk_texture_uses_prefix_complete(point, upload_completed);
    results_run_prefix(vk_sync_graphics_queue_epoch(), point);
    complete_graphics_prefix''')
    source = edit(source, '    recording_results.fence = fence;\n', '    recording_results.fence = fence;\n    open_result_count = 0;\n')
    source = edit(source, '    if (!recorded) vk_texture_uses_cancel(fence);',
                  '    if (!recorded && !open_result_count) vk_texture_uses_cancel(fence);')
    source = edit(source, '''static void pending_dispose(Pending p, uint64_t completed, uint64_t handed) {
    if (p.fence <= completed) p.fn(p.arg);
    else if (p.cancel) p.cancel(p.arg, p.fence <= handed);
}''', '''static void pending_dispose(Pending p, uint64_t completed, uint64_t handed) {
    RcRegistryGraphicsStamp stamp;
    const int fate = p.result_part ? vk_texture_effect_part_status(p.result_part, &stamp) : 0;
    if (fate >= 0 && (p.fence <= completed || fate == 2)) p.fn(p.arg);
    else if (p.cancel) p.cancel(p.arg, fate >= 0 && p.fence <= handed);
    if (p.result_part) vk_texture_effect_part_release(p.result_part);
}''')
    start = source.index('void vk_completion_add_result(')
    stop = source.index('// Runs the results queued', start)
    source = source[:start] + '''void vk_completion_add_recorded_result(uint64_t fence, void (*fn)(void *), void (*cancel)(void *, int),
                                       void *arg, int (*prefix)(void *), uint32_t writers) {
    TextureEffectPart *part = prefix && fence == cur_fence && fence == vk_exec_recording_fence() ?
        vk_texture_effect_part_reference(fence) : NULL;
    const Pending result = {.fence = fence, .fn = fn, .arg = arg, .cancel = cancel,
        .result_part = part, .result_prefix = prefix, .prefix_writers = part ? writers : 0};
    if (part) {
        ++open_result_count;
        __atomic_add_fetch(&graphics_prefix_writers, writers, __ATOMIC_RELAXED);
    }
    if (fence && recording_results.fence == fence) {
        recording_results.items[recording_results.n++] = result;
        if (recording_results.n == RESULT_BATCH) publish_recording_results();
        return;
    }
    publish_recording_results();
    plat_mutex_lock(&st_lock);
    pending_push(&rqueue, &rqhead, &rqn, &rqcap, result);
    if (fence <= done) plat_cond_broadcast(&cv_work);
    plat_mutex_unlock(&st_lock);
}

void vk_completion_add_result(uint64_t fence, void (*fn)(void *), void *arg) {
    vk_completion_add_recorded_result(fence, fn, NULL, arg, NULL, 0);
}

// A graphics marker can retire a contiguous result prefix without advancing the guest's scene fence.
// A result that needs further host work, or belongs to any other unproved queue, holds its successors in order.
static void results_run_prefix(uint64_t epoch, uint64_t point) {
    uint64_t writers = 0;
    uint32_t results = 0, canceled = 0;
    plat_mutex_lock(&res_lock);
    plat_mutex_lock(&st_lock);
    while (rqn && !vk_device_is_lost()) {
        const Pending pending = rqueue[rqhead];
        RcRegistryGraphicsStamp stamp;
        if (!pending.result_part) break;
        const int fate = vk_texture_effect_part_status(pending.result_part, &stamp);
        if (fate >= 0 && (fate != 2 || stamp.epoch != epoch || !stamp.point || stamp.point > point)) break;
        plat_mutex_unlock(&st_lock);
        int published = 1;
        if (fate < 0) pending.cancel(pending.arg, 0);
        else published = pending.result_prefix(pending.arg);
        plat_mutex_lock(&st_lock);
        if (!published) break;
        ++rqhead;
        --rqn;
        if (!rqn) rqhead = 0;
        graphics_owned_removed(pending);
        writers += pending.prefix_writers;
        canceled += fate < 0;
        ++results;
        vk_texture_effect_part_release(pending.result_part);
    }
    plat_mutex_unlock(&st_lock);
    plat_mutex_unlock(&res_lock);
    static uint32_t reports;
    if (results && reports < 32 && rt_knob("WRITER_PREFIX_TRACE", "0")) {
        reports++;
        rt_log("resource-core result-prefix epoch=%llu point=%llu results=%u writers=%llu canceled=%u",
               (unsigned long long)epoch, (unsigned long long)point, results, (unsigned long long)writers, canceled);
    }
}

''' + source[stop:]
    return edit(source, '''            items[n++] = rqueue[rqhead++];
            rqn--;''', '''            Pending pending = rqueue[rqhead++];
            graphics_owned_removed(pending);
            items[n++] = pending;
            rqn--;''').replace('''            p.fn(p.arg);
            __atomic_store_n(&cb_late, 0, __ATOMIC_RELAXED);''', '''            RcRegistryGraphicsStamp stamp;
            if (p.result_part && vk_texture_effect_part_status(p.result_part, &stamp) < 0) p.cancel(p.arg, 0);
            else p.fn(p.arg);
            if (p.result_part) vk_texture_effect_part_release(p.result_part);
            __atomic_store_n(&cb_late, 0, __ATOMIC_RELAXED);''', 1)


def effects(source):
    source = edit(source, '''    if (!current || !size || size > UINT64_MAX - address || !intervals || !count || !raw || !mapped) return 0;''',
                '''    if (!current || !size || size > UINT64_MAX - address || !raw || (count && (!intervals || !mapped))) return 0;''').replace(
                '    if (cursor != end) return 0;\n    *raw = compatibility->ticket;',
                '    if (count && cursor != end) return 0;\n    *raw = compatibility->ticket;', 1)
    return source.replace('exact_fill_prefix', 'exact_buffer_prefix').replace(
        'resource_effects_record_fill_part', 'resource_effects_record_buffer_part')


def memory(source):
    anchor = 'void mem_read_release(void) { plat_mutex_unlock_shared(&lock); }'
    return edit(source, anchor, anchor + r'''

// A result recorded against an old mapping must not write its replacement. The early path cannot fault on a lazy
// write-back or a frozen/probed region, since the replay thread still owns the recording and the result queue.
int mem_cpu_result_write_hold(uint64_t address, uint64_t size, uint64_t mapping, int early) {
    if (!mapping || !size || address >= RT_ADDRESS_LIMIT || size > RT_ADDRESS_LIMIT - address) return -1;
    const uint64_t end = address + size;
    plat_mutex_lock_shared(&lock);
    if (!mem_mapping_range_unchanged(address, size, mapping)) goto invalid;
    for (uint64_t at = address; at < end;) {
        RtMemoryInfo region;
        query_locked(at, &region);
        if (region.perm != PERM_RW || region.state == ST_FREE || region.state == ST_INACCESSIBLE ||
            region.base + region.size <= at) goto invalid;
        at = region.base + region.size;
    }
    if (!early) return 1;
    if (!plat_mutex_trylock(&frz_lock)) goto blocked;
    for (uint64_t region = address >> FRZ_SHIFT; region <= (end - 1) >> FRZ_SHIFT; ++region)
        if (prb[region] || frz[region] || lzr[region]) goto protected;
    uint64_t native_end;
    if (plat_mem_state(address, end, &native_end) == PLAT_PROT_RW && native_end >= end) return 1;
protected:
    plat_mutex_unlock(&frz_lock);
blocked:
    plat_mutex_unlock_shared(&lock);
    return 0;
invalid:
    plat_mutex_unlock_shared(&lock);
    return -1;
}

void mem_cpu_result_write_unlock_protection(int early) {
    if (early) plat_mutex_unlock(&frz_lock);
}
''')


def draw(source):
    source = edit(source, '''    vkCmdCopyBuffer(ex->cb, b, sp.buffer, 1, &cp);
    commit_recorded_writes(ex);''', '''    vkCmdCopyBuffer(ex->cb, b, sp.buffer, 1, &cp);
    vk_exec_graphics_effect_emitted(ex);
    commit_recorded_writes(ex);''')
    return edit(source, '            if (d->opcode == OP_CLEAR_BUF) resource_effects_record_fill_part(d->commands);',
                '            if (d->opcode == OP_CLEAR_BUF || d->opcode == OP_UPDATE_UB)\n'
                '                resource_effects_record_buffer_part(d->commands);')


def named_header(source):
    return edit(source, 'void vk_completion_add_result(uint64_t fence, void (*fn)(void *), void *arg);',
                '''void vk_completion_add_result(uint64_t fence, void (*fn)(void *), void *arg);
void vk_completion_add_recorded_result(uint64_t fence, void (*complete)(void *), void (*cancel)(void *, int),
                                       void *owner, int (*prefix)(void *), uint32_t writers);''')


def texture_uses(source):
    old = '''    if (batch->effect_part)
        __atomic_store_n(&batch->effect_part->handover, TEXTURE_BATCH_ABANDONED, __ATOMIC_RELEASE);'''
    helper = 'static void effect_part_abandon(TextureUseBatch *batch) {\n' + old + '\n}\n'
    source = edit(source, old, '    effect_part_abandon(batch);')
    source = edit(source, 'void vk_texture_uses_abandon(TextureUseBatch *batch) {',
                  helper + '\nvoid vk_texture_uses_abandon(TextureUseBatch *batch) {')
    for function in ('vk_texture_uses_cancel(', 'vk_texture_uses_cancel_unsubmitted(', 'vk_texture_uses_shutdown('):
        at = source.index('void ' + function)
        cancel = source.index('texture_use_nodes_cancel(batch->head);', at)
        line_start = source.rfind('\n', at, cancel) + 1
        whitespace = source[line_start:cancel]
        source = source[:line_start] + whitespace + 'effect_part_abandon(batch);\n' + source[line_start:]
    return source


def compose(base, target, xfer):
    transforms = {'vk_sync.c': sync, 'resource_command_effects.c': effects, 'memory.c': memory,
                  'resource_command_effects.h': lambda s: edit(s, 'resource_effects_record_fill_part',
                                                              'resource_effects_record_buffer_part'),
                  'vk_exec_draw.c': draw, 'vk_exec_xfer.c': xfer, 'vk.h': named_header,
                  'vk_texture_uses.h': texture_uses}
    runtime = target / 'runtime'
    runtime.mkdir(parents=True, exist_ok=True)
    manifest = {}
    for name, transform in transforms.items():
        before = (base / name).read_bytes()
        after = transform(before.decode()).encode()
        (runtime / name).write_bytes(after)
        manifest[f'runtime/{name}'] = {'before': sha256(before).hexdigest(), 'after': sha256(after).hexdigest()}
    (target / 'composition-manifest.json').write_text(json.dumps({'files': manifest}, indent=2) + '\n')


if __name__ == '__main__':
    spec = importlib.util.spec_from_file_location('result_xfer', HERE / 'compose_result_xfer.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    compose(Path(sys.argv[1]), Path(sys.argv[2]), module.xfer)
