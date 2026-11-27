int vk_mem_bind_image_alias(VkImage image, uint64_t addr, uint64_t size, const VkMemSpan *selected) {
    PoolRec *provider = pool_image_alias_acquire(addr, size, selected);
    if (!provider) return 0;
    VkCtx *c = vk_ctx();
    VmaAllocationInfo allocation;
    vmaGetAllocationInfo(c->vma, selected->alloc, &allocation);
    VkDeviceSize start = selected->alloc_offset;
    if (!allocation.deviceMemory || !size || start > allocation.size || size > allocation.size - start ||
        start > UINT64_MAX - allocation.offset || size > UINT64_MAX - (allocation.offset + start)) {
        destroy_rec(c, provider);
        return 0;
    }
    start += allocation.offset;

    plat_once(&cmd_once, cmd_init, NULL);
    plat_rmutex_lock(&cmd_lock);
    VkMemoryImageHold *previous, *next;
    if (!image_placement_available(allocation.deviceMemory, start, start + size, &previous, &next)) {
        // No native binding or layout transition occurred. The caller can independently admit this image.
        plat_rmutex_unlock(&cmd_lock);
        destroy_rec(c, provider);
        return 0;
    }
    VkMemoryImageHold *hold = image_hold_find_or_add(image);
    if (hold->pool || hold->readers) rt_fatal("vk: image pool alias already published");
    hold->pool = provider;
    hold->pool_memory = allocation.deviceMemory;
    hold->pool_begin = start;
    hold->pool_end = start + size;
    hold->binding_pending = 1;
    image_placement_insert(hold, previous, next);
    plat_rmutex_unlock(&cmd_lock);

    // Reserve the physical span before entering the driver. It stays excluded on both sides of the
    // native call; readers cannot accept this placement until a successful bind has actually finished.
    PhysicalOriginBinding raw = {0};
    int bound = 0;
    if (physical_origin_begin_image(provider, selected->alloc_offset, size, &raw)) {
        bound = vmaBindImageMemory2(c->vma, selected->alloc, selected->alloc_offset, image, NULL) == VK_SUCCESS;
        physical_origin_end_image(provider, &raw, bound);
    }
    plat_rmutex_lock(&cmd_lock);
    if (bound) hold->binding_pending = 0;
    else {
        image_placement_remove(hold);
        if (nvn_hm_del(&image_holds, &image) != hold) rt_fatal("vk: invalid provisional image placement");
        free(hold);
    }
    plat_rmutex_unlock(&cmd_lock);
    if (!bound) destroy_rec(c, provider);
    return bound;
}

