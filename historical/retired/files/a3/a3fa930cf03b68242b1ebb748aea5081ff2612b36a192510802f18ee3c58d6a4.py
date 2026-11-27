from pathlib import Path
d=Path('build/private-buffer-source/runtime')
def edit(name,fn):
    p=d/name
    p.write_text(fn(p.read_text()))
def one(s,a,b):
    assert s.count(a)==1, (a,s.count(a))
    return s.replace(a,b)
def header(s):
    a='int vk_mem_span_record_input(const VkMemSpanCapture *, const VkMemSpan *);'
    return one(s,a,a+'\nvoid *vk_mem_span_take_input_provider(VkMemSpanCapture **); // retained native provider, released by batch')
def memory(s):
    s=one(s,'    int direct_input;\n};\n\nstatic int host_interval_vectors_match',
        '''    int direct_input;
    uint32_t device_count;
    RcInterval *device_intervals;
    RcInterval device_single;
};

static int host_interval_vectors_match''')
    s=one(s,'    return rc_backing_capture_current(pool_backings, capture->mapping);','''    if (capture->direct_input)
        return rc_backing_map_intervals_current(pool_backings, window->map, capture->device_intervals,
                                                 capture->device_count, capture->address, capture->size);
    return rc_backing_capture_current(pool_backings, capture->mapping);''')
    marker='static VkMemSpanCapture *span_capture_create(uint64_t address, uint64_t size, const VkMemSpan *selected,'
    s=one(s,marker,'''// The native ref pins the allocation itself. The mapping receipt is immutable metadata and does not
// occupy a backing-store capture slot for every draw in a preplanned group.
static RcBackingResult span_input_device_map(VkMemSpanCapture *capture) {
    PoolRec *window = capture->window;
    uint32_t count;
    RcBackingResult result = rc_backing_map_intervals(pool_backings, window->map, capture->address, capture->size,
                                                       NULL, 0, &count);
    if (result != RC_BACKING_OK) return result;
    if (!count) return RC_BACKING_INVALID;
    RcInterval *intervals = count == 1 ? &capture->device_single : calloc(count, sizeof *intervals);
    if (!intervals) return RC_BACKING_CAPACITY;
    result = rc_backing_map_intervals(pool_backings, window->map, capture->address, capture->size,
                                     intervals, count, &capture->device_count);
    if (result == RC_BACKING_OK) capture->device_intervals = intervals;
    else if (intervals != &capture->device_single) free(intervals);
    return result;
}

'''+marker)
    s=one(s,'''            RcBackingResult mapped = rc_backing_capture(pool_backings, window->map, address, size,
                                                         RC_BACKING_REQUIRE_MAPPED, &capture->mapping);''',
        '''            RcBackingResult mapped = direct_input ? span_input_device_map(capture) :
                rc_backing_capture(pool_backings, window->map, address, size, RC_BACKING_REQUIRE_MAPPED,
                                   &capture->mapping);''')
    s=one(s,'''void vk_mem_span_capture_release(VkMemSpanCapture **owned) {
    if (!owned || !*owned) return;
    VkMemSpanCapture *capture = *owned;
    *owned = NULL;
    rc_backing_capture_release(&capture->mapping);
    mem_backing_release(&capture->host);
    VkCtx *c = vk_ctx();
    if (capture->provider != capture->window) destroy_rec(c, capture->provider);
    destroy_rec(c, capture->window);
    free(capture);
}''',
        '''static void span_capture_dispose(VkMemSpanCapture *capture, int keep_provider) {
    rc_backing_capture_release(&capture->mapping);
    mem_backing_release(&capture->host);
    if (capture->device_intervals != &capture->device_single) free(capture->device_intervals);
    VkCtx *c = vk_ctx();
    if (!keep_provider && capture->provider != capture->window) destroy_rec(c, capture->provider);
    if (!keep_provider || capture->provider != capture->window) destroy_rec(c, capture->window);
    free(capture);
}

void vk_mem_span_capture_release(VkMemSpanCapture **owned) {
    if (!owned || !*owned) return;
    VkMemSpanCapture *capture = *owned;
    *owned = NULL;
    span_capture_dispose(capture, 0);
}

void *vk_mem_span_take_input_provider(VkMemSpanCapture **owned) {
    if (!owned || !*owned || !(*owned)->direct_input) return NULL;
    VkMemSpanCapture *capture = *owned;
    *owned = NULL;
    PoolRec *provider = capture->provider;
    span_capture_dispose(capture, 1);
    return provider;
}''')
    return s
def draw(s):
    s=one(s,'''    int npools, cpools;
    Range *written;''','''    int npools, cpools;
    void **input_providers;    // native allocations referenced by recorded vertex/index bindings
    int ninput_providers, cinput_providers;
    Range *written;''')
    s=one(s,'''    vk_texture_publication_release(r->images);
    free(r->written), free(r->pools), free(r->chunks), free(r);''',
        '''    vk_texture_publication_release(r->images);
    for (int i = 0; i < r->ninput_providers; i++) vk_mem_recorded_provider_release(r->input_providers[i]);
    free(r->input_providers);
    free(r->written), free(r->pools), free(r->chunks), free(r);''')
    marker='static int graphics_argument_use(VkExec *ex, uint32_t opcode, uint64_t address, uint64_t size,'
    s=one(s,marker,'''static void graphics_record_input_provider(VkExec *ex, VkMemSpanCapture **hold) {
    CbRes *resources = cb_res(ex);
    void *provider = vk_mem_span_take_input_provider(hold);
    if (!provider) rt_fatal("vk: recorded graphics binding had no owned native provider");
    for (int i = 0; i < resources->ninput_providers; i++) {
        if (resources->input_providers[i] != provider) continue;
        vk_mem_recorded_provider_release(provider);
        return;
    }
    if (resources->ninput_providers == resources->cinput_providers)
        resources->input_providers = grow(resources->input_providers, &resources->cinput_providers,
                                           sizeof *resources->input_providers);
    resources->input_providers[resources->ninput_providers++] = provider;
}

'''+marker)
    s=one(s,'if (vertex->hold) graphics_argument_record(ex, &vertex->hold);',
        'if (vertex->hold) graphics_record_input_provider(ex, &vertex->hold);')
    return one(s,'graphics_argument_record(ex, &draw->index_hold);',
                 'graphics_record_input_provider(ex, &draw->index_hold);')
edit('vk.h',header)
edit('vk_memory.c',memory)
edit('vk_exec_draw.c',draw)
