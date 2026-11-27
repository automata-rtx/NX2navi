int vk_mem_physical_buffer_write(const VkMemSpan *span, uint64_t bytes, VkGpaNativeRange *out) {
    if (!span || !out || !span->buffer || !bytes || bytes > span->avail || bytes > UINT64_MAX - span->offset)
        return 0;
    if (span->alloc && span->alloc_offset == span->offset) {
        VmaAllocationInfo binding;
        vmaGetAllocationInfo(vk_ctx()->vma, span->alloc, &binding);
        if (!binding.deviceMemory || span->offset > binding.size || bytes > binding.size - span->offset ||
            span->offset + bytes > UINT64_MAX - binding.offset) return 0;
        *out = (VkGpaNativeRange){binding.deviceMemory, binding.offset + span->offset, bytes, 0};
        return 1;
    }
    if (span->alloc || !span->pool) return 0;
    plat_mutex_lock_shared(&pool_lock);
    const PoolRec *pool = span->pool;
    // A true direct external import has no mirror or shadow writeback on this carrier.
    const int direct = pool->kind == POOL_IMPORT && !pool->smap && !pool->salloc && pool->mem &&
        pool->import_hi > pool->import_lo &&
        span->buffer == pool->buf && span->offset + bytes <= pool->import_hi - pool->import_lo;
    if (direct) *out = (VkGpaNativeRange){pool->mem, span->offset, bytes, 1};
    plat_mutex_unlock_shared(&pool_lock);
    return direct;
}
