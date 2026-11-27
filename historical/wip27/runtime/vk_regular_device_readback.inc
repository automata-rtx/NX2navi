int mem_raw_readback_hold(uint64_t address, uint64_t bytes, uint64_t mapping);


static void regular_raw_readback_release(void *owner) {
    vk_regular_device_owner_release(owner, REGULAR_STORAGE_NATIVE_POOL);
}

static int regular_raw_readback_current(void *owner, uint64_t address, uint64_t bytes, uint64_t mapping) {
    const PoolRec *pool = owner;
    plat_mutex_lock_shared(&pool_lock);
    const pidx_ent *entry = pidx_find(&pool_index, address, bytes);
    // Keep the original registration and the direct VM pages current until registry publication.
    if (entry && entry->buf == pool && mem_raw_readback_hold(address, bytes, mapping)) return 1;
    plat_mutex_unlock_shared(&pool_lock);
    return 0;
}

static void regular_raw_readback_drop(void) {
    mem_read_release();
    plat_mutex_unlock_shared(&pool_lock);
}

int vk_regular_raw_readback(uint64_t address, uint64_t bytes, const VkMemSpan *selected, ResourceRawReadback *out) {
    *out = (ResourceRawReadback){0};
    if (!selected || !selected->pool || !selected->buffer || selected->alloc || !bytes ||
        bytes > selected->avail || nvn_gpu_only(address)) return 0;
    const uint64_t mapping = mem_mapping_serial();
    if (!mem_raw_readback_hold(address, bytes, mapping)) return 0;
    mem_read_release();

    plat_mutex_lock_shared(&pool_lock);
    PoolRec *pool = (PoolRec *)cpu_import_pool_locked(selected, address, bytes);
    if (pool && pool->mem) {
        vk_regular_device_owner_retain(pool, REGULAR_STORAGE_NATIVE_POOL);
        *out = (ResourceRawReadback){pool, mapping, regular_raw_readback_current, regular_raw_readback_drop,
                                    regular_raw_readback_release};
    }
    plat_mutex_unlock_shared(&pool_lock);
    return out->owner != NULL;
}
