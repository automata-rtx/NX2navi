from pathlib import Path
import difflib,hashlib,json
work=Path("build/private-graphics-device-pointer")
base=work/'paired-batch/vk_exec_draw.c'
a=base.read_text()
s=a
def once(old,new):
    global s
    assert s.count(old)==1,(s.count(old),old)
    s=s.replace(old,new,1)
once("    const GfxShader *pointer_shaders[3];","    const GfxShader *pointer_shaders[8];")
once("""static VkExecGraphicsResult device_shader_pointers_prepare(VkExec *, const GfxShader *, int stage,
    RcRegistryPosition, DeviceStoragePointer **, uint32_t *, int ordered, int required_target);""",
"""typedef enum {
    DEVICE_POINTER_COMPUTE,
    DEVICE_POINTER_GRAPHICS,
    DEVICE_POINTER_TRANSFORM_READONLY,
    DEVICE_POINTER_PHASE_DEPENDENT,
} DevicePointerMode;

static VkExecGraphicsResult device_shader_pointers_prepare(VkExec *, const GfxShader *, int stage,
    RcRegistryPosition, DeviceStoragePointer **, uint32_t *, int ordered, DevicePointerMode);""")
a1=s.index("static VkExecGraphicsResult graphics_device_pointers_prepare(")
b1=s.index("static int graphics_pool_identity_locked(",a1)
# Only replace the wrapper; finite input provider code is next and remains intact.
f=s.index("\n}\n",a1)+3
s=s[:a1]+"""static void graphics_select_pointer_shaders(VkExecGraphicsDraw *draw, const GfxShader *const selected[8]) {
    if (memcmp(selected, draw->pointer_shaders, sizeof draw->pointer_shaders)) {
        graphics_device_pointers_release(draw);
        memcpy(draw->pointer_shaders, selected, sizeof draw->pointer_shaders);
    }
}

static VkExecGraphicsResult graphics_device_pointers_prepare(VkExec *ex, VkExecGraphicsDraw *draw, int ordered) {
    int vertex = draw->mesh ? NVN_STAGE_MESH : NVN_STAGE_VS;
    const GfxShader *selected[8] = {[NVN_STAGE_FS]=draw->state.fs, [NVN_STAGE_TASK]=draw->state.ts};
    selected[vertex] = draw->state.vs;
    graphics_select_pointer_shaders(draw, selected);
    for (uint32_t stage = 0; stage < sizeof selected / sizeof selected[0]; stage++) {
        VkExecGraphicsResult result = device_shader_pointers_prepare(ex, selected[stage], (int)stage, draw->read_position,
            &draw->pointer_sources, &draw->pointer_count, ordered, DEVICE_POINTER_GRAPHICS);
        if (result != VK_EXEC_GRAPHICS_READY) return result;
    }
    return VK_EXEC_GRAPHICS_READY;
}
"""+s[f:]
once("""    RcRegistryPosition read, DeviceStoragePointer **sources, uint32_t *used, int ordered, int required_target) {
    if (!shader) return VK_EXEC_GRAPHICS_READY;""","""    RcRegistryPosition read, DeviceStoragePointer **sources, uint32_t *used, int ordered, DevicePointerMode mode) {
    if (!shader) return VK_EXEC_GRAPHICS_READY;
    int required_target = mode != DEVICE_POINTER_COMPUTE;""")
once("""        if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
        if (required_target && r->count > 1) return VK_EXEC_GRAPHICS_UNAVAILABLE;""","""        if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
        if (mode == DEVICE_POINTER_PHASE_DEPENDENT ||
            (mode == DEVICE_POINTER_TRANSFORM_READONLY && (r->flags & 1)) || (required_target && r->count > 1))
            return VK_EXEC_GRAPHICS_UNAVAILABLE;""")
