from pathlib import Path
import difflib,hashlib,json
stage=Path('build/private-pool-index-input')
base=Path('D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/diagnostic-next7-bound-feedback-proof/archived-input')
image=Path('D:/NX2NaviPrivateDiagnostics/resource-path-image-lifetime/selected-pool-indices/edit')
def frag(name):
 return (stage/name).read_text(encoding='utf-8-sig').rstrip()
def once(s,a,b):
 assert s.count(a)==1,(s.count(a),a)
 return s.replace(a,b,1)
def draw(s):
 s=once(s,'static VkDescriptorBufferInfo ubo_info(','''static int pool_index_bind_active(const VkExec *);
static int pool_index_bind_layout(VkExec *, const VkPipeInfo *);
static int pool_index_bind_input(VkExec *, int stage, int slot, const GfxShaderRes *, VkDescriptorBufferInfo *);
static VkDescriptorBufferInfo ubo_info(''')
 s=once(s,'    if (effect_uniform_descriptor(ex,st,slot,&captured)) return captured;',
          '    if (pool_index_bind_input(ex, st, slot, NULL, &captured)) return captured;\n'
          '    if (effect_uniform_descriptor(ex,st,slot,&captured)) return captured;')
 s=once(s,'    if (effect_storage_descriptor(ex,st,r,written,&captured)) return captured;',
          '    if (!written && pool_index_bind_input(ex, st, -1, r, &captured)) return captured;\n'
          '    if (effect_storage_descriptor(ex,st,r,written,&captured)) return captured;')
 s=once(s,'''    int exact_inputs=compare || graphics_samples_active() ||''','''    int pool_inputs = pool_index_bind_active(ex);
    if (pool_inputs && !pool_index_bind_layout(ex, info)) {
        binding_manifest_cancel(ex);
        cx->B.res_valid = 0;
        vk_exec_required_graphics_unavailable(ex, 0, "finite pool index inputs no longer match the bound draw");
        PC_END(cx, prep_bind_start);
        return;
    }
    int exact_inputs=pool_inputs || compare || graphics_samples_active() ||''')
 s=once(s,'struct VkExecGraphicsDraw {\n    const prog_t *program;',
    frag('types.c')+'\ntypedef struct PoolIndexInputs PoolIndexInputs;\n\nstruct VkExecGraphicsDraw {\n    PoolIndexInputs *pool_index_inputs;\n    const prog_t *program;')
 s=once(s,'static _Thread_local VkExecPoolBindScope pool_binding;',
    'static _Thread_local VkExecPoolBindScope pool_binding;\n\n'+old_helpers(frag('helpers.c')))
 s=once(s,'''    if (draw->fallback) return mfb_draw_current(ex, draw, 1);
    if (draw->compatibility)''','''    if (!pool_index_inputs_current(ex, draw)) return 0;
    if (draw->fallback) return mfb_draw_current(ex, draw, 1);
    if (draw->compatibility)''')
 s=once(s,'''void vk_exec_graphics_draw_release_gpa_inputs(VkExecGraphicsDraw *draw) {
    if (!draw) return;
    vk_exec_pool_grant_release''','''void vk_exec_graphics_draw_release_gpa_inputs(VkExecGraphicsDraw *draw) {
    if (!draw) return;
    vk_exec_pool_index_inputs_commit(draw, 0);
    vk_exec_pool_grant_release''')
 # A shader's own guest writes can change ordered table reads; this first lane is readonly only.
 s=once(s,'''        uint32_t needed=vk_exec_pool_shader_kinds(shaders[stage]);''','''        if (shaders[stage] && gfx_shader_guest_writes(shaders[stage])) return 0;
        uint32_t needed=vk_exec_pool_shader_kinds(shaders[stage]);''')
 return s
