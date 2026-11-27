from pathlib import Path
p=Path('build/private-gpa-definite/stage_draw.py')
s=p.read_text()
a=s.index("edit('''            if (key)")
b=s.index("data=(after",a)
s=s[:a]+"""edit('''static void dispatch_direct_emit(VkExec *ex, const p_dispatch *d, const GfxShader *cs,''',
'''static void dispatch_gpa_definite_written(const p_dispatch *payload, const GfxShader *shader,
                                            VkPipeline pipeline, const VkPipeInfo *info) {
    const VkExecDispatch *dispatch = dispatch_current;
    EffectDeclaration *d = effect_current;
    if (!d || !d->gpa_prepared || d->gpa_stage != NVN_STAGE_CS || d->gpa_unknown || !d->gpa_count ||
        !dispatch || dispatch->opcode != OP_DISPATCH || dispatch->payload != payload ||
        dispatch->shader != shader || dispatch->pipeline != pipeline || dispatch->info != info ||
        info->pipeline != pipeline || info->bind_point != VK_PIPELINE_BIND_POINT_COMPUTE ||
        info->compute_effect_shader != shader) return;
    const EffectInputCapture *capture = d->capture[NVN_STAGE_CS];
    const GfxShaderRes *binding = d->gpa_binding;
    if (!capture || !capture->narrowed || !capture->mirrored_gpa || capture->shader != shader ||
        binding->cbuf_slot != VK_GPA_CB_SLOT || binding->set != capture->gpa_set || binding->binding != capture->gpa_binding ||
        rc_registry_position_compare(dispatch->read_position, capture->read_position) ||
        !effect_input_current(capture)) return;
    for (uint32_t i = 0; i < info->n_bindings; ++i) {
        const VkPipeBinding *selected = &info->bindings[i];
        if (selected->res == binding && selected->stage == NVN_STAGE_CS && selected->kind == GFX_RES_SSBO &&
            selected->count == 1 && selected->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER &&
            selected->set == binding->set && selected->binding == binding->binding) {
            vk_gpa_write_record_definite(d->gpa, d->gpa_effects, d->gpa_count);
            return;
        }
    }
}

static void dispatch_direct_emit(VkExec *ex, const p_dispatch *d, const GfxShader *cs,''')
edit('''    vkCmdDispatch(ex->cb, (uint32_t)d->x, (uint32_t)d->y, (uint32_t)d->z);
    storage_images_written(ex);''','''    vkCmdDispatch(ex->cb, (uint32_t)d->x, (uint32_t)d->y, (uint32_t)d->z);
    dispatch_gpa_definite_written(d, cs, p, info);
    storage_images_written(ex);''')
"""+s[b:]
p.write_text(s)