once("""        &receipt->pointer_sources, &receipt->pointer_count, 1, 0);""","""        &receipt->pointer_sources, &receipt->pointer_count, 1, DEVICE_POINTER_COMPUTE);""")
i=s.index("static VkExecGraphicsResult mfb_dependencies_ready(")
s=s[:i]+"""static VkExecGraphicsResult mfb_device_pointers_prepare(VkExec *ex, VkExecGraphicsDraw *draw, int early_final) {
    MfbDraw *mfb = draw->fallback;
    const GfxShader *selected[8] = {
        [NVN_STAGE_TASK]=mfb->task.shader, [NVN_STAGE_MESH]=mfb->mesh.shader,
        [NVN_STAGE_FS]=early_final ? draw->state.fs : NULL,
    };
    graphics_select_pointer_shaders(draw, selected);
    const int stages[] = {NVN_STAGE_TASK, NVN_STAGE_MESH, NVN_STAGE_FS};
    const GfxShader *authored[] = {mfb->ts, mfb->ms, selected[NVN_STAGE_FS]};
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
    return ready;
}

"""+s[i:]
once("""    if (!infos[1] || (mfb->ts && !infos[0]) || (early_final && !infos[2])) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    const GfxShader *shaders[]""","""    if (!infos[1] || (mfb->ts && !infos[0]) || (early_final && !infos[2])) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    VkExecGraphicsResult input = mfb_device_pointers_prepare(ex, draw, early_final);
    if (input != VK_EXEC_GRAPHICS_READY) return input;
    const GfxShader *shaders[]""")
# The EffectDeclaration stays entered while the transformed binders temporarily clear graphics_current.
once("""    if (d->native_bindings && graphics_current->pointer_count) {
        if (graphics_device_inputs_pending(graphics_current))""","""    if (graphics && graphics_current && !graphics_current->compatibility && graphics_current->pointer_count) {
        if (graphics_device_inputs_pending(graphics_current))""")
once("""static VkDescriptorBufferInfo ssbo_info(VkExec *ex, int st, const GfxShaderRes *r, int written) {
    VkDescriptorBufferInfo captured;
    if (!written && pool_index_bind_input""","""static int mfb_device_pointer_descriptor(VkExec *ex, int stage, const GfxShaderRes *resource,
                                         VkDescriptorBufferInfo *out) {
    const EffectDeclaration *effect = effect_current;
    if (!effect || effect->native_bindings || !effect->pointer_sources_borrowed) return 0;
    const DeviceStoragePointer *pointer = device_storage_pointer(effect->pointer_sources, effect->pointer_count, stage, resource);
    if (!pointer || !pointer->output.native) return 0;
    const EffectStorageCapture *output = &pointer->output;
    VkMemSpanCapture *hold = NULL;
    if (device_storage_pointer_current(pointer)) hold = vk_mem_span_capture_retain(output->native);
    if (!hold || !vk_mem_span_record_input(hold, &output->span)) {
        vk_mem_span_capture_release(&hold);
        vk_exec_required_graphics_unavailable(ex, effect->opcode, "transformed pointer input changed");
        *out = (VkDescriptorBufferInfo){0};
        return 1;
    }
    vk_exec_record_native_input_provider(ex, &hold);
    *out = output->descriptor;
    return 1;
}

static VkDescriptorBufferInfo ssbo_info(VkExec *ex, int st, const GfxShaderRes *r, int written) {
    VkDescriptorBufferInfo captured;
    if (!written && mfb_device_pointer_descriptor(ex, st, r, &captured)) return captured;
    if (!written && pool_index_bind_input""")
p=work/'mfb-prephase'
p.mkdir(exist_ok=True)
(p/base.name).write_text(s,newline='\n')
name='runtime/vk_exec_draw.c'
diff=''.join(difflib.unified_diff(a.splitlines(keepends=True),s.splitlines(keepends=True),'a/'+name,'b/'+name)).encode()
(p/'reviewed.patch').write_bytes(diff)
(p/'hashes.json').write_text(json.dumps({"patch":hashlib.sha256(diff).hexdigest(),"input":hashlib.sha256(base.read_bytes()).hexdigest(),
    "output":hashlib.sha256((p/base.name).read_bytes()).hexdigest()},indent=2)+"\n")