def old_helpers(s):
    a=s.index("    return input->kind != POOL_INDEX_INLINE")
    b=s.index("\n}",a)
    s=s[:a]+"    return 1;"+s[b:]
    a=s.index("    VkUsnapResolveResult result =")
    b=s.index("\n}",a)
    s=s[:a]+"""    if (!vk_usnap_find_lease_at(input->bound.addr, size, LIM.ubo_align, read, &input->descriptor, &input->lease)) return 0;
    const uint8_t *map = vk_usnap_map();
    if (!map) return 0;
    input->kind = POOL_INDEX_UNIFORM;
    input->bytes = map + input->descriptor.offset;
    return 1;"""+s[b:]
    a=s.index("    EffectStorageCapture storage;")
    b=s.index("    PoolIndexSnapshot *snapshot =",a)
    s=s[:a]+"""    uint64_t lead = vk_caps.sbuf_align ? bound->addr & (vk_caps.sbuf_align - 1) : 0;
    uint64_t address = bound->addr - lead;
    if (!address || bound->size > UINT64_MAX - lead) return 0;
    uint64_t size = bound->size + lead;
    if (size > LIM.sbo_max) size = LIM.sbo_max;
    if (vk_mem_span_prepare_native_input(address, size, 1, vk_exec_mirror_input_policy(ex, 1),
                                        &input->span, &input->native) != RC_REGISTRY_OK ||
        input->span.offset % LIM.sbo_align) return 0;
    if (size > input->span.avail) size = input->span.avail;
    input->range_count = vk_mem_span_input_intervals(input->native, address, size, &input->ranges);
    if (!input->range_count) return 0;
    input->descriptor.range = size;
    if (!vk_mem_span_input_cpu_visible(input->native)) return 1;

    VmaAllocationInfo mapped;
"""+s[b:]
    s=s.replace("storage.size","size").replace("&storage.span, storage.addr","&input->span, address")
    a=s.index("    if (input->kind == POOL_INDEX_INLINE)\n        return upd_read_uniform")
    b=s.index("    if (input->bytes)",a)
    s=s[:a]+s[b:]
    a=s.index("        if (valid && input->kind == POOL_INDEX_INLINE")
    b=s.index("        if (!valid)",a)
    return s[:a]+s[b:]
def exec_c(s):
 source="""static int pool_native_read_current(const VkMemSpan *span, const VkMemSpanCapture *capture,
    const RcInterval *ranges, uint32_t count, RcRegistryPosition read) {
    return !rc_registry_position_compare(read, vk_exec_resource_position()) &&
        vk_mem_span_capture_current(capture, span) &&
        rc_registry_read_device_buffer_at(rc_registry_runtime(), ranges, count, read) == RC_REGISTRY_OK;
}

"""+frag('copy.c').replace("device_pointer_current","pool_native_read_current")
 return once(s,'VkMemMirrorInputPolicy vk_exec_mirror_input_policy(',source+'\n\nVkMemMirrorInputPolicy vk_exec_mirror_input_policy(')
def exec_h(s):
 return once(s,'// A copied queue/chunk state becomes the inputs of a recording context.',frag('copy.h')+'\n// A copied queue/chunk state becomes the inputs of a recording context.')
def registry_c(s):
    live=(Path('runtime/resource_core_registry.c')).read_text()
    a=live.index("static int device_buffer_read_blocker(")
    b=live.index("static uint32_t gpu_capture_range(",a)
    piece=live[a:b].replace("writer->visibility_latest", "writer->position")
    # The archived writer table records its final submitted scene for compact foreign unions.
    piece=piece.replace("return writer->guard ||", "return (writer->state == WRITE_FOREIGN && writer->submission >= read->scene) || writer->guard ||")
    return once(s,"static uint32_t gpu_capture_range(",piece+"static uint32_t gpu_capture_range(")
def registry_h(s):
    live=Path("runtime/resource_core_registry.h").read_text()
    a=live.index("RcRegistryResult rc_registry_read_device_buffer_at(")
    b=live.index(";",a)+1
    return once(s,"RcRegistryResult rc_registry_read_range_at(",live[a:b]+"\nRcRegistryResult rc_registry_read_range_at(")
changes={}
patch=[]
for name in ('vk_exec_draw.c','vk_exec.c','vk_exec.h','gfx.h','gfx_shader.c','shader_pool_indices.h','resource_core_registry.c','resource_core_registry.h'):
    src=base/'runtime'/name
    raw=src.read_bytes() if src.exists() else b''
    before=raw.decode().replace('\r\n','\n')
    combined=image/'runtime'/name
    text=combined.read_text() if combined.exists() else before
    fn={'vk_exec_draw.c':draw,'vk_exec.c':exec_c,'vk_exec.h':exec_h,'resource_core_registry.c':registry_c,'resource_core_registry.h':registry_h}.get(name)
    after=fn(text) if fn else text
    dst=stage/'combined/runtime'/name
    dst.parent.mkdir(exist_ok=True,parents=True)
    dst.write_text(after,newline='\n')
    key='runtime/'+name
    changes[key]={'input':hashlib.sha256(raw).hexdigest(),'output':hashlib.sha256(dst.read_bytes()).hexdigest()}
    patch.extend(difflib.unified_diff(before.splitlines(keepends=True),after.splitlines(keepends=True),'a/'+key if src.exists() else '/dev/null','b/'+key))
diff=''.join(patch).encode()
(stage/'combined/on-10f09fc0.patch').write_bytes(diff)
(stage/'combined/hashes.json').write_text(json.dumps({'patch':hashlib.sha256(diff).hexdigest(),'sources':changes},indent=2)+'\n')
