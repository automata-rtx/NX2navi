from pathlib import Path
import difflib

work = Path(__file__).resolve().parent
root = work.parents[1]
paths = ('runtime/vk.h', 'runtime/vk_texture.c', 'runtime/vk_exec_draw.c')
original = {p: (root / p).read_text(encoding='utf-8') for p in paths}
files = original.copy()


def edit(path, old, new):
    assert files[path].count(old) == 1, (path, old[:100])
    files[path] = files[path].replace(old, new, 1)


edit('runtime/vk.h', 'int vk_texture_write_plan_disjoint_pin(const VkTextureWritePlan *, const VkPinnedTextureWrite *);\n',
     '''int vk_texture_write_plan_disjoint_pin(const VkTextureWritePlan *, const VkPinnedTextureWrite *);
// Compare one selected private writer's full canonical coverage with an exact retained native buffer input.
int vk_texture_write_disjoint_input(const VkTextureWriteTarget *, const VkPinnedTextureWrite *, const RcInterval *, uint32_t);
''')

edit('runtime/vk_texture.c', 'VkResult vk_texture_write_plan_allocate(const VkTextureWritePlan *plan, RcVmaDependency *dependency) {\n',
     '''int vk_texture_write_disjoint_input(const VkTextureWriteTarget *target, const VkPinnedTextureWrite *pin,
                                    const RcInterval *input, uint32_t input_count) {
    if ((target != NULL) == (pin != NULL) || !input || !input_count) return 0;
    lock();
    const Tex *entry = NULL;
    if (target && write_target_current_locked(target)) entry = target->entry;
    if (pin && pin->pin && vk_texture_pinned_write_matches_locked(pin, pin->image))
        entry = nvn_texture_pin_attachment(pin->pin);
    uint32_t count = 0;
    const RcInterval *written = NULL;
    if (entry && !entry->bound_to && !entry->image_device_count && entry->image_host_backing &&
        mem_backing_current(entry->image_host_backing)) written = image_backing_intervals(entry, &count);
    int disjoint = written && count;
    for (uint32_t i = 0; disjoint && i < count; ++i)
        for (uint32_t j = 0; disjoint && j < input_count; ++j)
            disjoint = !rc_range_overlap(written[i].range, input[j].range);
    unlock();
    return disjoint;
}

VkResult vk_texture_write_plan_allocate(const VkTextureWritePlan *plan, RcVmaDependency *dependency) {
''')

draw = 'runtime/vk_exec_draw.c'
edit(draw, '    DEVICE_POINTER_TRANSFORM_READONLY,\n    DEVICE_POINTER_PHASE_DEPENDENT,\n',
     '    DEVICE_POINTER_TRANSFORM_READONLY,\n')

start = 'static VkExecGraphicsResult mfb_device_pointers_prepare(VkExec *ex, VkExecGraphicsDraw *draw, int early_final) {\n'
edit(draw, start,
     '''static int mfb_phase_guest_writes_known(const GfxShader *, const VkPipeInfo *, const VkExecStoragePhase *, uint32_t);
static int mfb_selected_compute_writes_known(const MfbPhaseUse *phase);

static VkExecGraphicsResult mfb_storage_phase_ready(VkExec *ex, VkExecGraphicsDraw *draw, int early_final) {
    const MfbDraw *mfb = draw->fallback;
    VkExecStoragePhaseInput storage[] = {
        {.info = mfb->task.info, .stage_override = NVN_STAGE_TASK},
        {.info = mfb->mesh.info, .stage_override = NVN_STAGE_MESH},
        {.info = early_final ? draw->use.info : NULL},
    };
    VkExecGraphicsResult result = vk_exec_storage_phase_prepare(ex, draw->opcode, storage,
        mfb->final_mode != MFB_FINAL_EXACT && !mfb->final_disabled ? 2 : 3, 1, &draw->storage);
    return result == VK_EXEC_GRAPHICS_COMPAT ? VK_EXEC_GRAPHICS_UNAVAILABLE : result;
}

static int mfb_pointer_input_disjoint(const VkExecStoragePhase *storage, uint32_t preceding,
                                      const RcInterval *input, uint32_t input_count) {
    if (!storage || preceding >= storage->count) return 0;
    const StoragePhaseUse *phase = &storage->phases[preceding];
    for (uint32_t i = phase->first; i < phase->end; ++i) {
        const EffectImageCapture *image = &storage->bindings.images[i];
        if (!image->written) continue;
        const VkPinnedTextureWrite *pin = image->pinned.pin ? &image->pinned : NULL;
        if (!vk_texture_write_disjoint_input(image->write_target, pin, input, input_count)) return 0;
    }
    return 1;
}

static int mfb_pointer_predecessors_disjoint(const VkExecGraphicsDraw *draw, int targets) {
    const MfbDraw *mfb = draw->fallback;
    const GfxShader *authored[] = {mfb->ts, mfb->ms};
    const MfbPhaseUse *selected[] = {&mfb->task, &mfb->mesh};
    for (uint32_t i = 0; i < draw->pointer_count; ++i) {
        const DeviceStoragePointer *pointer = &draw->pointer_sources[i];
        const uint32_t prior_count = pointer->stage == NVN_STAGE_MESH ? 1 : pointer->stage == NVN_STAGE_FS ? 2 : 0;
        for (uint32_t p = 0; p < prior_count; ++p) {
            if (!authored[p]) continue;
            if (!mfb_selected_compute_writes_known(selected[p]) ||
                !mfb_phase_guest_writes_known(authored[p], selected[p]->info, draw->storage, p)) return 0;
            if (!gfx_shader_guest_writes(authored[p])) continue;
            if (!mfb_pointer_input_disjoint(draw->storage, p, pointer->ranges, pointer->count)) return 0;
            if (targets && pointer->value && !mfb_pointer_input_disjoint(draw->storage, p,
                    pointer->output.mapped, pointer->output.mapped_count)) return 0;
        }
    }
    return 1;
}

''' + start)

