static const PoolRec *cpu_import_pool_locked(const VkMemSpan *span, uint64_t address, uint64_t size) {
    const pidx_ent *entry = pidx_find(&pool_index, address, size);
    const PoolRec *pool = entry ? entry->buf : NULL;
    return pool && pool == span->pool && pool->kind == POOL_IMPORT && !pool->smap &&
        span->buffer == pool->buf && address >= pool->import_lo && address < pool->import_hi &&
        size <= pool->import_hi - address && span->offset == address - pool->import_lo ? pool : NULL;
}

// This is the import view the ordinary host consumer actually reads. A mirror can coexist at a
// different native binding. Ordered writer exclusion and CPU exposure are acquired separately.
VkRegularCpuOrigin vk_regular_cpu_origin(uint64_t address, uint64_t size, const VkMemSpan *span) {
    if (!span->pool || !size || size > span->avail || span->alloc || nvn_gpu_only(address) ||
        (span->cls != VK_MCLS_HOST_CACHED && span->cls != VK_MCLS_HOST_UNC)) return REGULAR_CPU_UNAVAILABLE;
    plat_mutex_lock_shared(&pool_lock);
    const PoolRec *pool = cpu_import_pool_locked(span, address, size);
    VkRegularCpuOrigin origin = REGULAR_CPU_UNAVAILABLE;
    if (pool) {
        unsigned state = pool->mstate;
        if (state != MS_CREATING && !__atomic_load_n(&pool->wb_kept, __ATOMIC_ACQUIRE))
            origin = state == MS_ON ? REGULAR_CPU_MIRRORED_IMPORT : REGULAR_CPU_IMPORT;
    }
    plat_mutex_unlock_shared(&pool_lock);
    return origin;
}

int vk_mem_cpu_visible_span(const VkMemSpan *span, uint64_t address, uint64_t size) {
    if (!span || !span->pool || !span->buffer || span->alloc || !size || size > span->avail || nvn_gpu_only(address)) return 0;
    plat_mutex_lock_shared(&pool_lock);
    int visible = cpu_import_pool_locked(span, address, size) != NULL;
    plat_mutex_unlock_shared(&pool_lock);
    return visible;
}
