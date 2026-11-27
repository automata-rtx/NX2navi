static const GfxShaderRes *mfb_task_table_binding(const MfbDraw *mfb) {
    if (!mfb->ts || !mfb->task.info || !gfx_shader_write_inventory_complete(mfb->ts) ||
        gfx_shader_guest_writes(mfb->ts) != RC_EFFECT_WRITES_BUFFER) return NULL;
    const GfxShaderRes *authored;
    int count = gfx_shader_resources(mfb->ts, GFX_RES_SSBO, &authored);
    const GfxShaderRes *writable = NULL;
    for (int i = 0; i < count; ++i) {
        if (!(authored[i].flags & 1)) continue;
        if (writable || authored[i].cbuf_slot || authored[i].ptr || authored[i].count > 1) return NULL;
        writable = &authored[i];
    }
    if (!writable) return NULL;
    for (uint32_t i = 0; i < mfb->task.info->n_bindings; ++i) {
        const VkPipeBinding *binding = &mfb->task.info->bindings[i];
        const GfxShaderRes *actual = binding->res;
        if (binding->kind == GFX_RES_SSBO && binding->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && binding->count <= 1 &&
            (actual->flags & 1) && !actual->ptr && actual->count <= 1 && actual->cbuf_slot == writable->cbuf_slot &&
            actual->set == writable->set && actual->binding == writable->binding && actual->slot == writable->slot &&
            actual->handle == writable->handle) return actual;
    }
    return NULL;
}

static int mfb_task_table_covers(const EffectStorageCapture *writer, const DeviceStoragePointer *pointer) {
    if (!writer->native || writer->visible || pointer->span.cls != VK_MCLS_DEVICE || writer->span.cls != VK_MCLS_DEVICE ||
        pointer->span.buffer != writer->span.buffer || pointer->span.alloc != writer->span.alloc ||
        pointer->span.pool != writer->span.pool || pointer->span.offset < writer->span.offset) return 0;
    uint64_t relative = pointer->span.offset - writer->span.offset;
    if (relative > writer->size || sizeof(uint64_t) > writer->size - relative) return 0;
    for (uint32_t i = 0; i < pointer->count; ++i) {
        RcSourceRange input = pointer->ranges[i].range;
        uint32_t j = 0;
        for (; j < writer->mapped_count; ++j) {
            RcSourceRange output = writer->mapped[j].range;
            if (input.backing == output.backing && input.offset >= output.offset &&
                input.offset + input.size <= output.offset + output.size) break;
        }
        if (j == writer->mapped_count) return 0;
    }
    return pointer->count != 0;
}

static VkExecGraphicsResult mfb_task_pointer_prepare(VkExec *ex, VkExecGraphicsDraw *draw, int early_final) {
    MfbDraw *mfb = draw->fallback;
    if (mfb->task_buffer.native) return VK_EXEC_GRAPHICS_READY;
    // One device-only task buffer and one later readonly aligned mesh binding. The same-op cut cannot carry
    // pending population-wide descriptor access or an unknown final layout that was selected after task issue.
    if (!mfb->ts || !mfb->task.info || draw->pointer_count != 1 || draw->pointer_sources[0].stage != NVN_STAGE_MESH ||
        (!early_final && !mfb->final_disabled) || mfb->task.info->pool || mfb->mesh.info->pool ||
        (early_final && draw->use.info->pool)) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    const GfxShaderRes *resource = mfb_task_table_binding(mfb);
    const p_bind_buf *bound = resource ? effect_storage_fixed(ex, NVN_STAGE_TASK, resource) : NULL;
    EffectStorageCapture writer = {0};
    if (!bound || !nvn_gpu_only(bound->addr) ||
        !effect_storage_capture_span(resource, bound->addr, bound->size, VK_MEM_MIRROR_EXISTING, &writer))
        return VK_EXEC_GRAPHICS_UNAVAILABLE;

    DeviceStoragePointer *pointer = &draw->pointer_sources[0];
    VkExecGraphicsResult result = VK_EXEC_GRAPHICS_UNAVAILABLE;
    if (!mfb_task_table_covers(&writer, pointer) || !mfb_selected_compute_writes_known(&mfb->task, &writer) ||
        !mfb_selected_compute_writes_known(&mfb->mesh, NULL) ||
        !mfb_phase_guest_writes_known(mfb->ms, mfb->mesh.info, draw->storage, 1) ||
        (early_final && !mfb_phase_guest_writes_known(draw->state.fs, draw->use.info, draw->storage, 2))) goto refused;
    RcRegistryBufferPhaseExtent *effects = calloc(writer.mapped_count, sizeof *effects);
    if (!effects) goto refused;
    VkResult staged = vk_exec_pointer_phase_prepare(&mfb->task_readback);
    if (staged == VK_ERROR_DEVICE_LOST) vk_device_lost_check(staged, "preparing a native task pointer readback");
    if (staged != VK_SUCCESS) {
        free(effects);
        if (vk_device_is_lost() || vk_sync_stopping()) result = VK_EXEC_GRAPHICS_STOPPED;
        goto refused;
    }
    mfb->task_effects = effects;
    mfb->task_buffer = writer;
    pointer->task_input = 1;
    return VK_EXEC_GRAPHICS_READY;

refused:
    vk_mem_span_capture_release(&writer.native);
    free(writer.mapped);
    return result;
}

