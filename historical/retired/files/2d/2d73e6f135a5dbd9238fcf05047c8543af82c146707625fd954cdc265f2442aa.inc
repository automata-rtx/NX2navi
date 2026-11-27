// Hold the selected allocation across the real bind and until the image is destroyed.
// A physical bind can have an empty original interval if its guest normalization is unavailable.
int vk_native_pool_image_bind(const tex_t *texture, const VkMemSpan *selected, VkImage image,
                              const VkMemoryRequirements *requirements, VkNativePlacement *out) {
    if (!texture || !selected || !selected->alloc || !image || !requirements->size ||
        !requirements->alignment || selected->alloc_offset % requirements->alignment) return 0;
    VkNativeMapping mapping = {0};
    PoolRec *pool = NULL;
    VkNativePlacement placement = {0};
    plat_mutex_lock_shared(&pool_lock);
    const uint64_t addr = (uintptr_t)texture->mem;
    const pidx_ent *entry = pidx_find(&pool_index, addr, requirements->size);
    PoolRec *window = entry ? entry->buf : NULL;
    uint64_t original_offset = 0;
    if (window && window->lo <= addr) {
        if (window->kind == POOL_PHYS) {
            pool = window;
            original_offset = addr - window->lo;
        } else if (window->kind == POOL_VIRT) {
            const uint64_t rel = addr - window->lo, page = rel / NVN_VPOOL_PAGE;
            if (page < window->npages) {
                const VPage *first = &window->pt[page];
                pool = first->phys;
                original_offset = first->off + rel % NVN_VPOOL_PAGE;
                uint64_t through = first->off + NVN_VPOOL_PAGE;
                for (uint64_t i = page + 1; pool && through - original_offset < requirements->size; ++i) {
                    if (i == window->npages || window->pt[i].phys != pool || window->pt[i].off != through) {
                        pool = NULL;
                        break;
                    }
                    through += NVN_VPOOL_PAGE;
                }
            }
        }
    }
    VmaAllocationInfo actual = {0};
    if (pool && pool->alloc == selected->alloc && pool->buf == selected->buffer &&
        original_offset == selected->alloc_offset && pool->native_publication)
        vmaGetAllocationInfo(vk_ctx()->vma, pool->alloc, &actual);
    if (pool && (!actual.deviceMemory || original_offset > actual.size ||
                 requirements->size > actual.size - original_offset ||
                 original_offset > UINT64_MAX - actual.offset ||
                 requirements->size > UINT64_MAX - (actual.offset + original_offset) ||
                 actual.memoryType >= VK_MAX_MEMORY_TYPES ||
                 !(requirements->memoryTypeBits & (UINT32_C(1) << actual.memoryType))))
        pool = NULL;
    if (pool && (native_mapping_locked(texture, &mapping) != VK_NATIVE_MAP_OK ||
        requirements->size > mapping.interval.range.size || original_offset != mapping.interval.range.offset ||
        pool->placement_backing.id != mapping.interval.range.backing || pool->placement_memory != actual.deviceMemory ||
        pool->placement_offset != actual.offset || pool->placement_size != actual.size))
        mapping = (VkNativeMapping){0};
    if (pool) {
        const VkDeviceSize offset = actual.offset + selected->alloc_offset;
        if (offset % requirements->alignment ||
            vmaBindImageMemory2(vk_ctx()->vma, pool->alloc, selected->alloc_offset, image, NULL) != VK_SUCCESS) {
            plat_mutex_unlock_shared(&pool_lock);
            return 0;
        }
        placement = (VkNativePlacement){mapping, actual.deviceMemory, offset,
                                         requirements->size, requirements->alignment};
        const uint32_t prior = __atomic_fetch_add(&pool->native_refs, 1, __ATOMIC_RELAXED);
        if (!prior || prior == UINT32_MAX) rt_fatal("vk: invalid bound image allocation reference");
    }
    plat_mutex_unlock_shared(&pool_lock);
    if (!pool) return 0;

    // A logical rebind between these locks cannot change this actual already bound allocation.
    // Later original reads still revalidate the current mapping before joining this hold.
    native_image_lock();
    VkNativeImageHold *hold = native_image_register(image);
    if (hold->pool_placement || hold->uses) rt_fatal("vk: duplicate bound image placement lifetime");
    hold->fact.placement = placement;
    hold->pool_placement = pool;
    hold->pool_next = pool->bound_images;
    pool->bound_images = hold;
    plat_rmutex_unlock(&cmd_lock);
    *out = placement;
    return 1;
}
