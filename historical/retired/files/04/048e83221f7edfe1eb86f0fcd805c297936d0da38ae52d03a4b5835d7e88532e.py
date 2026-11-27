from pathlib import Path
import difflib

work = Path(__file__).resolve().parent
path = 'runtime/vk_exec_draw.c'
original = (work / 'edit' / path).read_text(encoding='utf-8')
draw = original


def edit(old, new, count=1):
    global draw
    assert draw.count(old) == count, (draw.count(old), old[:100])
    draw = draw.replace(old, new)


edit('''    p_bind_buf binding;
    int prepared;
    EffectStorageCapture output;
} DeviceStoragePointer;''', '''    p_bind_buf binding;
    int prepared, task_input;
    EffectStorageCapture output;
} DeviceStoragePointer;''')

edit('''struct EffectDeclaration {
    ResourceCommandEffects *commands;
    VkExecStoragePhase *storage_phase;
''', '''struct EffectDeclaration {
    ResourceCommandEffects *commands;
    VkExecStoragePhase *storage_phase;
    EffectStorageCapture *mfb_task_buffer;
''')

anchor = '''static VkDescriptorBufferInfo ssbo_info(VkExec *ex, int st, const GfxShaderRes *r, int written) {
    VkDescriptorBufferInfo captured;
'''
edit(anchor, '''static int mfb_task_buffer_descriptor(VkExec *ex, int stage, const GfxShaderRes *resource, int written,
                                       VkDescriptorBufferInfo *out) {
    EffectDeclaration *effect = effect_current;
    EffectStorageCapture *buffer = effect ? effect->mfb_task_buffer : NULL;
    if (!buffer || stage != NVN_STAGE_TASK || resource != buffer->resource) return 0;
    if (!written || effect->position.scene != ex->fence || effect->position.ordinal != ex->resource_op * 2 + 1 ||
        !vk_mem_span_capture_current(buffer->native, &buffer->span)) goto invalid;
    if (!buffer->recorded) {
        VkMemSpanCapture *use = vk_mem_span_capture_retain(buffer->native);
        if (!use || !vk_mem_span_record_input(use, &buffer->span)) {
            vk_mem_span_capture_release(&use);
            goto invalid;
        }
        vk_exec_record_native_input_provider(ex, &use);
        note_buffer_written(ex, buffer->addr, buffer->authority_size, &buffer->span, 0, buffer->mapped, buffer->mapped_count);
        vk_mem_gpu_wrote_shader(&buffer->span, buffer->authority_size);
        vk_usnap_drop(buffer->addr, buffer->authority_size);
        buffer->recorded = 1;
    }
    *out = buffer->descriptor;
    return 1;

invalid:
    vk_exec_required_graphics_unavailable(ex, effect->opcode, "selected task pointer writer changed");
    *out = (VkDescriptorBufferInfo){0};
    return 1;
}

''' + anchor + '    if (mfb_task_buffer_descriptor(ex, st, r, written, &captured)) return captured;\n')

edit('''    if (!pointer || !pointer->output.native) return 0;
    const EffectStorageCapture *output = &pointer->output;''', '''    if (!pointer) return 0;
    if (!pointer->prepared) {
        vk_exec_required_graphics_unavailable(ex, effect->opcode, "transformed pointer phase has not completed");
        *out = (VkDescriptorBufferInfo){0};
        return 1;
    }
    if (!pointer->output.native) return 0;
    const EffectStorageCapture *output = &pointer->output;''')

edit('''    int exact_inputs=buffer_scratch || pool_inputs || compare || graphics_samples_active() || storage_phase_current ||
''', '''    int exact_inputs=buffer_scratch || pool_inputs || compare || graphics_samples_active() || storage_phase_current ||
        (effect_current && effect_current->pointer_sources_borrowed && effect_current->pointer_count) ||
''')

