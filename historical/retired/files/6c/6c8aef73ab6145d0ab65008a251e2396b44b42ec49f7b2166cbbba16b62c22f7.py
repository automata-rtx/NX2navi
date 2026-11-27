from pathlib import Path
import difflib,hashlib,json
work=Path("build/private-graphics-device-pointer")
name="runtime/vk_exec_draw.c"
import sys
src=Path(sys.argv[1]) if len(sys.argv)>1 else Path(name)
raw=src.read_bytes()
a=raw.decode().replace("\r\n","\n")
s=a
def once(old,new):
    global s
    assert s.count(old)==1,(s.count(old),old)
    s=s.replace(old,new,1)
once("""    uint32_t count;
    int stage;
    EffectStorageCapture output;
} DeviceStoragePointer;""","""    uint32_t count;
    int stage;
    p_bind_buf binding;
    int prepared;
    EffectStorageCapture output;
} DeviceStoragePointer;""")
once("""    DeviceStoragePointer *pointer_sources;
    uint32_t pointer_count;
    uint32_t image_count;""","""    DeviceStoragePointer *pointer_sources;
    uint32_t pointer_count;
    int pointer_sources_borrowed;
    uint32_t image_count;""")
once("""static void device_storage_pointers_free(DeviceStoragePointer *sources, uint32_t count) {""","""static int device_shader_pointers_current(const DeviceStoragePointer *sources, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        const DeviceStoragePointer *pointer = &sources[i];
        if (!device_storage_pointer_current(pointer) ||
            (pointer->output.native && !vk_mem_span_capture_current(pointer->output.native, &pointer->output.span)))
            return 0;
    }
    return 1;
}

static void device_storage_pointers_free(DeviceStoragePointer *sources, uint32_t count) {""")
once("""    VkExecStoragePhase *storage;
    VkPipeState state;""","""    VkExecStoragePhase *storage;
    DeviceStoragePointer *pointer_sources;
    const GfxShader *pointer_shaders[3];
    uint32_t pointer_count;
    VkPipeState state;""")
once("""static _Thread_local VkExecPoolBindScope pool_binding;""","""static _Thread_local VkExecPoolBindScope pool_binding;

static VkExecGraphicsResult device_shader_pointers_prepare(VkExec *, const GfxShader *, int stage,
    RcRegistryPosition, DeviceStoragePointer **, uint32_t *, int ordered, int required_target);

static void graphics_device_pointers_release(VkExecGraphicsDraw *draw) {
    device_storage_pointers_free(draw->pointer_sources, draw->pointer_count);
    draw->pointer_sources = NULL;
    draw->pointer_count = 0;
    memset(draw->pointer_shaders, 0, sizeof draw->pointer_shaders);
}

static VkExecGraphicsResult graphics_device_pointers_prepare(VkExec *ex, VkExecGraphicsDraw *draw, int ordered) {
    const GfxShader *selected[] = {draw->state.vs, draw->state.fs, draw->state.ts};
    const int stages[] = {draw->mesh ? NVN_STAGE_MESH : NVN_STAGE_VS, NVN_STAGE_FS, NVN_STAGE_TASK};
    if (memcmp(selected, draw->pointer_shaders, sizeof selected)) {
        graphics_device_pointers_release(draw);
        memcpy(draw->pointer_shaders, selected, sizeof selected);
    }
    for (uint32_t i = 0; i < sizeof selected / sizeof selected[0]; i++) {
        VkExecGraphicsResult result = device_shader_pointers_prepare(ex, selected[i], stages[i], draw->read_position,
            &draw->pointer_sources, &draw->pointer_count, ordered, 1);
        if (result != VK_EXEC_GRAPHICS_READY) return result;
    }
    return VK_EXEC_GRAPHICS_READY;
}""")
once("""    if (draw->fallback) return mfb_draw_current(ex, draw, 1);
    if (draw->compatibility)""","""    if (!device_shader_pointers_current(draw->pointer_sources, draw->pointer_count)) return 0;
    if (draw->fallback) return mfb_draw_current(ex, draw, 1);
    if (draw->compatibility)""")
once("""void vk_exec_graphics_draw_release_gpa_inputs(VkExecGraphicsDraw *draw) {
    if (!draw) return;""","""void vk_exec_graphics_draw_release_gpa_inputs(VkExecGraphicsDraw *draw) {
    if (!draw) return;
    graphics_device_pointers_release(draw);""")
once("""    vk_exec_storage_phase_cancel(&draw->storage);
    int pass_stale =""","""    vk_exec_storage_phase_cancel(&draw->storage);
    if (!device_shader_pointers_current(draw->pointer_sources, draw->pointer_count))
        graphics_device_pointers_release(draw);
    int pass_stale =""")
once("""        draw->feedback_selected = 1;
    }
    result = graphics_pipeline_ready(ex, draw, ordered);""","""        draw->feedback_selected = 1;
    }
    result = graphics_device_pointers_prepare(ex, draw, ordered);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    result = graphics_pipeline_ready(ex, draw, ordered);""")
start=s.index("static VkExecGraphicsResult dispatch_device_pointers_prepare(")
end=s.index("VkExecGraphicsResult vk_exec_dispatch_prepare_native_inputs(",start)
part=s[start:end]
part=part.replace("""static VkExecGraphicsResult dispatch_device_pointers_prepare(VkExec *ex, VkExecDispatch *dispatch) {
    VkExecDispatchImages *receipt = dispatch->selection;""","""static VkExecGraphicsResult device_shader_pointers_prepare(VkExec *ex, const GfxShader *shader, int stage,
    RcRegistryPosition read, DeviceStoragePointer **sources, uint32_t *used, int ordered, int required_target) {
    if (!shader) return VK_EXEC_GRAPHICS_READY;""")
