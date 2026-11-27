from pathlib import Path
import difflib,hashlib,json
out=Path("build/private-graphics-device-pointer")
base=Path("D:/NX2NaviPrivateDiagnostics/resource-path-image-lifetime/pool-modern-joint/pair")
name='vk_exec_draw.c'
s=(out/name).read_text()
def once(s,x,y):
    assert s.count(x)==1,(s.count(x),x)
    return s.replace(x,y,1)
s=once(s,'    uint32_t pointer_count;\n    VkPipeState state;', '    uint32_t pointer_count;\n    int pointer_target_refused;\n    VkPipeState state;')
s=once(s,'    draw->pointer_count = 0;\n    memset(draw->pointer_shaders,',
       '    draw->pointer_count = 0;\n    draw->pointer_target_refused = 0;\n    memset(draw->pointer_shaders,')
s=once(s,'    PoolIndexSnapshot *snapshots[VK_EXEC_NATIVE_INPUT_COPY_LIMIT];\n    uint32_t count;',
       '    PoolIndexSnapshot *snapshots[VK_EXEC_NATIVE_INPUT_COPY_LIMIT];\n    uint32_t count;\n    int recorded;')
s=once(s,'    PoolIndexBatchOwner *owner = context;\n    for', '    PoolIndexBatchOwner *owner = context;\n    owner->recorded = 1;\n    for')
s=once(s,'    for (uint32_t i = 0; i < owner->count; i++) pool_index_snapshot_record(fence, owner->snapshots[i]);',
       '    for (uint32_t i = 0; i < owner->count; i++)\n        if (owner->snapshots[i]) pool_index_snapshot_record(fence, owner->snapshots[i]);')
s=once(s,'''    PoolIndexInput *input;
    VkBufferCreateInfo info;''','''    PoolIndexInput *input;
    DeviceStoragePointer *pointer;
    VkBufferCreateInfo info;''')
s=once(s,'''int vk_exec_pool_index_inputs_resolve(VkExec *ex, VkExecGraphicsDraw *draw) {
    PoolIndexInputs *inputs = draw->pool_index_inputs;
    if (!inputs) return 0;''','''static int graphics_device_inputs_pending(const VkExecGraphicsDraw *draw) {
    for (uint32_t i = 0; i < draw->pointer_count; i++)
        if (!draw->pointer_sources[i].prepared) return 1;
    return 0;
}

int vk_exec_pool_index_inputs_resolve(VkExec *ex, VkExecGraphicsDraw *draw) {
    PoolIndexInputs *inputs = draw->pool_index_inputs;''')
a=s.index('int vk_exec_pool_index_inputs_resolve(')
z=s.index('int vk_exec_pool_index_read_word(',a)
x=s[a:z]
x=once(x,'''    for (uint32_t i = 0; i < inputs->count; i++) {''','''    for (uint32_t i = 0; inputs && i < inputs->count; i++) {''')
x=once(x,'''        item->input = input;
        item->info''','''        item->input = input;
        item->pointer = NULL;
        item->info''')
x=once(x,'''    if (!count) return 0;
    PoolIndexReadback''','''    request.required = !count && draw->pointer_count != 0;
    for (uint32_t i = 0; i < draw->pointer_count; i++) {
        DeviceStoragePointer *pointer = &draw->pointer_sources[i];
        if (pointer->prepared) continue;
        if (count == VK_EXEC_NATIVE_INPUT_COPY_LIMIT || !device_storage_pointer_current(pointer)) return 0;
        PoolIndexCopyPreparation *item = &plan[count++];
        *item = (PoolIndexCopyPreparation){.pointer=pointer};
        for (uint32_t j = 0; j < 2; j++, readback_bytes += 4)
            item->words[j] = (VkBufferCopy){(VkDeviceSize)j * 4, readback_bytes, 4};
    }
    if (!count) return 1;
    PoolIndexReadback''')
x=once(x,'''resource_core_budget_reserve(request.producer, 0, &peak, &joint)''','''resource_core_budget_reserve(request.producer, request.required, &peak, &joint)''')
x=once(x,'''        PoolIndexCopyPreparation *item = &plan[i];
        PoolIndexInput *input = item->input;
        PoolIndexSnapshot''','''        PoolIndexCopyPreparation *item = &plan[i];
        PoolIndexInput *input = item->input;
        if (item->pointer) {
            DeviceStoragePointer *pointer = item->pointer;
            copies[i] = (VkExecNativeInputCopy){&pointer->span,pointer->capture,pointer->ranges,pointer->count,
                VK_NULL_HANDLE,sizeof pointer->value,item->words,2};
            continue;
        }
        PoolIndexSnapshot''')
x=once(x,'''vk_staging_prepare_allocate(&readback->stage, &joint, 0)''','''vk_staging_prepare_allocate(&readback->stage, &joint, request.required)''')
x=once(x,'''    for (uint32_t i = 0; i < count; i++) {
        PoolIndexInput *input = plan[i].input;
        const uint8_t *words = readback->stage.map;
        memcpy(input->words, words + plan[i].words[0].dstOffset, (size_t)input->word_count * 4);''','''    for (uint32_t i = 0; i < count; i++) {
        DeviceStoragePointer *pointer = plan[i].pointer;
        if (!pointer) continue;
        const uint8_t *words = readback->stage.map;
        memcpy(&pointer->value, words + plan[i].words[0].dstOffset, sizeof pointer->value);
        if (pointer->value && !effect_storage_capture_span(pointer->resource, pointer->value, 0,
            vk_exec_mirror_input_policy(ex, 1), &pointer->output)) {
            draw->pointer_target_refused = 1;
            goto fail;
        }
        pointer->prepared = 1;
    }
    for (uint32_t i = 0; i < count; i++) {
        PoolIndexInput *input = plan[i].input;
        if (!input) continue;
        const uint8_t *words = readback->stage.map;
        memcpy(input->words, words + plan[i].words[0].dstOffset, (size_t)input->word_count * 4);''')
