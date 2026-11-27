// Retain metadata from the live mapping only when it matches the already selected Vulkan descriptor.
// Do not resolve through the memory use path: it may create, sync or mark a mirror.
VkPoolImageBufferOrigin vk_pool_image_buffer_origin(uint64_t address, VkDescriptorBufferInfo descriptor) {
    VkPoolImageBufferOrigin result = {.kind = "backing-unmatched"};
    uint64_t size = descriptor.range;
    if (!address || !size || size == VK_WHOLE_SIZE || size > UINT64_MAX - address) return result;
    plat_mutex_lock_shared(&pool_lock);
    const pidx_ent *entry = pidx_find(&pool_index, address, size);
    const PoolRec *pool = entry ? entry->buf : NULL;
    if (pool) {
        result.origin = (uintptr_t)pool->key;
        result.pool_base = pool->lo;
        result.topology = __atomic_load_n(&pool_gen, __ATOMIC_ACQUIRE);
        if (pool->kind == POOL_IMPORT && address >= pool->import_lo && address < pool->import_hi &&
                size <= pool->import_hi - address && descriptor.offset == address - pool->import_lo) {
            result.backing_offset = descriptor.offset;
            if (descriptor.buffer == pool->buf)
                result.kind = pool->smap ? "shadow" :
                    (rec_class(pool) == VK_MCLS_HOST_CACHED || rec_class(pool) == VK_MCLS_HOST_UNC) ? "raw-import" : "cpu-no-access";
            else if (pool->mstate == MS_ON && descriptor.buffer == pool->mbuf)
                result.kind = "device-mirror";
        } else if (pool->kind == POOL_VIRT || pool->kind == POOL_PHYS) {
            result.kind = "private-or-virtual";
        }
    }
    plat_mutex_unlock_shared(&pool_lock);
    return result;
}