part=part.replace("gfx_shader_resources(dispatch->shader,","gfx_shader_resources(shader,").replace("NVN_STAGE_CS","stage")
part=part.replace("""        const DeviceStoragePointer *already = device_storage_pointer(receipt->pointer_sources, receipt->pointer_count,
                                                                    stage, r);""","""        if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
        if (required_target && r->count > 1) return VK_EXEC_GRAPHICS_UNAVAILABLE;
        const DeviceStoragePointer *already = device_storage_pointer(*sources, *used, stage, r);""")
part=part.replace("""            if (!device_storage_pointer_current(already)) return VK_EXEC_GRAPHICS_INVALIDATED;""","""            if (already->binding.addr != bound->addr || already->binding.size != bound->size ||
                !device_shader_pointers_current(already, 1)) return VK_EXEC_GRAPHICS_INVALIDATED;""")
part=part.replace("""        if (!receipt->pointer_sources) {
            receipt->pointer_sources = calloc((size_t)count, sizeof *receipt->pointer_sources);
            if (!receipt->pointer_sources) return VK_EXEC_GRAPHICS_UNAVAILABLE;
        }""","""        if (*used >= MAX_BINDINGS) return VK_EXEC_GRAPHICS_UNAVAILABLE;
        DeviceStoragePointer *more = realloc(*sources, ((size_t)*used + 1) * sizeof *more);
        if (!more) return VK_EXEC_GRAPHICS_UNAVAILABLE;
        *sources = more;""")
part=part.replace(".resource=r,.read=dispatch->read_position,.stage=stage", ".resource=r,.read=read,.stage=stage,.binding=*bound")
part=part.replace("""        VkSyncProgressResult staged = pointer.count ?""","""        if (required_target && pointer.count) {
            // The selected graphics table joins the same native input batch as finite descriptor words.
            (*sources)[(*used)++] = pointer;
            continue;
        }
        VkSyncProgressResult staged = pointer.count ?""")
part=part.replace("""        receipt->pointer_sources[receipt->pointer_count++] = pointer;""",
                  """        pointer.prepared = 1;
        (*sources)[(*used)++] = pointer;""")
part+="""static VkExecGraphicsResult dispatch_device_pointers_prepare(VkExec *ex, VkExecDispatch *dispatch) {
    VkExecDispatchImages *receipt = dispatch->selection;
    return device_shader_pointers_prepare(ex, dispatch->shader, NVN_STAGE_CS, dispatch->read_position,
        &receipt->pointer_sources, &receipt->pointer_count, 1, 0);
}

"""
assert "receipt->pointer_sources[" not in part
s=s[:start]+part+s[end:]
# The Draw owns immutable source snapshots; effect storage gets its own lease/extent for typed recording.
once("""static int effect_storage_move""","""static int effect_storage_move""") if False else None
once("""    if (!writes && !fixed_reads) return;
    EffectInputCapture *c""","""    uint32_t pointer_targets = 0;
    for (uint32_t i = 0; i < d->pointer_count; i++)
        pointer_targets += d->pointer_sources[i].stage == st && d->pointer_sources[i].output.native != NULL;
    if (!writes && !fixed_reads && !pointer_targets) return;
    EffectInputCapture *c""")
once("""        if (pointer->stage == st && pointer->output.native && !effect_storage_move(c, &pointer->output))
            rt_fatal("resource effects: cannot adopt the selected pointer-table output");""","""        if (pointer->stage != st || !pointer->output.native) continue;
        if (!d->pointer_sources_borrowed) {
            if (!effect_storage_move(c, &pointer->output))
                rt_fatal("resource effects: cannot adopt the selected pointer-table output");
        } else {
            EffectStorageCapture output = pointer->output;
            output.mapped = malloc((size_t)output.mapped_count * sizeof *output.mapped);
            if (!output.mapped) rt_fatal("resource effects: cannot retain selected graphics pointer coverage");
            memcpy(output.mapped, pointer->output.mapped, (size_t)output.mapped_count * sizeof *output.mapped);
            output.native = vk_mem_span_capture_retain(output.native);
            if (!effect_storage_move(c, &output))
                rt_fatal("resource effects: cannot retain the selected graphics pointer output");
        }""")
once("""    d->native_bindings=graphics && graphics_current && !graphics_current->compatibility && !graphics_current->fallback;
    // Front preparation""","""    d->native_bindings=graphics && graphics_current && !graphics_current->compatibility && !graphics_current->fallback;
    if (d->native_bindings && graphics_current->pointer_count) {
        d->pointer_sources = graphics_current->pointer_sources;
        d->pointer_count = graphics_current->pointer_count;
        d->pointer_sources_borrowed = 1;
    }
    // Front preparation""")
once("""    device_storage_pointers_free(d->pointer_sources, d->pointer_count);""","""    if (!d->pointer_sources_borrowed) device_storage_pointers_free(d->pointer_sources, d->pointer_count);""")
out=work/Path(name).name
out.write_text(s,newline="\n")
patch=''.join(difflib.unified_diff(a.splitlines(keepends=True),s.splitlines(keepends=True),"a/"+name,"b/"+name)).encode()
(work/"reviewed.patch").write_bytes(patch)
(work/"hashes.json").write_text(json.dumps({"patch":hashlib.sha256(patch).hexdigest(),"input":hashlib.sha256(raw).hexdigest(),
    "output":hashlib.sha256(out.read_bytes()).hexdigest()},indent=2)+"\n")
