from pathlib import Path
p=Path('build/private-optional-mirror/runtime/vk_exec_draw.c')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
one('''static VkExecGraphicsResult graphics_arguments(VkExec *ex, VkExecGraphicsDraw *draw, VkMemMirrorInputPolicy policy) {''',
    '''static VkExecGraphicsResult graphics_arguments(VkExec *ex, VkExecGraphicsDraw *draw) {''')
one('''RcRegistryResult selected = vk_mem_span_prepare_native_input(d->ibuf, bytes, 0, policy,
                                                                       &draw->index, &draw->index_hold);''',
    '''RcRegistryResult selected = vk_mem_span_native_input(d->ibuf, bytes, 0, &draw->index, &draw->index_hold);''')
one('''    VkMemMirrorInputPolicy mirror_policy = vk_exec_mirror_input_policy(ex, ordered);
    VkExecGraphicsResult result = graphics_arguments(ex, draw, mirror_policy);''',
    '''    VkExecGraphicsResult result = graphics_arguments(ex, draw);''')
marker='static uint32_t graphics_vertex_stream_mask(const VkPipeState *state, const VkPipeInfo *info) {'
one(marker,'''static VkExecGraphicsResult graphics_prepare_index_mirror(VkExecGraphicsDraw *draw, VkMemMirrorInputPolicy policy) {
    if (policy == VK_MEM_MIRROR_EXISTING || draw->opcode != OP_DRAW_IDX || draw->exact_index)
        return VK_EXEC_GRAPHICS_READY;
    const p_draw_idx *index = draw->payload;
    if (index->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE) return VK_EXEC_GRAPHICS_READY;
    uint64_t alignment = 1u << index->itype, bytes = (uint64_t)index->count * alignment;
    VkMemSpan selected;
    VkMemSpanCapture *capture = NULL;
    RcRegistryResult result = vk_mem_span_prepare_native_input(index->ibuf, bytes, 0, policy, &selected, &capture);
    if (result == RC_REGISTRY_STALE) return VK_EXEC_GRAPHICS_INVALIDATED;
    if (result == RC_REGISTRY_CAPACITY) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    if (result == RC_REGISTRY_OK) {
        if (selected.offset % alignment) {
            vk_mem_span_capture_release(&capture);
            return VK_EXEC_GRAPHICS_COMPAT;
        }
        vk_mem_span_capture_release(&draw->index_hold);
        draw->index_hold = capture;
        draw->index = selected;
        draw->exact_index = 1;
    }
    return VK_EXEC_GRAPHICS_READY;
}

'''+marker)
one('''    result = graphics_vertices_select(ex, draw, mirror_policy);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    return graphics_scratch_ready(ex, draw, ordered);''',
    '''    result = graphics_scratch_ready(ex, draw, ordered);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    // The draw and its mandatory resources are now selected. Decide optional mirror publication at this
    // actual boundary; pass or upload preparation above may have populated the part.
    VkMemMirrorInputPolicy mirror_policy = vk_exec_mirror_input_policy(ex, ordered);
    result = graphics_prepare_index_mirror(draw, mirror_policy);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    return graphics_vertices_select(ex, draw, mirror_policy);''')
p.write_text(s)
