static const Tex *compute_storage_entry_locked(int id) {
    if (!vk_texture_plane_source_locked(id)) return NULL;
    const TexSlot *slot = &tslots[id];
    const Tex *entry = slot->ce;
    if (!entry || slot->cgen != agen[sinfo[id] & 0xffff] || entry->pub.gone || entry->superseded ||
        entry->retiring || entry->up_retry || !native_compute_storage_layout(entry) ||
        !native_texture_mapping_matches(entry, &slot->t)) return NULL;
    return entry;
}

int vk_texture_compute_storage_read_locked(int id, RcRegistryPosition read, uint64_t fence, int take,
        VkComputeStorageRead *retained, view_t *view, int *has_view) {
    const Tex *entry = compute_storage_entry_locked(id);
    rt_log("fixture storage reader entry: id=%d live=%d take=%d requested-fence=%llu active-fence=%llu",
        id, entry != NULL, take, (unsigned long long)fence, (unsigned long long)vk_exec_recording_fence());
    if (!entry || !rc_registry_position_valid(read) || fence != vk_exec_recording_fence()) return 0;
    const TexSlot *slot = &tslots[id];
    VkNativeMapping mapped;
    VkComputeStorageRead result;
    if (!texture_plane_view_supported(slot) || !vk_native_mapping_capture(&slot->t, &mapped) ||
        !vk_native_compute_storage_read(entry->pub.image,&mapped,read,texture_plane_active_recording(fence),&result))
        return 0;
    if (!take) return 1;
    uint64_t batch = 0;
    if (!texture_native_use(&slot->t, entry->pub.image, &batch, 1, NULL) ||
        !vk_native_compute_storage_read(entry->pub.image,&mapped,read,texture_plane_active_recording(fence),&result))
        return 0;
    result.part = batch;
    result.registration = sinfo[id] >> 16;
    *retained = result;
    *view = slot->cview;
    *has_view = slot->chas_view;
    return 1;
}

int vk_texture_compute_storage_prepare(int id, VkImage image, VkFormat format, VkImageSubresourceRange range,
        uint64_t fence, VkComputeStorageWrite *out) {
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read) || (read.ordinal & 1) || fence != vk_exec_recording_fence() ||
        range.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT || range.baseMipLevel || range.levelCount != 1 ||
        range.baseArrayLayer || range.layerCount != 1) return 0;
    const RcRegistryPosition output = {read.scene, read.ordinal + 1};
    lock();
    const Tex *entry = compute_storage_entry_locked(id);
    int ready = entry && image == entry->pub.image && format == entry->pub.format;
    rt_log("fixture storage texture entry: id=%d ready=%d bound=%d", id, ready, entry ? entry->pub.bound : 0);
    if (ready) {
        const TexSlot *slot = &tslots[id];
        VkImagePlane plane;
        uint64_t batch = 0;
        VkNativeImageHold *hold = texture_native_use(&slot->t, image, &batch, 1, NULL);
        ready = hold && (entry->pub.bound ? vk_native_placed_plane_prepare(hold,&slot->t,&entry->pub,&plane) :
                                             vk_native_plane_acquire(hold,&slot->t,&entry->pub,&plane)) &&
            vk_native_effect_plane_check(plane.interval, output) &&
            resource_effects_image_prepare_intervals((uint64_t)(uintptr_t)image,&plane.interval,1);
        if (ready) {
            VkImagePlaneWrite write = {.plane=plane,.native=hold,.output=output,.batch=batch,.preserves=1};
            RcRegistryNativeAttachment prior;
            RcRegistryPosition seed;
            ready = vk_native_compute_storage_ready(&write,&prior,&seed);
            rt_log("fixture storage prepared seed: ready=%d previous=%llu seed=%llu/%llu", ready,
                (unsigned long long)prior.version, (unsigned long long)seed.scene, (unsigned long long)seed.ordinal);
            if (ready) *out = (VkComputeStorageWrite){write,prior,seed,sinfo[id] >> 16};
        }
    }
    unlock();
    return ready;
}