edit('''    MfbFinalMode final_mode;
    int final_disabled, uncertain_phase_writes;
} MfbDraw;
''', '''    MfbFinalMode final_mode;
    int final_disabled, uncertain_phase_writes;
    EffectStorageCapture task_buffer;
    RcRegistryBufferPhaseExtent *task_effects;
    VkExecPointerReadback *task_readback;
} MfbDraw;

static void mfb_task_pointer_release(MfbDraw *mfb) {
    vk_mem_span_capture_release(&mfb->task_buffer.native);
    free(mfb->task_buffer.mapped);
    free(mfb->task_effects);
    vk_exec_pointer_phase_cancel(&mfb->task_readback);
}
''')

edit('''        free(draw->fallback);
        draw->fallback = NULL;''', '''        mfb_task_pointer_release(draw->fallback);
        free(draw->fallback);
        draw->fallback = NULL;''', 2)
edit('''    if (!device_shader_pointers_current(draw->pointer_sources, draw->pointer_count))
        graphics_device_pointers_release(draw);''', '''    if ((draw->fallback && draw->fallback->task_buffer.native) ||
        !device_shader_pointers_current(draw->pointer_sources, draw->pointer_count))
        graphics_device_pointers_release(draw);''')

edit('        if (!draw->pointer_sources[i].prepared) return 1;\n',
     '        if (!draw->pointer_sources[i].prepared && !draw->pointer_sources[i].task_input) return 1;\n')
edit('        if (pointer->prepared) continue;\n', '        if (pointer->prepared || pointer->task_input) continue;\n')

edit('static int mfb_selected_compute_writes_known(const MfbPhaseUse *phase);',
     'static int mfb_selected_compute_writes_known(const MfbPhaseUse *phase, const EffectStorageCapture *external);')
edit('''        const DeviceStoragePointer *pointer = &draw->pointer_sources[i];
        const uint32_t prior_count''', '''        const DeviceStoragePointer *pointer = &draw->pointer_sources[i];
        if (pointer->task_input) continue;
        const uint32_t prior_count''')
edit('mfb_selected_compute_writes_known(selected[p])', 'mfb_selected_compute_writes_known(selected[p], NULL)')

anchor = 'static VkExecGraphicsResult mfb_device_pointers_prepare(VkExec *ex, VkExecGraphicsDraw *draw, int early_final) {\n'
edit(anchor, (work/'task-pointer-prepare.c').read_text(encoding='utf-8') + '\n' + anchor)
edit('''    if (!mfb_pointer_predecessors_disjoint(draw, 0)) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    VkExecGraphicsResult ready = graphics_required_device_inputs(ex, draw);''', '''    if (!mfb_pointer_predecessors_disjoint(draw, 0)) {
        VkExecGraphicsResult phase = mfb_task_pointer_prepare(ex, draw, early_final);
        if (phase != VK_EXEC_GRAPHICS_READY) return phase;
    }
    VkExecGraphicsResult ready = graphics_required_device_inputs(ex, draw);''')

edit('''    if (mfb->final_mode) return 1;
    if (!draw->pass''', '''    if (mfb->task_buffer.native && (!mfb->task_readback || !mfb->task_effects ||
        !vk_mem_span_capture_current(mfb->task_buffer.native, &mfb->task_buffer.span) ||
        !mfb_task_table_covers(&mfb->task_buffer, &draw->pointer_sources[0]))) return 0;
    if (mfb->final_mode) return 1;
    if (!draw->pass''')

