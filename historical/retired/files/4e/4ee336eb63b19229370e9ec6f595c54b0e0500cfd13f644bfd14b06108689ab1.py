from pathlib import Path
from difflib import unified_diff

name='runtime/vk_exec_draw.c'
stage=Path('build/private-mfb-descriptors')
source=Path(name).read_bytes()
before=source.decode().replace('\r\n','\n')
after=before
def edit(old,new,count=1):
    global after
    assert after.count(old)==count,(old,after.count(old),count)
    after=after.replace(old,new)

edit('''    VkExecGraphicsScratch *scratch;
} MfbPhaseUse;''','''    VkExecGraphicsScratch *scratch;
    DrawDescriptorGrant descriptors;
} MfbPhaseUse;''')
edit('''        mfb_task_pointer_release(draw->fallback);
        free(draw->fallback);
        draw->fallback = NULL;''','''        mfb_task_pointer_release(draw->fallback);
        draw_descriptor_grant_release(&draw->fallback->task.descriptors);
        draw_descriptor_grant_release(&draw->fallback->mesh.descriptors);
        free(draw->fallback);
        draw->fallback = NULL;''',2)
edit('''static VkExecGraphicsResult graphics_descriptor_failure(VkExecGraphicsDraw *draw, uint32_t set,
                                                          VkExecGraphicsResult result, VkResult detail) {
    const VkPipeInfo *info = draw->use.info;
    uint32_t role = UINT32_MAX;
    for (uint32_t i = 0; set != UINT32_MAX && i < info->n_bindings; ++i) {''','''static VkExecGraphicsResult graphics_descriptor_failure(VkExecGraphicsDraw *draw, const VkPipeInfo *info,
    uint32_t stage, uint32_t set, VkExecGraphicsResult result, VkResult detail) {
    uint32_t role = stage;
    for (uint32_t i = 0; stage == UINT32_MAX && set != UINT32_MAX && i < info->n_bindings; ++i) {''')
edit('''static VkExecGraphicsResult graphics_descriptors_ready(VkExec *ex, VkExecGraphicsDraw *draw, int ordered) {
    DrawDescriptorGrant *grant = &draw->descriptors;
    VkExecGraphicsResult result = draw_descriptor_grant_prepare(ex, draw->use.info, grant, ordered);
    if (grant->refusal != VK_SUCCESS)
        return graphics_descriptor_failure(draw, grant->refused_set, result, grant->refusal);
    return result;
}''','''static VkExecGraphicsResult graphics_phase_descriptors_ready(VkExec *ex, VkExecGraphicsDraw *draw,
    const VkPipeInfo *info, DrawDescriptorGrant *grant, uint32_t stage, int ordered) {
    VkExecGraphicsResult result = draw_descriptor_grant_prepare(ex, info, grant, ordered);
    if (grant->refusal != VK_SUCCESS)
        return graphics_descriptor_failure(draw, info, stage, grant->refused_set, result, grant->refusal);
    return result;
}

static VkExecGraphicsResult graphics_descriptors_ready(VkExec *ex, VkExecGraphicsDraw *draw, int ordered) {
    return graphics_phase_descriptors_ready(ex, draw, draw->use.info, &draw->descriptors, UINT32_MAX, ordered);
}''')
edit('''        descriptor_binding_grant = draw && !draw->fallback && !draw->compatibility ? &draw->descriptors : NULL;''',
'''        descriptor_binding_grant = draw && (!draw->compatibility || draw->fallback) ? &draw->descriptors : NULL;''')
edit('''    VkExecGraphicsResult result = mfb_scratch_cohort_ready(ex, draw);
    return result != VK_EXEC_GRAPHICS_READY || draw->storage ? result : mfb_storage_phase_ready(ex, draw, early_final);''','''    VkExecGraphicsResult result = mfb_scratch_cohort_ready(ex, draw);
    if (result == VK_EXEC_GRAPHICS_READY && !draw->storage)
        result = mfb_storage_phase_ready(ex, draw, early_final);
    if (result != VK_EXEC_GRAPHICS_READY) return result;

    if (infos[0]) result = graphics_phase_descriptors_ready(ex, draw, infos[0], &mfb->task.descriptors,
                                                            NVN_STAGE_TASK, 1);
    if (result == VK_EXEC_GRAPHICS_READY)
        result = graphics_phase_descriptors_ready(ex, draw, infos[1], &mfb->mesh.descriptors, NVN_STAGE_MESH, 1);
    if (result == VK_EXEC_GRAPHICS_READY && early_final) result = graphics_descriptors_ready(ex, draw, 1);
    return result;''')