x=once(x,'''    if (progress != VK_SYNC_PROGRESS_COMPLETE) goto fail;''','''    if (progress != VK_SYNC_PROGRESS_COMPLETE) {
        if (owner.recorded && graphics_device_inputs_pending(draw)) draw->pointer_target_refused = 1;
        goto fail;
    }''')
x=once(x,'''    if (result != VK_SUCCESS) goto fail;
    for (uint32_t i = 0; i < count; i++) {
        DeviceStoragePointer *pointer''','''    if (result != VK_SUCCESS) {
        if (graphics_device_inputs_pending(draw)) draw->pointer_target_refused = 1;
        goto fail;
    }
    for (uint32_t i = 0; i < count; i++) {
        DeviceStoragePointer *pointer''')
s=s[:a]+x+s[z:]
marker='static int graphics_pool_capture_indices('
j=s.index(marker)
s=s[:j]+'''static VkExecGraphicsResult graphics_required_device_inputs(VkExec *ex, VkExecGraphicsDraw *draw) {
    if (draw->pointer_target_refused) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    if (graphics_device_inputs_pending(draw)) {
        // Any optional finite capture was refused before emission. Supply only the required scalar input.
        vk_exec_pool_index_inputs_commit(draw, 0);
        if (!vk_exec_pool_index_inputs_resolve(ex, draw)) {
            if (vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed()) return VK_EXEC_GRAPHICS_STOPPED;
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        }
    }
    if (draw->pointer_count && draw->pass && !vk_exec_graphics_pass_current(ex, draw->pass))
        return VK_EXEC_GRAPHICS_INVALIDATED;
    return VK_EXEC_GRAPHICS_READY;
}

'''+s[j:]
s=once(s,'''    if (available==2) {
        draw->pool_indices''','''    if (available==2 || (available==1 && graphics_device_inputs_pending(draw))) {
        draw->pool_indices''')
s=once(s,'''            graphics_inputs_match(ex,draw->opcode,draw->payload,draw) &&
            (!draw->pass || vk_exec_graphics_pass_current(ex,draw->pass)))
            available=graphics_pool_indices(ex,draw,shaders,&draw->pool_indices);''','''            graphics_inputs_match(ex,draw->opcode,draw->payload,draw))
            available=graphics_pool_indices(ex,draw,shaders,&draw->pool_indices);
        else available=0;''')
s=once(s,'''    int finite = want_finite && graphics_pool_capture_indices(ex, draw, shaders);
    if (finite_only && !finite)''','''    int finite = want_finite && graphics_pool_capture_indices(ex, draw, shaders);
    VkExecGraphicsResult inputs = graphics_required_device_inputs(ex, draw);
    if (inputs != VK_EXEC_GRAPHICS_READY) return inputs;
    if (finite && draw->pass && !vk_exec_graphics_pass_current(ex, draw->pass)) return VK_EXEC_GRAPHICS_INVALIDATED;
    if (finite_only && !finite)''')
a=s.index('static VkExecGraphicsResult graphics_pool_prepare(')
b=s.index('static VkResult graphics_scratch_prepare_indexed(',a)
x=once(s[a:b],'''    if (!draw->use.info->pool) return VK_EXEC_GRAPHICS_READY;''',
              '''    if (!draw->use.info->pool) return graphics_required_device_inputs(ex, draw);''')
s=s[:a]+x+s[b:]
# Actual shader emission is blocked if a source was captured but its scalar value/target never prepared.
s=once(s,'''    if (!device_shader_pointers_current(draw->pointer_sources, draw->pointer_count)) return 0;
    if (draw->fallback)''','''    if (graphics_device_inputs_pending(draw) || !device_shader_pointers_current(draw->pointer_sources, draw->pointer_count))
        return 0;
    if (draw->fallback)''')
# Declaration is after the same-read dependency checks and still before any native shader output.
s=once(s,'''    if (d->native_bindings && graphics_current->pointer_count) {
        d->pointer_sources''','''    if (d->native_bindings && graphics_current->pointer_count) {
        if (graphics_device_inputs_pending(graphics_current))
            rt_fatal("vk: graphics device pointer was declared before its input preparation");
        d->pointer_sources''')
dst=out/'paired-batch'
dst.mkdir(exist_ok=True)
changes={}
patch=[]
core_path=base/'vk_exec.c'
core=core_path.read_text()
a=core.index('VkSyncProgressResult vk_exec_copy_native_inputs(')
b=core.index('VkMemMirrorInputPolicy vk_exec_mirror_input_policy(',a)
copy=(out/'copy-with-scalars.c').read_text().replace('pool_native_read_current','device_pointer_current')
core=core[:a]+copy.rstrip()+'\n\n'+core[b:]
for n,text in ((name,s),('vk_exec.c',core)):
    src=base/n
    path=dst/n
    path.write_text(text,newline='\n')
    rel="runtime/"+n
    changes[rel]={"input":hashlib.sha256(src.read_bytes()).hexdigest(),"output":hashlib.sha256(path.read_bytes()).hexdigest()}
    patch.extend(difflib.unified_diff(src.read_text().splitlines(keepends=True),text.splitlines(keepends=True),'a/'+rel,'b/'+rel))
diff=''.join(patch).encode()
(dst/'reviewed.patch').write_bytes(diff)
(dst/'hashes.json').write_text(json.dumps({'patch':hashlib.sha256(diff).hexdigest(), 'sources':changes},indent=2)+'\n')
