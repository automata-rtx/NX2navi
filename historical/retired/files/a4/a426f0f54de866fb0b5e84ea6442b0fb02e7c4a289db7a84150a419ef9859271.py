from pathlib import Path
from difflib import unified_diff
stage=Path('build/private-compute-descriptors')
patch=[]
def edit(name, changes):
    source=Path(name).read_bytes()
    before=source.decode().replace('\r\n','\n')
    after=before
    for old,new in changes:
        assert after.count(old)==1,(name,old,after.count(old))
        after=after.replace(old,new,1)
    data=(after.replace('\n','\r\n') if b'\r\n' in source else after).encode()
    (stage/'edit'/name).write_bytes(data)
    patch.extend(unified_diff(source.decode().splitlines(True),data.decode().splitlines(True),'a/'+name,'b/'+name))

edit('runtime/vk_exec.h',[
('''typedef struct VkExecDispatchImages VkExecDispatchImages;
typedef struct VkExecBufferScratchReceipt VkExecBufferScratchReceipt;
typedef struct VkExecDispatch {''','''typedef struct VkExecDispatchImages VkExecDispatchImages;
typedef struct VkExecBufferScratchReceipt VkExecBufferScratchReceipt;
typedef struct {
    struct CbRes *owner;
    const VkPipeInfo *info;
    uint64_t ordinal;
    struct DrawDescriptorCell *set[2];
    VkResult refusal;
    uint32_t refused_set;
} DrawDescriptorGrant;

typedef struct VkExecDispatch {'''),
('''    VkExecDispatchImages *selection;
    VkExecBufferScratchReceipt *scratch;
''','''    VkExecDispatchImages *selection;
    VkExecBufferScratchReceipt *scratch;
    DrawDescriptorGrant descriptors;
'''),
])
edit('runtime/vk_exec_draw.c',[
('''typedef struct {
    CbRes *owner;
    const VkPipeInfo *info;
    uint64_t ordinal;
    DrawDescriptorCell *set[2];
} DrawDescriptorGrant;

''',''),
('''static int draw_descriptor_grant_current(const VkExec *ex, const VkPipeInfo *info, const DrawDescriptorGrant *grant) {
    if (grant->info != info || grant->ordinal != ex->resource_op) return 0;''','''static int draw_descriptor_grant_current(const VkExec *ex, const VkPipeInfo *info, const DrawDescriptorGrant *grant,
                                         uint64_t ordinal) {
    if (grant->info != info || grant->ordinal != ordinal) return 0;'''),
('''draw_descriptor_grant_current(ex, draw->use.info, &draw->descriptors)''',
'''draw_descriptor_grant_current(ex, draw->use.info, &draw->descriptors, ex->resource_op)'''),
('''static VkExecGraphicsResult graphics_descriptors_ready(VkExec *ex, VkExecGraphicsDraw *draw, int ordered) {
    DrawDescriptorGrant *grant = &draw->descriptors;
    const VkPipeInfo *info = draw->use.info;
    if (grant->info && (grant->info != info || grant->ordinal != ex->resource_op))
        draw_descriptor_grant_release(grant);
    grant->info = info;
    grant->ordinal = ex->resource_op;
    uint32_t mask = draw_descriptor_set_mask(info);
    if (!mask) return VK_EXEC_GRAPHICS_READY;
    if (!grant->owner) grant->owner = cb_res(ex);
    if (grant->owner->fence != ex->fence)
        return graphics_descriptor_failure(draw, UINT32_MAX, VK_EXEC_GRAPHICS_INVALIDATED, VK_ERROR_VALIDATION_FAILED_EXT);
''','''static VkExecGraphicsResult draw_descriptor_grant_prepare(VkExec *ex, const VkPipeInfo *info,
                                                           DrawDescriptorGrant *grant, int ordered) {
    if (grant->info && (grant->info != info || grant->ordinal != ex->resource_op))
        draw_descriptor_grant_release(grant);
    grant->info = info;
    grant->ordinal = ex->resource_op;
    grant->refusal = VK_SUCCESS;
    grant->refused_set = UINT32_MAX;
    uint32_t mask = draw_descriptor_set_mask(info);
    if (!mask) return VK_EXEC_GRAPHICS_READY;
    if (!grant->owner) grant->owner = cb_res(ex);
    if (grant->owner->fence != ex->fence) {
        grant->refusal = VK_ERROR_VALIDATION_FAILED_EXT;
        return VK_EXEC_GRAPHICS_INVALIDATED;
    }
'''),
('''            return graphics_descriptor_failure(draw, i, VK_EXEC_GRAPHICS_UNAVAILABLE, result);
        }
    }
    return VK_EXEC_GRAPHICS_READY;
}
''','''            grant->refused_set = i;
            grant->refusal = result;
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        }
    }
    return VK_EXEC_GRAPHICS_READY;
}

static VkExecGraphicsResult graphics_descriptors_ready(VkExec *ex, VkExecGraphicsDraw *draw, int ordered) {
    DrawDescriptorGrant *grant = &draw->descriptors;
    VkExecGraphicsResult result = draw_descriptor_grant_prepare(ex, draw->use.info, grant, ordered);
    if (grant->refusal != VK_SUCCESS)
        return graphics_descriptor_failure(draw, grant->refused_set, result, grant->refusal);
    return result;
}
'''),
('''static int dispatch_bind_selected_resources(VkExec *ex, uint32_t opcode, const GfxShader *shader,
                                              const VkPipeInfo *info) {
    const VkExecDispatch *dispatch = dispatch_current;''','''static int dispatch_bind_selected_resources(VkExec *ex, uint32_t opcode, const GfxShader *shader,
                                              const VkPipeInfo *info) {
    VkExecDispatch *dispatch = dispatch_current;'''),
('''    VkExecPoolBindScope previous = vk_exec_pool_bind_enter((VkExecPoolBindScope){
        .info = info->pool ? info : NULL, .grant = grant, .opcode = opcode});
    bind_resources(ex, info);
    vk_exec_pool_bind_enter(previous);''','''    VkExecPoolBindScope previous = vk_exec_pool_bind_enter((VkExecPoolBindScope){
        .info = info->pool ? info : NULL, .grant = grant, .opcode = opcode});
    DrawDescriptorGrant *prior_descriptors = descriptor_binding_grant;
    descriptor_binding_grant = dispatch ? &dispatch->descriptors : NULL;
    bind_resources(ex, info);
    descriptor_binding_grant = prior_descriptors;
    vk_exec_pool_bind_enter(previous);'''),
('''void vk_exec_dispatch_cancel(VkExecDispatch *dispatch) {
    buffer_scratch_cancel(&dispatch->scratch);''','''void vk_exec_dispatch_cancel(VkExecDispatch *dispatch) {
    draw_descriptor_grant_release(&dispatch->descriptors);
    buffer_scratch_cancel(&dispatch->scratch);'''),
('''VkExecGraphicsResult vk_exec_dispatch_prepare_native_inputs(VkExec *ex, VkExecDispatch *dispatch,
    RcRegistryPosition attempted, VkExecGpaSampleScope **pending) {
    if (pending) *pending = NULL;''','''VkExecGraphicsResult vk_exec_dispatch_prepare_native_inputs(VkExec *ex, VkExecDispatch *dispatch,
    RcRegistryPosition attempted, VkExecGpaSampleScope **pending) {
    if (pending) *pending = NULL;
    if (dispatch) dispatch->descriptors.refusal = VK_SUCCESS;'''),
('''    if (result == VK_EXEC_GRAPHICS_READY && !dispatch_read_current(ex, dispatch)) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    return result;
}

void vk_exec_dispatch_validate''','''    if (result == VK_EXEC_GRAPHICS_READY && !dispatch_read_current(ex, dispatch)) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    if (result == VK_EXEC_GRAPHICS_READY)
        result = draw_descriptor_grant_prepare(ex, dispatch->info, &dispatch->descriptors, 1);
    if (result == VK_EXEC_GRAPHICS_READY && !dispatch_read_current(ex, dispatch)) return VK_EXEC_GRAPHICS_INVALIDATED;
    return result;
}

void vk_exec_dispatch_validate'''),
('''        (dispatch->info->pool && pool_on() && !shader_skipped(dispatch->shader) &&
         !vk_exec_pool_grant_current(ex, dispatch->pool_grant))) {''','''        (!shader_skipped(dispatch->shader) && (!dispatch->info->pool || pool_on()) &&
         (!draw_descriptor_grant_current(ex, dispatch->info, &dispatch->descriptors, dispatch->read_position.ordinal / 2) ||
          (dispatch->info->pool && !vk_exec_pool_grant_current(ex, dispatch->pool_grant))))) {'''),
('''vk_exec_required_graphics_unavailable(ex, 0, "prepared graphics descriptor layout changed");''',
'''vk_exec_required_graphics_unavailable(ex, 0, "prepared descriptor layout changed");'''),
])
edit('runtime/vk_exec.c',[
('''        rt_log("vk: required dispatch input preparation failed (op %u, submission %llu, operation %llu, status %d)",
               h->op, (unsigned long long)input.scene, (unsigned long long)operation, (int)result);''','''        if (dispatch->descriptors.refusal != VK_SUCCESS)
            rt_log("vk: required compute descriptor grant failed (op %u, submission %llu, operation %llu, program %llu, "
                   "set %u, Vulkan %d, status %d)", h->op, (unsigned long long)input.scene, (unsigned long long)operation,
                   (unsigned long long)dispatch->program_serial, dispatch->descriptors.refused_set,
                   (int)dispatch->descriptors.refusal, (int)result);
        else
            rt_log("vk: required dispatch input preparation failed (op %u, submission %llu, operation %llu, status %d)",
                   h->op, (unsigned long long)input.scene, (unsigned long long)operation, (int)result);'''),
])
(stage/'compute-descriptors.patch').write_bytes(''.join(patch).encode())
