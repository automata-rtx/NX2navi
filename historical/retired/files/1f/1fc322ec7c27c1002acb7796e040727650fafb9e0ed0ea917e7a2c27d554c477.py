from pathlib import Path
p=Path('build/private-optional-mirror/runtime/vk_memory.c')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
one('''    _Atomic uint32_t mirror_checked_sub; // one optional decision at first demand in a submission
    struct PoolRec''',
    '''    _Atomic uint32_t mirror_checked_sub; // one optional decision at first demand in a submission
    _Atomic uint64_t mirror_import_only_scene; // an ordered demand retained the import for this mirror scene
    struct PoolRec''')
s=s.replace('pending_mirror_scene','import_mirror_scene').replace('mirror_pending_scene','mirror_import_scene')
a='''RcRegistryResult vk_mem_span_native_input(uint64_t address, uint64_t size, int clamp, VkMemSpan *span,
                                          VkMemSpanCapture **owned) {'''
b='''static int mirror_prepare_input(const VkMemSpanCapture *, const VkMemSpan *, VkMemMirrorInputPolicy);

RcRegistryResult vk_mem_span_prepare_native_input(uint64_t address, uint64_t size, int clamp, VkMemMirrorInputPolicy policy,
                                                  VkMemSpan *span, VkMemSpanCapture **owned) {'''
one(a,b)
one('''    VkMemSpanCapture *capture = span_capture_create(address, extent, &selected, 1, &result);
    if (!capture) return result;
    *owned = capture;''',
    '''    VkMemSpanCapture *capture = span_capture_create(address, extent, &selected, 1, &result);
    if (!capture && result == RC_REGISTRY_UNSUPPORTED && policy != VK_MEM_MIRROR_EXISTING &&
        vk_mirror_on && selected.pool) {
        RcRegistryResult pinned;
        VkMemSpanCapture *import = span_capture_create(address, extent, &selected, 0, &pinned);
        if (import && mirror_prepare_input(import, &selected, policy))
            capture = span_capture_create(address, extent, &selected, 1, &result);
        else if (pinned != RC_REGISTRY_OK) result = pinned;
        vk_mem_span_capture_release(&import);
    }
    if (!capture) return result;
    *owned = capture;''')
one('''    span->avail = extent;
    return RC_REGISTRY_OK;
}

static int span_record_mirror_input''',
    '''    span->avail = extent;
    return RC_REGISTRY_OK;
}

RcRegistryResult vk_mem_span_native_input(uint64_t address, uint64_t size, int clamp, VkMemSpan *span,
                                          VkMemSpanCapture **owned) {
    return vk_mem_span_prepare_native_input(address, size, clamp, VK_MEM_MIRROR_EXISTING, span, owned);
}

static int span_record_mirror_input''')
one('''// A failed optional mirror preparation chooses the import for this whole mirror scene.
static uint64_t mirror_import_scene(const PoolRec *pool) {
    return pool->mstate == MS_PENDING && pool->mirror_checked_sub == msub ? (uint64_t)msub + 1 : 0;
}''',
    '''// Optional admission can leave the import established for the whole current mirror scene.
static uint64_t mirror_import_scene(const PoolRec *pool) {
    uint64_t scene = (uint64_t)msub + 1;
    int state = pool->mstate;
    if (state != MS_NONE && state != MS_PENDING) return 0;
    return pool->mirror_import_only_scene == scene || (state == MS_PENDING && pool->mirror_checked_sub == msub) ?
           scene : 0;
}''')
marker='// use_lock precedes the pool topology lock, as in mirror creation.'
one(marker,'''static int mirror_prepare_input(const VkMemSpanCapture *source, const VkMemSpan *selected, VkMemMirrorInputPolicy policy) {
    // This caller is the ordered scene recorder. A speculative or still-shared pass cannot mutate provider choice.
    if (vk_exec_shared() || vk_sync_stopping() || vk_device_is_lost() ||
        !vk_mem_span_capture_current(source, selected)) return 0;
    PoolRec *pool = source->window;
    if (pool->kind != POOL_IMPORT || pool->mstate == MS_CREATING) return 0;
    if (pool->mstate == MS_ON || pool->mstate == MS_REFUSED || mirror_import_scene(pool)) return 1;
    if (policy == VK_MEM_MIRROR_PREPARE && pool->host_backing && mem_backing_current(pool->host_backing)) {
        // The initial upload covers the full native import, and GPA publication must follow the earlier GPU prefix.
        VkMemSpan prepared = *selected;
        mem_use_locked(&prepared);
    }
    if (pool->mstate == MS_NONE || pool->mstate == MS_PENDING)
        pool->mirror_import_only_scene = (uint64_t)msub + 1;
    return 1;
}

'''+marker)
p.write_text(s)
p=Path('build/private-optional-mirror/runtime/vk_exec_draw.c')
s=p.read_text()
one('''static VkExecGraphicsResult graphics_arguments(VkExec *ex, VkExecGraphicsDraw *draw) {''',
    '''static VkExecGraphicsResult graphics_arguments(VkExec *ex, VkExecGraphicsDraw *draw, VkMemMirrorInputPolicy policy) {''')
one('''RcRegistryResult selected = vk_mem_span_native_input(d->ibuf, bytes, 0, &draw->index, &draw->index_hold);''',
    '''RcRegistryResult selected = vk_mem_span_prepare_native_input(d->ibuf, bytes, 0, policy,
                                                                       &draw->index, &draw->index_hold);''')
one('''static VkExecGraphicsResult graphics_vertices_select(const VkExec *ex, VkExecGraphicsDraw *draw) {''',
    '''static VkExecGraphicsResult graphics_vertices_select(const VkExec *ex, VkExecGraphicsDraw *draw,
                                                      VkMemMirrorInputPolicy policy) {''')
one('''RcRegistryResult result = vk_mem_span_native_input(vertex->input.address, vertex->input.size, 1,
                                                            &vertex->span, &vertex->hold);''',
    '''RcRegistryResult result = vk_mem_span_prepare_native_input(vertex->input.address, vertex->input.size, 1,
                                                                    policy, &vertex->span, &vertex->hold);''')
one('''    VkExecGraphicsResult result = graphics_arguments(ex, draw);''',
    '''    VkMemMirrorInputPolicy mirror_policy = vk_exec_mirror_input_policy(ex, ordered);
    VkExecGraphicsResult result = graphics_arguments(ex, draw, mirror_policy);''')
one('''    result = graphics_vertices_select(ex, draw);''',
    '''    result = graphics_vertices_select(ex, draw, mirror_policy);''')
p.write_text(s)
