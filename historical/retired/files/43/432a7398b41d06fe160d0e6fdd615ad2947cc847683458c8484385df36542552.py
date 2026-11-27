from pathlib import Path
root=Path('build/private-buffer-source/runtime')
def splice(name,transform):
    p=root/name
    p.write_text(transform(p.read_text()))
def one(s, old, new):
    assert s.count(old)==1, (old,s.count(old))
    return s.replace(old,new)
def header(s):
    old='void vk_mem_span_capture_release(VkMemSpanCapture **);\n'
    return one(s,old,old+'''// Prepare an exact buffer binding where recording cannot select an alternative mirror.
RcRegistryResult vk_mem_span_native_input(uint64_t address, uint64_t size, int clamp, VkMemSpan *,
                                          VkMemSpanCapture **);
int vk_mem_span_record_input(const VkMemSpanCapture *, const VkMemSpan *);
''')
def memory(s):
    s=one(s,'    uint64_t address, size, mirror_incarnation;','    uint64_t address, size, mirror_incarnation;\n    int direct_input;')
    s=one(s,'    if (window->kind == POOL_IMPORT) {\n        VkBuffer buffer = window->buf;',
        '''    if (window->kind == POOL_IMPORT) {
        if (capture->direct_input && vk_mirror_on && window->mstate != MS_REFUSED) return 0;
        VkBuffer buffer = window->buf;''')
    s=one(s,'''VkMemSpanCapture *vk_mem_span_capture(uint64_t address, uint64_t size, const VkMemSpan *selected) {
    if (!size || !selected || !selected->buffer || selected->avail < size) return NULL;
    VkMemSpanCapture *capture = calloc(1, sizeof *capture);
    if (!capture) return NULL;
    capture->address = address;
    capture->size = size;
    capture->selected = *selected;''',
        '''static VkMemSpanCapture *span_capture_create(uint64_t address, uint64_t size, const VkMemSpan *selected,
                                              int direct_input, RcRegistryResult *result) {
    *result = RC_REGISTRY_INVALID;
    if (!size || !selected || !selected->buffer || selected->avail < size) return NULL;
    VkMemSpanCapture *capture = calloc(1, sizeof *capture);
    if (!capture) { *result = RC_REGISTRY_CAPACITY; return NULL; }
    capture->address = address;
    capture->size = size;
    capture->selected = *selected;
    capture->direct_input = direct_input;''')
    s=one(s,'''    capture->window = window;
    if (window && window->kind == POOL_IMPORT) {''',
        '''    capture->window = window;
    *result = RC_REGISTRY_STALE;
    if (direct_input && window && window->kind == POOL_IMPORT && vk_mirror_on && window->mstate != MS_REFUSED) {
        *result = RC_REGISTRY_UNSUPPORTED;
    } else if (window && window->kind == POOL_IMPORT) {''')
    s=one(s,'''    if (captured) return capture;
    mem_backing_release(&capture->host);''',
        '''    if (captured) { *result = RC_REGISTRY_OK; return capture; }
    mem_backing_release(&capture->host);''')
    marker='int vk_mem_span_capture_current(const VkMemSpanCapture *capture, const VkMemSpan *selected) {'
    return one(s,marker,'''VkMemSpanCapture *vk_mem_span_capture(uint64_t address, uint64_t size, const VkMemSpan *selected) {
    RcRegistryResult result;
    return span_capture_create(address, size, selected, 0, &result);
}

RcRegistryResult vk_mem_span_native_input(uint64_t address, uint64_t size, int clamp, VkMemSpan *span,
                                          VkMemSpanCapture **owned) {
    VkMemSpan selected;
    if (*owned || !address || (!clamp && !size)) return RC_REGISTRY_INVALID;
    if (!vk_mem_lookup(address, clamp ? 1 : size, &selected)) return RC_REGISTRY_UNSUPPORTED;
    uint64_t extent = clamp && (!size || size > selected.avail) ? selected.avail : size;
    RcRegistryResult result;
    VkMemSpanCapture *capture = span_capture_create(address, extent, &selected, 1, &result);
    if (!capture) return result;
    *owned = capture;
    selected.avail = extent;
    *span = selected;
    return RC_REGISTRY_OK;
}

int vk_mem_span_record_input(const VkMemSpanCapture *capture, const VkMemSpan *selected) {
    if (!capture || !capture->direct_input) return 0;
    plat_mutex_lock_shared(&pool_lock);
    int current = span_capture_match(capture, selected);
    if (current && capture->window->smap && !capture->window->stouched) shadow_touch(capture->window);
    plat_mutex_unlock_shared(&pool_lock);
    return current;
}

'''+marker)
splice('vk.h',header)
splice('vk_memory.c',memory)
