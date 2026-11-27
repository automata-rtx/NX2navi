from pathlib import Path
import difflib,hashlib,json
p=Path('build/private-pool-index-input')
past=(p/'batch-on-3f52161d/vk_exec_draw.c').read_text()
begin=past.index('typedef enum { POOL_INDEX_C0')
finish=past.index('struct VkExecGraphicsDraw {',begin)
types=past[begin:finish].rstrip()
begin=past.index('static void pool_index_trace(')
end=past.index('static int graphics_pool_identity_locked(',begin)
old=past[begin:end]
start=old.index('static void pool_index_snapshot_release(')
old=old[start:]
a=old.index('void vk_exec_pool_index_inputs_commit(')
old=old[:a]+'''int vk_exec_pool_index_inputs_begin(VkExecGraphicsDraw *draw) {
    if (!draw) return 0;
    if (draw->pool_index_inputs) return 1;
    draw->pool_index_inputs = calloc(1, sizeof *draw->pool_index_inputs);
    return draw->pool_index_inputs != NULL;
}

'''+old[a:]
old=old.replace('    draw->pool_indices = (VkExecPoolIndices){0};\n'
                '    memset(draw->pool_index_shaders, 0, sizeof draw->pool_index_shaders);\n'
                '    draw->pool_index_read = (RcRegistryPosition){0};\n','')
# The current runtime already has the exact native inline update contract and a shared storage-span selector.
now=(p/'helpers.c').read_text()
a=now.index('static int pool_index_input_current(')
b=now.index('static PoolIndexSnapshot *pool_index_snapshot_create(',a)
new=now[a:b]
# The same query is usable before grant publication. Draws with no index input skip this at ordinary bind.
a=new.index('static int pool_index_inputs_current('); b=new.index('static int pool_index_uniform_capture(',a)
new=new[:a]+"""int vk_exec_pool_index_inputs_current(const VkExec *ex, const VkExecGraphicsDraw *draw) {
    const PoolIndexInputs *inputs = draw ? draw->pool_index_inputs : NULL;
    if (!inputs || rc_registry_position_compare(draw->read_position, vk_exec_resource_position())) return 0;
    for (uint32_t i = 0; i < inputs->count; i++)
        if (!pool_index_input_current(ex, draw->read_position, &inputs->values[i])) return 0;
    return 1;
}

"""+new[b:]
a=old.index('static int pool_index_input_current(')
b=old.index('static PoolIndexSnapshot *pool_index_host_snapshot_create(',a)
old=old[:a]+new+old[b:]
a=old.index('    uint64_t lead = vk_caps.sbuf_align ?')
b=old.index('    input->source = pool_index_storage_alias',a)
old=old[:a]+"""    EffectStorageCapture storage;
    if (!effect_storage_capture_span(res, bound->addr, bound->size,
                                     vk_exec_mirror_input_policy(ex, 1), &storage)) return 0;
    input->native = storage.native;
    input->span = storage.span;
    input->ranges = storage.mapped;
    input->range_count = storage.mapped_count;
    input->descriptor.range = storage.size;
"""+old[b:]
old=old.replace('if (!cpu_visible) return 1;', 'if (!storage.visible) return 1;')
old=old.replace('pool_index_host_snapshot_create(size, &mapped)','pool_index_host_snapshot_create(storage.size, &mapped)')
old=old.replace('vk_exec_host_input_begin(input->native, &input->span, address, size, read, &hold)',
                'vk_exec_host_input_begin(input->native, &input->span, storage.addr, storage.size, read, &hold)')
old=old.replace('memcpy(mapped.pMappedData, hold.bytes, size);','memcpy(mapped.pMappedData, hold.bytes, storage.size);')
a=old.index('    if (input->bytes) {')
old=old[:a]+"""    if (input->kind == POOL_INDEX_INLINE)
        return upd_read_uniform(ex, input->bound.addr + byte_offset, sizeof *out, out) == VK_EXEC_UNIFORM_UPDATE_READY;
"""+old[a:]
a=old.index('        if (!valid || !input->descriptor.buffer) {',old.index('static int pool_index_bind_input('))
old=old[:a]+"""        if (valid && input->kind == POOL_INDEX_INLINE && !input->recorded) {
            VkMemSpanCapture *hold = vk_mem_span_capture_retain(input->native);
            valid = vk_mem_span_record_input(hold, &input->span);
            if (valid) vk_exec_record_native_input_provider(ex, &hold);
            vk_mem_span_capture_release(&hold);
        }
"""+old[a:]
old=old.replace('    if (!inputs && !(draw->pool_index_inputs = inputs = calloc(1, sizeof *inputs))) return 0;',
                '    if (!inputs) return 0;')
