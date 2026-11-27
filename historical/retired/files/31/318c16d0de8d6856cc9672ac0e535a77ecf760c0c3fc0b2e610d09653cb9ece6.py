from pathlib import Path
p=Path('build/private-buffer-source/runtime/vk_memory.c')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
one('    uint32_t native_refs;             // Native owner and recorded provider references.',
    '''    uint32_t native_refs;             // Native owner and recorded provider references.
    uint32_t mirror_input_refs;       // Exact selections and recorded work name the installed allocation.''')
s=s.replace('direct_input','native_input')
one('        if (capture->native_input && vk_mirror_on && window->mstate != MS_REFUSED) return 0;',
    '''        if (capture->native_input && !capture->mirror_incarnation && vk_mirror_on &&
            window->mstate != MS_REFUSED) return 0;''')
one('''    if (native_input && window && window->kind == POOL_IMPORT && vk_mirror_on && window->mstate != MS_REFUSED) {
        *result = RC_REGISTRY_UNSUPPORTED;
    } else if (window && window->kind == POOL_IMPORT) {
        capture->provider = window;
        if (window->mstate == MS_ON && selected->buffer == window->mbuf)
            capture->mirror_incarnation = window->mirror_incarnation;''',
    '''    if (native_input && window && window->kind == POOL_IMPORT && vk_mirror_on &&
        window->mstate != MS_ON && window->mstate != MS_REFUSED) {
        *result = RC_REGISTRY_UNSUPPORTED;
    } else if (window && window->kind == POOL_IMPORT) {
        capture->provider = window;
        if (native_input && vk_mirror_on && window->mstate == MS_ON && selected->pool == window &&
            selected->buffer == window->buf) capture->selected.buffer = window->mbuf;
        if (window->mstate == MS_ON && capture->selected.buffer == window->mbuf)
            capture->mirror_incarnation = window->mirror_incarnation;''')
one('''        captured = span_capture_match(capture, selected);
    } else if (window && (window->kind == POOL_PHYS || window->kind == POOL_VIRT)) {''',
    '''        captured = span_capture_match(capture, NULL);
    } else if (window && (window->kind == POOL_PHYS || window->kind == POOL_VIRT)) {''')
one('''    if (captured) {
        pool_native_acquire(window);''',
    '''    if (captured) {
        if (native_input && capture->mirror_incarnation &&
            __atomic_fetch_add(&window->mirror_input_refs, 1, __ATOMIC_RELAXED) == UINT32_MAX)
            rt_fatal("vk: mirror input reference exhausted");
        pool_native_acquire(window);''')
one('''    selected.avail = extent;
    *span = selected;''','''    *span = capture->selected;
    span->avail = extent;''')
one('''int vk_mem_span_record_input(const VkMemSpanCapture *capture, const VkMemSpan *selected) {
    if (!capture || !capture->native_input) return 0;''',
    '''static int span_record_mirror_input(const VkMemSpanCapture *capture, const VkMemSpan *selected);

int vk_mem_span_record_input(const VkMemSpanCapture *capture, const VkMemSpan *selected) {
    if (!capture || !capture->native_input) return 0;
    if (capture->mirror_incarnation) return span_record_mirror_input(capture, selected);''')
marker='static void span_capture_dispose(VkMemSpanCapture *capture, int keep_provider) {'
one(marker,'''static void mirror_input_release(PoolRec *pool, uint64_t incarnation) {
    if (!incarnation) return;
    if (incarnation != pool->mirror_incarnation ||
        !__atomic_fetch_sub(&pool->mirror_input_refs, 1, __ATOMIC_ACQ_REL))
        rt_fatal("vk: releasing a different native mirror incarnation");
}

'''+marker)
one('''    VkCtx *c = vk_ctx();
    if (!keep_provider && capture->provider != capture->window) destroy_rec(c, capture->provider);''',
    '''    VkCtx *c = vk_ctx();
    if (!keep_provider && capture->native_input) mirror_input_release(capture->provider, capture->mirror_incarnation);
    if (!keep_provider && capture->provider != capture->window) destroy_rec(c, capture->provider);''')
one('''void *vk_mem_span_take_input_provider(VkMemSpanCapture **owned) {
    if (!owned || !*owned || !(*owned)->native_input) return NULL;
    VkMemSpanCapture *capture = *owned;
    *owned = NULL;
    PoolRec *provider = capture->provider;
    span_capture_dispose(capture, 1);
    return provider;
}''',
    '''VkMemInputProvider vk_mem_span_take_input_provider(VkMemSpanCapture **owned) {
    if (!owned || !*owned || !(*owned)->native_input) return (VkMemInputProvider){0};
    VkMemSpanCapture *capture = *owned;
    *owned = NULL;
    VkMemInputProvider provider = {capture->provider, capture->mirror_incarnation};
    span_capture_dispose(capture, 1);
    return provider;
}

void vk_mem_input_provider_release(VkMemInputProvider provider) {
    if (!provider.pool) return;
    mirror_input_release(provider.pool, provider.mirror_incarnation);
    destroy_rec(vk_ctx(), provider.pool);
}''')
one('''        if (!r->twin && r->gpa_rec) continue;   // the table's writes are in the mirror alone''',
    '''        if (__atomic_load_n(&r->mirror_input_refs, __ATOMIC_ACQUIRE)) continue;
        if (!r->twin && r->gpa_rec) continue;   // the table's writes are in the mirror alone''')
marker='void vk_mem_pick(VkMemSpan *sp) {'
one(marker,'''// use_lock precedes the pool topology lock, as in mirror creation. The installed lease protects
// the selected mirror against eviction. Recording synchronizes this image of the pool without selecting anew.
static int span_record_mirror_input(const VkMemSpanCapture *capture, const VkMemSpan *selected) {
    int shared = vk_exec_shared();
    if (shared) plat_mutex_lock(&use_lock);
    plat_mutex_lock_shared(&pool_lock);
    int current = span_capture_match(capture, selected);
    if (current) {
        PoolRec *pool = capture->provider;
        if (pool->smap && !pool->stouched) shadow_touch(pool);
        if (pool->acc_sub != msub) mirror_sync(pool);
        pool->vd_use_sub = msub;
    }
    plat_mutex_unlock_shared(&pool_lock);
    if (shared) plat_mutex_unlock(&use_lock);
    return current;
}

'''+marker)
p.write_text(s)
