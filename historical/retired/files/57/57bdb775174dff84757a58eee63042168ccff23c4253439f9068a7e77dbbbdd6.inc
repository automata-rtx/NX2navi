static const Tex *compute_storage_entry_locked(int id) {
    if (!vk_texture_plane_source_locked(id)) return NULL;
    const TexSlot *slot = &tslots[id];
    const Tex *entry = slot->ce;
    if (!entry || slot->cgen != agen[sinfo[id] & 0xffff] || entry->pub.gone || entry->superseded ||
        entry->retiring || entry->up_retry || !native_compute_storage_layout(entry) ||
        !native_texture_mapping_matches(entry, &slot->t)) return NULL;
    return entry;
}

static int compute_storage_selected_shape(const tex_t *texture, VkFormat format, const VkImagePlane *plane) {
    return texture->d.format == plane->authored_format && (uint32_t)texture->d.width == plane->recipe.width &&
        (uint32_t)texture->d.height == plane->recipe.height && format == plane->recipe.format;
}

int vk_texture_compute_storage_read_selected_locked(int id, VkImage image, VkFormat format, RcRegistryPosition read,
        uint64_t fence, VkComputeStorageRead *retained) {
    if (!image || !vk_texture_plane_source_locked(id) || !rc_registry_position_valid(read) ||
        fence != vk_exec_recording_fence()) return 0;
    const TexSlot *slot = &tslots[id];
    const tex_t *texture = &slot->t;
    VkNativeMapping mapped;
    VkComputeStorageRead result;
    if (slot->finalized || !texture_plane_view_supported(slot) || !vk_native_mapping_capture(texture, &mapped) ||
        !vk_native_compute_storage_read(image,&mapped,read,texture_plane_active_recording(fence),&result) ||
        !compute_storage_selected_shape(texture,format,&result.plane))
        return 0;
    uint64_t batch = 0;
    if (!texture_native_use(texture, image, &batch, 1, NULL) ||
        !vk_native_compute_storage_read(image,&mapped,read,texture_plane_active_recording(fence),&result) ||
        !compute_storage_selected_shape(texture,format,&result.plane))
        return 0;
    result.part = batch;
    result.registration = sinfo[id] >> 16;
    *retained = result;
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
    if (ready) {
        const TexSlot *slot = &tslots[id];
        const uint64_t topology = vk_native_effect_topology();
        VkImagePlane plane;
        uint64_t batch = 0;
        VkNativeImageHold *hold = texture_native_use(&slot->t, image, &batch, 1, NULL);
        const int acquired = hold && (entry->pub.bound ? vk_native_placed_plane_prepare(hold,&slot->t,&entry->pub,&plane) :
                     vk_native_compute_storage_plane_acquire(hold,&slot->t,&entry->pub,&plane));
        const char *decline = acquired ? vk_native_effect_plane_decline(plane.interval, output) : "image-plane";
        if (!decline && !resource_effects_image_prepare_intervals((uint64_t)(uintptr_t)image,&plane.interval,1))
            decline = "registry-declaration";
        if (!decline) {
            VkImagePlaneWrite write = {.plane=plane,.native=hold,.output=output,.batch=batch,.preserves=1};
            RcRegistryNativeAttachment prior;
            RcRegistryPosition seed;
            if (!vk_native_compute_storage_ready(&write,&prior,&seed)) decline = "predecessor";
            else if (topology != vk_native_effect_topology()) decline = "mapping-changed-before-binding";
            else *out = (VkComputeStorageWrite){write,prior,seed,sinfo[id] >> 16,topology};
        }
        ready = decline == NULL;
        if (decline && rt_knob("COMPUTE_STORAGE_TRACE", "0")) {
            static unsigned reports[2];
            const unsigned world = frame_step_world_us() >= 0;
            if (__atomic_fetch_add(&reports[world], 1, __ATOMIC_RELAXED) < 12)
                rt_log("resource-core compute-storage declined world=%u scene=%llu ordinal=%llu image=%p "
                       "format=%u reason=%s", world, (unsigned long long)output.scene,
                       (unsigned long long)output.ordinal, (void *)image, (unsigned)format, decline);
        }
    }
    unlock();
    return ready;
}
