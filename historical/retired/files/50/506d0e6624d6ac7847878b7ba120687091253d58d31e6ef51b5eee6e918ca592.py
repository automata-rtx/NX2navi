from pathlib import Path
from difflib import unified_diff
stage=Path('build/private-gpa-definite')
name='runtime/vk_exec_draw.c'
path=Path(name)
source=path.read_bytes()
before=source.decode().replace('\r\n','\n')
after=before

def edit(old,new):
    global after
    assert after.count(old)==1,(old,after.count(old))
    after = after.replace(old,new,1)

edit('''    int narrowed;
    uint32_t vertex_lo,vertex_hi,instance_lo,instance_hi;''','''    int narrowed, mirrored_gpa;
    uint32_t gpa_set, gpa_binding;
    uint32_t vertex_lo,vertex_hi,instance_lo,instance_hi;''')
edit('''static RcEffectResult effect_shader_ranges(EffectInputCapture *capture, int direct_dispatch,''','''static int effect_mirrored_gpa(EffectInputCapture *capture, const RcEffectProgram *program,
                               const RcEffectInputs *inputs, const RcEffectRange *ranges, size_t count) {
    if (capture->stage != NVN_STAGE_CS || !count || count > 16 || !rc_effect_has_mirrored_gpa_store_plan(program))
        return 0;
    RcEffectRange exact[32];
    size_t definite = 0;
    if (rc_effect_evaluate_definite_stores(program, inputs, exact, 32, &definite) != RC_EFFECT_COMPLETE ||
        definite != count * 2) return 0;
    uint32_t set = ranges[0].set, binding = ranges[0].binding;
    for (size_t i = 0; i < count; i++) {
        const RcEffectRange range = ranges[i];
        if (range.kind != RC_EFFECT_GPA || range.set != set || range.binding != binding) return 0;
        unsigned routes = 0;
        for (size_t j = 0; j < definite; j++) {
            const RcEffectRange proof = exact[j];
            if (proof.set != set || proof.binding != binding || proof.begin != range.begin || proof.size != range.size)
                continue;
            if (proof.kind == RC_EFFECT_GPA) routes |= 1;
            else if (proof.kind == RC_EFFECT_GPA_TWIN) routes |= 2;
        }
        if (routes != 3) return 0;
    }
    capture->gpa_set = set;
    capture->gpa_binding = binding;
    return 1;
}

static RcEffectResult effect_shader_ranges(EffectInputCapture *capture, int direct_dispatch,''')
edit('''    if(reused)effect_stats.memo_hits++;else effect_stats.memo_misses++;
    // A memo''','''    if(reused)effect_stats.memo_hits++;else effect_stats.memo_misses++;
    if (result == RC_EFFECT_COMPLETE && direct_dispatch)
        capture->mirrored_gpa = effect_mirrored_gpa(capture, program, &inputs, ranges, *count);
    // A memo''')
edit('''static int mfb_device_pointer_descriptor(VkExec *ex, int stage, const GfxShaderRes *resource,''',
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

static int mfb_device_pointer_descriptor(VkExec *ex, int stage, const GfxShaderRes *resource,''')
edit('''    vkCmdDispatch(ex->cb, (uint32_t)d->x, (uint32_t)d->y, (uint32_t)d->z);
    storage_images_written(ex);''','''    vkCmdDispatch(ex->cb, (uint32_t)d->x, (uint32_t)d->y, (uint32_t)d->z);
    dispatch_gpa_definite_written(d, cs, p, info);
    storage_images_written(ex);''')
data=(after.replace('\n','\r\n') if b'\r\n' in source else after).encode()
(stage/'edit'/name).write_bytes(data)
(stage/'gpa-native-draw.patch').write_bytes(''.join(unified_diff(source.decode().splitlines(True),
    data.decode().splitlines(True),'a/'+name,'b/'+name)).encode())
