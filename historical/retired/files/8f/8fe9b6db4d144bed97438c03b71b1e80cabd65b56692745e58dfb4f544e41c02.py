from pathlib import Path
import difflib,hashlib,json
root=Path.cwd()
base=Path('D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-world/worktree-frozen')
stage=Path("build/private-device-pointer-output")
name="runtime/vk_exec_draw.c"
def once(s,a,b):
    assert s.count(a)==1,(s.count(a),a)
    return s.replace(a,b,1)
def draw(s):
    s=once(s,"""    uint32_t count;
    int stage;
} DeviceStoragePointer;""","""    uint32_t count;
    int stage;
    EffectStorageCapture output;
} DeviceStoragePointer;""")
    s=once(s,"""        vk_mem_span_capture_release(&sources[i].capture);
        free(sources[i].ranges);""","""        vk_mem_span_capture_release(&sources[i].capture);
        free(sources[i].ranges);
        vk_mem_span_capture_release(&sources[i].output.native);
        free(sources[i].output.mapped);""")
    before=s.index("static EffectStorageCapture *effect_storage_native(")
    after=s.index("static EffectStorageCapture *effect_storage_bind(",before)
    s=s[:before]+"""static int effect_storage_capture_span(const GfxShaderRes *resource, uint64_t start, uint64_t bytes,
                                       VkMemMirrorInputPolicy policy, EffectStorageCapture *out) {
    if (!__atomic_load_n(&LIM.ubo_max, __ATOMIC_ACQUIRE)) limits_init();
    uint64_t lead = vk_caps.sbuf_align ? start & (vk_caps.sbuf_align - 1) : 0;
    uint64_t address = start - lead;
    if (!address || bytes > UINT64_MAX - lead) return 0;
    uint64_t limit = bytes ? bytes + lead : LIM.sbo_max;
    if (limit > LIM.sbo_max) limit = LIM.sbo_max;
    if (!limit) return 0;
    int written = !!(resource->flags & 1);
    uint64_t alignment = written ? vk_caps.storage_write_alignment : 1;
    if (!alignment || (alignment & (alignment - 1)) || limit > UINT64_MAX - (alignment - 1)) return 0;
    uint64_t aperture = (limit + alignment - 1) & ~(alignment - 1);
    VkMemSpan selected;
    VkMemSpanCapture *native = NULL;
    RcRegistryResult result = policy == VK_MEM_MIRROR_EXISTING ?
        vk_mem_span_native_input(address, aperture, 1, &selected, &native) :
        vk_mem_span_prepare_native_input(address, aperture, 1, policy, &selected, &native);
    if (result != RC_REGISTRY_OK) return 0;
    uint64_t size = limit < selected.avail ? limit : selected.avail;
    uint64_t authority = (size + alignment - 1) & ~(alignment - 1);
    RcInterval *mapped = NULL;
    uint32_t count = size && selected.offset % LIM.sbo_align == 0 && selected.offset % alignment == 0 &&
        authority <= selected.avail ? vk_mem_span_input_intervals(native, address, authority, &mapped) : 0;
    if (!count) {
        free(mapped);
        vk_mem_span_capture_release(&native);
        return 0;
    }
    *out = (EffectStorageCapture){.set = resource->set, .binding = resource->binding, .addr = address, .size = size,
        .authority_size = authority, .descriptor = {selected.buffer, selected.offset, size}, .span = selected,
        .resource = resource, .native = native, .mapped = mapped, .mapped_count = count, .written = written,
        .visible = vk_mem_span_input_cpu_visible(native)};
    return 1;
}

static EffectStorageCapture *effect_storage_move(EffectInputCapture *capture, EffectStorageCapture *storage) {
    EffectStorageCapture *out = effect_storage_new(capture);
    if (!out) return NULL;
    *out = *storage;
    *storage = (EffectStorageCapture){0};
    capture->native_storage++;
    return out;
}

static EffectStorageCapture *effect_storage_native(EffectInputCapture *capture, const GfxShaderRes *resource) {
    const p_bind_buf *binding = effect_storage_fixed(capture->ex, capture->stage, resource);
    EffectStorageCapture storage;
    if (!binding || !effect_storage_capture_span(resource, binding->addr, binding->size, VK_MEM_MIRROR_EXISTING, &storage))
        return NULL;
    EffectStorageCapture *out = effect_storage_move(capture, &storage);
    if (!out) {
        vk_mem_span_capture_release(&storage.native);
        free(storage.mapped);
    }
    return out;
}

"""+s[after:]
    s=once(s,"""static int dispatch_read_current(VkExec *ex, const VkExecDispatch *dispatch) {
    return dispatch_inputs_match(ex, dispatch, dispatch->opcode, dispatch->payload) &&
        !rc_registry_position_compare(dispatch->read_position, vk_exec_resource_position()) &&
        (dispatch->opcode != OP_DISPATCH_IND ||
         vk_mem_span_capture_current(dispatch->indirect_hold, &dispatch->indirect));
}""","""static int dispatch_device_pointers_current(const VkExecDispatchImages *selection) {
    if (!selection) return 1;
    for (uint32_t i = 0; i < selection->pointer_count; i++) {
        const DeviceStoragePointer *pointer = &selection->pointer_sources[i];
        if (!device_storage_pointer_current(pointer) ||
            (pointer->output.native && !vk_mem_span_capture_current(pointer->output.native, &pointer->output.span)))
            return 0;
    }
    return 1;
}

static int dispatch_read_current(VkExec *ex, const VkExecDispatch *dispatch) {
    return dispatch_inputs_match(ex, dispatch, dispatch->opcode, dispatch->payload) &&
        !rc_registry_position_compare(dispatch->read_position, vk_exec_resource_position()) &&
        (dispatch->opcode != OP_DISPATCH_IND ||
         vk_mem_span_capture_current(dispatch->indirect_hold, &dispatch->indirect)) &&
        dispatch_device_pointers_current(dispatch->selection);
}""")
    s=once(s,"""    if (!dispatch_inputs_match(ex, dispatch, opcode, payload) || !dispatch->selection || !dispatch->info ||
        !rc_registry_position_valid(dispatch->read_position)""","""    if (!dispatch_inputs_match(ex, dispatch, opcode, payload) || !dispatch->selection || !dispatch->info ||
        !dispatch_device_pointers_current(dispatch->selection) || !rc_registry_position_valid(dispatch->read_position)""")
    s=once(s,"""        receipt->pointer_sources[receipt->pointer_count++] = pointer;""","""        // A retained table value locates the descriptor. Bound its actual native storage before declaring a writer.
        // The decoded pointer carries no guest length: use the same maximum and available range as normal binding.
        if (pointer.value && r->count <= 1 && (r->flags & 1))
            effect_storage_capture_span(r, pointer.value, 0, vk_exec_mirror_input_policy(ex, 1), &pointer.output);
        receipt->pointer_sources[receipt->pointer_count++] = pointer;""")
    s=once(s,"""    d->capture[st]=c;
    if (fixed_reads) {""","""    d->capture[st]=c;
    for (uint32_t i = 0; i < d->pointer_count; i++) {
        DeviceStoragePointer *pointer = &d->pointer_sources[i];
        if (pointer->stage == st && pointer->output.native && !effect_storage_move(c, &pointer->output))
            rt_fatal("resource effects: cannot adopt the selected pointer-table output");
    }
    if (fixed_reads) {""")
    return s
for label,where in (("live",root),("on-666e7a5d",base)):
    dest=stage/label
    src=(where/name).read_bytes()
    a=src.decode().replace("\r\n","\n")
    b=draw(a)
    new=b.replace("\n","\r\n" if b"\r\n" in src else "\n").encode()
    (dest/name).parent.mkdir(parents=True, exist_ok=True)
    (dest/name).write_bytes(new)
    patch=''.join(difflib.unified_diff(a.splitlines(keepends=True),b.splitlines(keepends=True),'a/'+name,'b/'+name)).encode()
    (dest/'reviewed.patch').write_bytes(patch)
    (dest/'hashes.json').write_text(json.dumps({"patch":hashlib.sha256(patch).hexdigest(),"input":hashlib.sha256(src).hexdigest(),"output":hashlib.sha256(new).hexdigest()},indent=2)+'\n')
