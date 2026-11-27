from pathlib import Path
p=Path('build/private-optional-mirror/runtime/vk_memory.c')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
one('''static int mirror_finish_backing(PoolRec *r, VkBuffer buffer, VmaAllocation allocation, uint64_t n) {''',
    '''static int mirror_finish_backing(PoolRec *r, VkBuffer buffer, VmaAllocation allocation, uint64_t n,
                                 int verify_import) {''')
one('''    if (!mirror_pool_alone(mirror_pool_entry(r)) || vk_sync_stopping() || vk_device_is_lost()) {
        plat_mutex_unlock(&pool_lock);
        resource_core_vma_destroy_buffer(vk_ctx()->vma, buffer, allocation);
        return MS_REFUSED;
    }''',
    '''    if (!mirror_pool_alone(mirror_pool_entry(r)) || vk_sync_stopping() || vk_device_is_lost() ||
        (verify_import && (!r->host_backing || !mem_backing_read_hold(r->host_backing)))) {
        plat_mutex_unlock(&pool_lock);
        resource_core_vma_destroy_buffer(vk_ctx()->vma, buffer, allocation);
        return MS_REFUSED;
    }''')
one('''    r->mstate = MS_ON;
    plat_mutex_unlock(&pool_lock);
    return MS_ON;
}

// The creation owner''',
    '''    r->mstate = MS_ON;
    if (verify_import) mem_read_release();
    plat_mutex_unlock(&pool_lock);
    return MS_ON;
}

// The creation owner''')
one('''static int mirror_create_backing(PoolRec *r, RcVmaDependency *dependency) {''',
    '''static int mirror_create_backing(PoolRec *r, RcVmaDependency *dependency, int verify_import) {''')
one('''    if (res == VK_SUCCESS) return mirror_finish_backing(r, buffer, allocation, n);''',
    '''    if (res == VK_SUCCESS) return mirror_finish_backing(r, buffer, allocation, n, verify_import);''')
one('''static void mirror_create(PoolRec *r) {''','''static void mirror_create(PoolRec *r, int verify_import) {''')
one('''    int state = mirror_create_backing(r, &dependency);''','''    int state = mirror_create_backing(r, &dependency, verify_import);''')
a='''static void mem_use_locked(VkMemSpan *sp) {
    PoolRec *r = sp->pool;
    if (mirror_import_scene(r)) return;
    if (r->mstate == MS_PENDING && mirror_retry_due(r)) {
        plat_dec64(&m_refused_n[r->refused_why]);   // counted again if refused again
        plat_add64(&m_refused_bytes[r->refused_why], -(int64_t)(r->import_hi - r->import_lo));
        plat_inc64(&m_retries);
        plat_mutex_lock(&pool_lock);
        mirror_pressure_remove(r);
        plat_mutex_unlock(&pool_lock);
        mirror_create(r);
    }
    else if (r->mstate == MS_NONE) mirror_create(r);
    if (r->mstate != MS_ON) return;'''
b='''static void mirror_attempt_locked(PoolRec *r, int verify_import) {
    if (mirror_import_scene(r)) return;
    if (r->mstate == MS_PENDING && mirror_retry_due(r)) {
        plat_dec64(&m_refused_n[r->refused_why]);   // counted again if refused again
        plat_add64(&m_refused_bytes[r->refused_why], -(int64_t)(r->import_hi - r->import_lo));
        plat_inc64(&m_retries);
        plat_mutex_lock(&pool_lock);
        mirror_pressure_remove(r);
        plat_mutex_unlock(&pool_lock);
        mirror_create(r, verify_import);
    } else if (r->mstate == MS_NONE) mirror_create(r, verify_import);
}

static void mem_use_locked(VkMemSpan *sp) {
    PoolRec *r = sp->pool;
    mirror_attempt_locked(r, 0);
    if (r->mstate != MS_ON) return;'''
one(a,b)
one('''        VkMemSpan prepared = *selected;
        mem_use_locked(&prepared);''','''        mirror_attempt_locked(pool, 1);''')
p.write_text(s)