edit(draw, '''    const GfxShader *authored[] = {mfb->ts, mfb->ms, selected[NVN_STAGE_FS]};
    int earlier_writer = 0;
    for (uint32_t i = 0; i < sizeof stages / sizeof stages[0]; i++) {
        int stage = stages[i];
        const GfxShader *shader = selected[stage];
        DevicePointerMode mode = earlier_writer ? DEVICE_POINTER_PHASE_DEPENDENT : DEVICE_POINTER_TRANSFORM_READONLY;
        VkExecGraphicsResult result = device_shader_pointers_prepare(ex, shader, stage, draw->read_position,
            &draw->pointer_sources, &draw->pointer_count, 1, mode);
        if (result != VK_EXEC_GRAPHICS_READY) return result;
        if (authored[i] && (gfx_shader_guest_writes(authored[i]) ||
            !gfx_shader_write_inventory_complete(authored[i]))) earlier_writer = 1;
    }
    VkExecGraphicsResult ready = graphics_required_device_inputs(ex, draw);
    if (ready == VK_EXEC_GRAPHICS_READY) mfb->selected_cb = ex->cb;
''', '''    for (uint32_t i = 0; i < sizeof stages / sizeof stages[0]; i++) {
        int stage = stages[i];
        VkExecGraphicsResult result = device_shader_pointers_prepare(ex, selected[stage], stage, draw->read_position,
            &draw->pointer_sources, &draw->pointer_count, 1, DEVICE_POINTER_TRANSFORM_READONLY);
        if (result != VK_EXEC_GRAPHICS_READY) return result;
    }
    if (draw->pointer_count) {
        VkExecGraphicsResult storage = mfb_storage_phase_ready(ex, draw, early_final);
        if (storage != VK_EXEC_GRAPHICS_READY) return storage;
    }
    // A real predecessor may write other guest resources. Prove this table remains unchanged before staging it.
    if (!mfb_pointer_predecessors_disjoint(draw, 0)) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    VkExecGraphicsResult ready = graphics_required_device_inputs(ex, draw);
    if (ready == VK_EXEC_GRAPHICS_READY) {
        // The decode identifies the actual buffer descriptor. Private image bytes are not visible through a
        // logical backing alias, so the descriptor too must be disjoint from the earlier phase's output.
        if (!mfb_pointer_predecessors_disjoint(draw, 1)) return VK_EXEC_GRAPHICS_UNAVAILABLE;
        mfb->selected_cb = ex->cb;
    }
''')

old_storage = '''    VkExecGraphicsResult result = mfb_scratch_cohort_ready(ex, draw);
    if (result != VK_EXEC_GRAPHICS_READY || draw->storage) return result;
    // A missing task or disabled final is absent. A final layout chosen only after the
    // transform dispatches stays on the explicit compatibility path.
    VkExecStoragePhaseInput storage[] = {
        {.info = infos[0], .stage_override = NVN_STAGE_TASK},
        {.info = infos[1], .stage_override = NVN_STAGE_MESH},
        {.info = infos[2]},
    };
    result = vk_exec_storage_phase_prepare(ex, draw->opcode, storage,
        mfb->final_mode != MFB_FINAL_EXACT && !mfb->final_disabled ? 2 : 3, 1, &draw->storage);
    return result == VK_EXEC_GRAPHICS_COMPAT ? VK_EXEC_GRAPHICS_UNAVAILABLE : result;
'''

edit(draw, old_storage, '''    VkExecGraphicsResult result = mfb_scratch_cohort_ready(ex, draw);
    return result != VK_EXEC_GRAPHICS_READY || draw->storage ? result : mfb_storage_phase_ready(ex, draw, early_final);
''')

edit(draw, '''    if (check_pool_order && draw->pool_grant && !vk_exec_pool_grant_current(ex, draw->pool_grant)) return 0;
    if (draw->indirect_hold && !vk_mem_span_capture_current(draw->indirect_hold, &draw->indirect)) return 0;
    if (mfb->final_mode) return 1;''', '''    if (check_pool_order && draw->pool_grant && !vk_exec_pool_grant_current(ex, draw->pool_grant)) return 0;
    if (draw->indirect_hold && !vk_mem_span_capture_current(draw->indirect_hold, &draw->indirect)) return 0;
    if (draw->pointer_count && (!device_shader_pointers_current(draw->pointer_sources, draw->pointer_count) ||
        !mfb_pointer_predecessors_disjoint(draw, 1))) return 0;
    if (mfb->final_mode) return 1;''')

edit(draw, '''        if (mode == DEVICE_POINTER_PHASE_DEPENDENT ||
            (mode == DEVICE_POINTER_TRANSFORM_READONLY && (r->flags & 1)) || (required_target && r->count > 1))
''', '''        if ((mode == DEVICE_POINTER_TRANSFORM_READONLY && (r->flags & 1)) || (required_target && r->count > 1))
''')

for path in paths:
    target = work / 'edit' / path
    target.parent.mkdir(exist_ok=True, parents=True)
    target.write_text(files[path], encoding='utf-8', newline='\n')
(work / 'reviewed.patch').write_text(''.join(
    ''.join(difflib.unified_diff(original[p].splitlines(keepends=True), files[p].splitlines(keepends=True), 'a/' + p, 'b/' + p))
    for p in paths), encoding='utf-8', newline='\n')
