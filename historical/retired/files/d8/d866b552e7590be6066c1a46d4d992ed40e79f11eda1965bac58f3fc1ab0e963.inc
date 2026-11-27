static int compute_storage_source(int id) {
    if (id < 0 || id >= ntslots || !tslots[id].used) return 0;
    const tex_t *texture = &tslots[id].t;
    return nvn_gpu_only((uintptr_t)texture->mem) && texture->d.levels == 1 &&
        (texture->d.target == NVN_TEXTURE_TARGET_2D || texture->d.target == NVN_TEXTURE_TARGET_3D);
}

static const Tex *compute_storage_entry_locked(int id) {
    if (!compute_storage_source(id)) return NULL;
    const TexSlot *slot = &tslots[id];
    const Tex *entry = slot->ce;
    if (!entry || slot->cgen != agen[sinfo[id] & 0xffff] || entry->pub.gone || entry->superseded ||
        entry->retiring || entry->up_retry || !native_compute_storage_layout(entry) ||
        !native_texture_mapping_matches(entry, &slot->t)) return NULL;
    return entry;
}

static int compute_storage_selected_shape(const tex_t *texture, VkFormat format, VkImageViewType view,
        const VkTexImage *image) {
    const int volume = texture->d.target == NVN_TEXTURE_TARGET_3D;
    return (uint32_t)texture->d.width == image->width && (uint32_t)texture->d.height == image->height &&
        image->depth == (volume ? (uint32_t)texture->d.depth : 1) && format == image->format &&
        image->type == (volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D) &&
        view == (volume ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D);
}

int vk_texture_compute_storage_read_selected_locked(int id, VkImage image, VkFormat format, VkImageViewType view,
        RcRegistryPosition read,
        uint64_t fence, VkComputeStorageRead *retained) {
    if (!image || !compute_storage_source(id) || !rc_registry_position_valid(read) ||
        fence != vk_exec_recording_fence()) return 0;
    const TexSlot *slot = &tslots[id];
    const tex_t *texture = &slot->t;
    VkNativeMapping mapped;
    VkComputeStorageRead result;
    if (slot->finalized || !vk_native_mapping_capture(texture, &mapped) ||
        !vk_native_compute_storage_read(image, &mapped, read, texture_plane_active_recording(fence), &result) ||
        texture->d.format != result.plane.authored_format ||
        !compute_storage_selected_shape(texture, format, view, &result.plane.recipe))
        return 0;
    uint64_t batch = 0;
    if (!texture_native_use_mapped(texture, image, &batch, 1, NULL) ||
        !vk_native_compute_storage_read(image,&mapped,read,texture_plane_active_recording(fence),&result) ||
        texture->d.format != result.plane.authored_format ||
        !compute_storage_selected_shape(texture, format, view, &result.plane.recipe))
        return 0;
    result.part = batch;
    result.registration = sinfo[id] >> 16;
    *retained = result;
    return 1;
}

int vk_texture_compute_storage_prepare(int id, VkImage image, VkFormat format, VkImageViewType view,
        VkImageSubresourceRange range,
        uint64_t fence, VkComputeStorageWrite *out) {
    out->predecessor_missing = 0;
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read) || (read.ordinal & 1) || fence != vk_exec_recording_fence() ||
        range.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT || range.baseMipLevel || range.levelCount != 1 ||
        range.baseArrayLayer || range.layerCount != 1) return 0;
    const RcRegistryPosition output = {read.scene, read.ordinal + 1};
    lock();
    const Tex *entry = compute_storage_entry_locked(id);
    int ready = entry && image == entry->pub.image &&
        compute_storage_selected_shape(&tslots[id].t, format, view, &entry->pub) &&
        (!entry->pub.bound || view == VK_IMAGE_VIEW_TYPE_2D);
    if (ready) {
        const TexSlot *slot = &tslots[id];
        const uint64_t topology = vk_native_effect_topology();
        VkImagePlane plane;
        uint64_t batch = 0;
        VkNativeImageHold *hold = texture_native_use_mapped(&slot->t, image, &batch, 1, NULL);
        const int acquired = hold && (entry->pub.bound ? vk_native_placed_plane_prepare(hold,&slot->t,&entry->pub,&plane) :
                     vk_native_compute_storage_plane_acquire(hold,&slot->t,&entry->pub,&plane));
        const char *decline = acquired ? vk_native_effect_plane_decline(plane.interval, output) : "image-plane";
        if (!decline && !resource_effects_image_prepare_intervals((uint64_t)(uintptr_t)image,&plane.interval,1))
            decline = "registry-declaration";
        if (!decline) {
            VkImagePlaneWrite write = {.plane=plane,.native=hold,.output=output,.batch=batch,.preserves=1};
            RcRegistryNativeAttachment prior;
            RcRegistryPosition seed;
            if (!vk_native_compute_storage_ready(&write,&prior,&seed)) {
                out->predecessor_missing = 1;
                decline = "predecessor";
            } else if (topology != vk_native_effect_topology()) decline = "mapping-changed-before-binding";
            else *out = (VkComputeStorageWrite){write,prior,seed,sinfo[id] >> 16,topology,0};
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