edit('''    if (check_pool_order && draw->pool_grant && !vk_exec_pool_grant_current(ex, draw->pool_grant)) return 0;
    if (draw->indirect_hold''','''    if (!draw_descriptor_grant_current(ex, mfb->mesh.info, &mfb->mesh.descriptors, ex->resource_op) ||
        (mfb->ts && !draw_descriptor_grant_current(ex, mfb->task.info, &mfb->task.descriptors, ex->resource_op)) ||
        (!mfb->final_mode && !mfb->final_disabled &&
         !draw_descriptor_grant_current(ex, draw->use.info, &draw->descriptors, ex->resource_op))) return 0;
    if (check_pool_order && draw->pool_grant && !vk_exec_pool_grant_current(ex, draw->pool_grant)) return 0;
    if (draw->indirect_hold''')
edit('''static int mfb_dispatch(VkExec *ex, uint32_t opcode, const MfbPhaseUse *phase, VkExecPoolGrant *pool,
                        VkExecStoragePhase *storage, uint32_t index, int stage, VkBuffer rec,
                        VkDeviceSize at, int check_pool_order) {
    const GfxShader *cs = phase->shader;''','''static int mfb_dispatch(VkExec *ex, uint32_t opcode, MfbPhaseUse *phase, VkExecPoolGrant *pool,
                        VkExecStoragePhase *storage, uint32_t index, int stage, VkBuffer rec,
                        VkDeviceSize at, int check_pool_order) {
    if (!draw_descriptor_grant_current(ex, phase->info, &phase->descriptors, ex->resource_op)) return 0;
    const GfxShader *cs = phase->shader;''')
edit('''        .info = phase->info->pool ? phase->info : NULL, .grant = pool, .opcode = opcode});
    bind_resources(ex, phase->info);
    vk_exec_pool_bind_enter(previous_pool);''','''        .info = phase->info->pool ? phase->info : NULL, .grant = pool, .opcode = opcode});
    DrawDescriptorGrant *previous_descriptors = descriptor_binding_grant;
    descriptor_binding_grant = &phase->descriptors;
    bind_resources(ex, phase->info);
    descriptor_binding_grant = previous_descriptors;
    vk_exec_pool_bind_enter(previous_pool);''')
edit('''    return mfb_late_scratch_ready(ex, draw);
}

static uint32_t mfb_pointer_phase_count;''','''    result = mfb_late_scratch_ready(ex, draw);
    // A phase-dependent layout becomes known here. It can acquire an older completed pool but
    // cannot reset the current batch or rerun the transformed phases already recorded in it.
    return result == VK_EXEC_GRAPHICS_READY ? graphics_descriptors_ready(ex, draw, 1) : result;
}

static uint32_t mfb_pointer_phase_count;''')
edit('''    if (mfb->final_mode && draw->use.info->pool && !vk_exec_pool_grant_current(ex, draw->pool_grant)) goto failed;
    if (!graphics_record_state''','''    if (!draw_descriptor_grant_current(ex, draw->use.info, &draw->descriptors, ex->resource_op)) goto failed;
    if (mfb->final_mode && draw->use.info->pool && !vk_exec_pool_grant_current(ex, draw->pool_grant)) goto failed;
    if (!graphics_record_state''')
edit('''    // The transformed output may already be in the current command buffer. Never replay the entire operation.
    vk_texture_deferred_take();
    if (mfb_transform_stopped()) vk_exec_cancel_temporal_preparation();
    else vk_exec_required_graphics_unavailable(ex, opcode, failure);''','''    // The transformed output may already be in the current command buffer. Never replay the entire operation.
    vk_texture_deferred_take();
    if (mfb_transform_stopped()) vk_exec_cancel_temporal_preparation();
    else {
        const VkExecPreparationFailure *reason = vk_exec_graphics_failure(draw);
        if (reason && reason->owner == VK_EXEC_PREPARATION_DESCRIPTOR)
            rt_log("vk: required final mesh descriptor grant failed (submission %llu, operation %llu, program %llu, "
                   "stage %u, set %u, Vulkan %d)", (unsigned long long)ex->fence,
                   (unsigned long long)ex->resource_op, (unsigned long long)draw->program_serial,
                   reason->role, reason->slot, reason->detail);
        vk_exec_required_graphics_unavailable(ex, opcode, failure);
    }''')
data=(after.replace('\n','\r\n') if b'\r\n' in source else after).encode()
(stage/'edit'/name).write_bytes(data)
(stage/'mfb-descriptors.patch').write_bytes(''.join(unified_diff(source.decode().splitlines(True),
    data.decode().splitlines(True),'a/'+name,'b/'+name)).encode())