old=old.replace('!pool_index_inputs_current(ex, draw)','!vk_exec_pool_index_inputs_current(ex, draw)')
# Telemetry from the archive overlay is diagnostic only. Required errors still use the actual binder disposition.
old='\n'.join(line for line in old.splitlines() if 'pool_index_trace(' not in line and
        'int cpu_visible = vk_mem_span_input_cpu_visible' not in line)
old=old.replace('    for (uint32_t i = 0; i < count; i++)\n    if (progress', '    if (progress')
def once(s,a,b):
 assert s.count(a)==1,(s.count(a),a)
 return s.replace(a,b,1)
def draw(s):
 s=once(s,'static VkDescriptorBufferInfo ubo_info_for(','''static int pool_index_bind_active(const VkExec *);
static int pool_index_bind_layout(VkExec *, const VkPipeInfo *);
static int pool_index_bind_input(VkExec *, int stage, int slot, const GfxShaderRes *, VkDescriptorBufferInfo *);
static VkDescriptorBufferInfo ubo_info_for(''')
 s=once(s,'    if (required && effect_uniform_descriptor(ex, st, slot, &captured)) {',
          '    if (required && pool_index_bind_input(ex, st, slot, NULL, &captured)) return captured;\n'
          '    if (required && effect_uniform_descriptor(ex, st, slot, &captured)) {')
 s=once(s,'    if (effect_storage_descriptor(ex,st,r,written,&captured)) return captured;',
          '    if (!written && pool_index_bind_input(ex, st, -1, r, &captured)) return captured;\n'
          '    if (effect_storage_descriptor(ex,st,r,written,&captured)) return captured;')
 s=once(s,'    int exact_inputs=compare || graphics_samples_active() ||','''    int pool_inputs = pool_index_bind_active(ex);
    if (pool_inputs && !pool_index_bind_layout(ex, info)) {
        binding_manifest_cancel(ex);
        cx->B.res_valid = 0;
        vk_exec_required_graphics_unavailable(ex, 0, "finite pool index inputs no longer match the bound draw");
        PC_END(cx, prep_bind_start);
        return;
    }
    int exact_inputs=pool_inputs || compare || graphics_samples_active() ||''')
 s=once(s,'struct VkExecGraphicsDraw {\n    const prog_t *program;',
    types+'\n\nstruct VkExecGraphicsDraw {\n    PoolIndexInputs *pool_index_inputs;\n    const prog_t *program;')
 s=once(s,'static _Thread_local VkExecPoolBindScope pool_binding;',
    'static _Thread_local VkExecPoolBindScope pool_binding;\n\n'+old+'\n')
 s=once(s,'''    if (draw->fallback) return mfb_draw_current(ex, draw, 1);
    if (draw->compatibility)''','''    if (draw->pool_index_inputs && draw->pool_index_inputs->finite && !vk_exec_pool_index_inputs_current(ex, draw)) return 0;
    if (draw->fallback) return mfb_draw_current(ex, draw, 1);
    if (draw->compatibility)''')
 s=once(s,'''void vk_exec_graphics_draw_release_gpa_inputs(VkExecGraphicsDraw *draw) {
    if (!draw) return;''','''void vk_exec_graphics_draw_release_gpa_inputs(VkExecGraphicsDraw *draw) {
    if (!draw) return;
    vk_exec_pool_index_inputs_commit(draw, 0);''')
 return s
def exec_c(s):
 piece=(p/'batch-copy.c').read_text(encoding='utf-8-sig').rstrip().replace('pool_native_read_current','device_pointer_current')
 return once(s,'VkMemMirrorInputPolicy vk_exec_mirror_input_policy(',piece+'\n\nVkMemMirrorInputPolicy vk_exec_mirror_input_policy(')
def exec_h(s):
 piece=(p/'batch-copy.h').read_text(encoding='utf-8-sig').rstrip()
 return once(s, '// A copied queue/chunk state becomes',piece+'\n\n// A copied queue/chunk state becomes')
out=p/'modern'
out.mkdir(exist_ok=True)
changes={}
patch=[]
for name,fn in [('vk_exec_draw.c',draw),('vk_exec.c',exec_c),('vk_exec.h',exec_h)]:
 a=Path('runtime',name).read_text()
 b=fn(a)
 (out/name).write_text(b,newline='\n')
 key='runtime/'+name
 changes[key]={'input':hashlib.sha256(Path(key).read_bytes()).hexdigest(),
    'output':hashlib.sha256((out/name).read_bytes()).hexdigest()}
 patch.extend(difflib.unified_diff(a.splitlines(keepends=True),b.splitlines(keepends=True),'a/'+key,'b/'+key))
diff=''.join(patch).encode()
(out/'reviewed.patch').write_bytes(diff)
(out/'hashes.json').write_text(json.dumps({'patch':hashlib.sha256(diff).hexdigest(),'sources':changes},indent=2)+'\n')