anchor = 'static void mfb_draw(VkExec *ex, uint32_t count, const void *payload, int indirect) {\n'
edit(anchor, '''static uint32_t mfb_pointer_phase_count;

uint32_t vk_exec_probe_mfb_pointer_phases(void) {
    return __atomic_load_n(&mfb_pointer_phase_count, __ATOMIC_RELAXED);
}

static int mfb_task_pointer_complete(VkExec *ex, VkExecGraphicsDraw *draw) {
    MfbDraw *mfb = draw->fallback;
    if (!mfb->task_buffer.native) return 1;
    DeviceStoragePointer *pointer = &draw->pointer_sources[0];
    if (!mfb->task_buffer.recorded || !pointer->task_input || pointer->prepared ||
        !mfb_task_table_covers(&mfb->task_buffer, pointer)) return 0;
    VkSyncProgressResult result = vk_exec_read_device_pointer_phase(ex, &mfb->task_readback, &pointer->span,
        pointer->capture, pointer->ranges, pointer->count, mfb->task_effects, mfb->task_buffer.mapped_count,
        pointer->read, &pointer->value);
    if (result != VK_SYNC_PROGRESS_COMPLETE || !pointer->value ||
        (pointer->value & (LIM.sbo_align - 1)) || !effect_storage_capture_span(pointer->resource,
        pointer->value, 0, VK_MEM_MIRROR_EXISTING, &pointer->output)) return 0;
    pointer->prepared = 1;
    mfb->selected_cb = ex->cb;
    __atomic_fetch_add(&mfb_pointer_phase_count, 1, __ATOMIC_RELAXED);
    return 1;
}

''' + anchor)
edit('''        if (!mfb_dispatch(ex, opcode, &mfb->task, draw->pool_grant, draw->storage, 0, NVN_STAGE_TASK, rec, at, 0)) goto failed;
        vk_exec_barrier(ex);''', '''        if (!mfb_dispatch(ex, opcode, &mfb->task, draw->pool_grant, draw->storage, 0, NVN_STAGE_TASK, rec, at, 0)) goto failed;
        failure = "transformed task pointer readback unavailable after native issuance";
        if (!mfb_task_pointer_complete(ex, draw)) goto failed;
        vk_exec_barrier(ex);''')

edit('static int mfb_selected_compute_writes_known(const MfbPhaseUse *phase) {',
     'static int mfb_selected_compute_writes_known(const MfbPhaseUse *phase, const EffectStorageCapture *external) {')
edit('''        if (!private) {
            if (r->flags & 1) return 0;
            continue;
        }
''', '''        if (!private) {
            if ((r->flags & 1) && (!external || external->resource != r)) return 0;
            continue;
        }
''')
edit('''    return mfb_selected_compute_writes_known(&mfb->task) && mfb_selected_compute_writes_known(&mfb->mesh) &&
        mfb_phase_guest_writes_known(mfb->ts, mfb->task.info, draw->storage, 0) &&''', '''    const EffectStorageCapture *task = mfb->task_buffer.native ? &mfb->task_buffer : NULL;
    return mfb_selected_compute_writes_known(&mfb->task, task) && mfb_selected_compute_writes_known(&mfb->mesh, NULL) &&
        (task ? task->resource == mfb_task_table_binding(mfb) :
                mfb_phase_guest_writes_known(mfb->ts, mfb->task.info, draw->storage, 0)) &&''')

edit('''            if (mfb) {
                int known = mfb_guest_writes_known(graphics_current);
                if (!known) {''', '''            if (mfb) {
                int known = mfb_guest_writes_known(graphics_current);
                if (mfb->task_buffer.native) {
                    EffectStorageCapture *task = &graphics_current->fallback->task_buffer;
                    if (known && resource_effects_add_buffer_phase(d->commands, task->mapped, task->mapped_count,
                            mfb->task_effects) == RC_REGISTRY_OK) d->mfb_task_buffer = task;
                    else vk_exec_required_graphics_unavailable(ex, opcode, "transformed task pointer writer declaration unavailable");
                }
                if (!known) {''')

out = work / 'phase-draw' / path
out.parent.mkdir(exist_ok=True, parents=True)
out.write_text(draw, encoding='utf-8', newline='\n')
(work / 'phase-draw.patch').write_text(''.join(difflib.unified_diff(
    original.splitlines(keepends=True), draw.splitlines(keepends=True), 'a/'+path, 'b/'+path)),
    encoding='utf-8',newline='\n')
