static int placed_plane_shape(const tex_t *texture, const VkTexImage *image) {
    return texture && image && image->bound && !image->mirrored && !image->gone && !image->skip &&
        !image->block_views && image->scale <= 1 && image->type == VK_IMAGE_TYPE_2D &&
        image->levels == 1 && image->layers == 1 && image->depth == 1 && image->samples == 1 &&
        (image->aspect == VK_IMAGE_ASPECT_COLOR_BIT || image->aspect == VK_IMAGE_ASPECT_DEPTH_BIT) &&
        texture->d.target == NVN_TEXTURE_TARGET_2D && texture->d.levels == 1 &&
        (uint32_t)texture->d.width == image->width && (uint32_t)texture->d.height == image->height;
}

int vk_native_placed_plane_prepare(VkNativeImageHold *hold, const tex_t *texture, const VkTexImage *image,
                                   VkImagePlane *out) {
    if (!hold || !placed_plane_shape(texture, image)) return 0;
    native_image_lock();
    const VkNativePlacement *placement = &hold->fact.placement;
    const RcInterval interval = placement->original.interval;
    const uint64_t identity = (uint64_t)(uintptr_t)hold->image;
    int exact = hold->pool_placement && hold->uses && hold->image == image->image &&
        placement->memory && placement->size && placement->size <= interval.range.size &&
        interval.address == image->addr && interval.address == (uintptr_t)texture->mem &&
        texture->L.size == interval.range.size && rc_range_valid(interval.range);
    if (exact && !hold->plane.owner.id) {
        RcRegistryWrite owner = {0};
        exact = rc_registry_image_hold_begin_extents(rc_registry_runtime(), identity, &interval, 1, &owner)
            == RC_REGISTRY_OK;
        if (exact) {
            hold->plane = (VkImagePlane){.interval = interval, .owner = owner, .recipe = *image,
                .authored_format = texture->d.format, .birth = hold->fact.generation};
            hold->immutable_plane_recipe = *image;
        }
    }
    if (exact && hold->plane.birth == hold->fact.generation && hold->plane.owner.id &&
        hold->plane.recipe.format == image->format && hold->plane.recipe.aspect == image->aspect &&
        hold->plane.recipe.width == image->width && hold->plane.recipe.height == image->height)
        *out = hold->plane;
    else exact = 0;
    plat_rmutex_unlock(&cmd_lock);
    return exact;
}

static int placed_overlap(const VkNativePlacement *a, const VkNativePlacement *b) {
    return a->size && b->size && a->memory == b->memory &&
        a->offset < b->offset + b->size && b->offset < a->offset + a->size;
}

int vk_native_placed_overlap(VkImage src, VkImage dst) {
    if (!src || !dst || src == dst) return 0;
    native_image_lock();
    const VkNativeImageHold *a = *native_image_link(src), *b = *native_image_link(dst);
    const int overlaps = a && b && a->pool_placement && b->pool_placement &&
        placed_overlap(&a->fact.placement, &b->fact.placement);
    plat_rmutex_unlock(&cmd_lock);
    return overlaps;
}

static void placed_unknown_write_locked(const VkNativeImageHold *writer) {
    const VkNativePlacement *actual = &writer->fact.placement;
    for (VkNativeImageHold *peer = writer->pool_placement->bound_images; peer; peer = peer->pool_next) {
        const VkNativePlacement *other = &peer->fact.placement;
        if (!peer->plane.owner.id || !placed_overlap(actual, other)) continue;
        const RcRegistryImageBinding binding = {(uint64_t)(uintptr_t)peer->image, peer->plane.owner};
        rc_registry_native_attachment_discard(rc_registry_runtime(), binding);
        rc_registry_image_hold_unordered(rc_registry_runtime(), binding.image, &peer->plane.owner, 1);
        peer->plane.output = (RcRegistryPosition){0};
    }
}

void vk_native_placed_unknown_write(VkImage image) {
    if (!image) return;
    native_image_lock();
    const VkNativeImageHold *hold = *native_image_link(image);
    if (hold && hold->pool_placement) placed_unknown_write_locked(hold);
    plat_rmutex_unlock(&cmd_lock);
}

static int placed_plane_predecessor_locked(VkNativeImageHold *hold, RcRegistryPosition read,
          RcRegistryNativeRecording recording, RcRegistryNativeAttachment *version) {
    const VkImagePlane *plane = &hold->plane;
    const uint64_t identity = (uint64_t)(uintptr_t)hold->image;
    const RcRegistryImageBinding binding = {identity, plane->owner};
    RcRegistry *registry = rc_registry_runtime();
    const int retained = rc_registry_native_attachment_read(registry, binding, plane->birth, read, recording, version);
    const int current = retained && rc_registry_native_image_read_current(registry, identity,
        &plane->interval, &plane->owner, 1, version->output, read);
    if (!current && rt_knob("PLACED_IMAGE_TRACE", "0")) {
        static unsigned reports;
        if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) < 32)
            rt_log("resource-core placed-image qualification reason=%s scene=%llu ordinal=%llu birth=%llu image=%p "
                   "prior_scene=%llu prior_ordinal=%llu", retained ? "opaque-or-overlapping-authority" : "no-ordered-version",
                   (unsigned long long)read.scene, (unsigned long long)read.ordinal,
                   (unsigned long long)plane->birth, (void *)hold->image, (unsigned long long)plane->output.scene,
                   (unsigned long long)plane->output.ordinal);
    }
    return current;
}

static int placed_plane_effect_locked(VkNativeImageHold *hold, RcRegistryPosition output) {
    const uint64_t image = (uint64_t)(uintptr_t)hold->image;
    const VkImagePlane *plane = &hold->plane;
    const RcRegistryImageWriteExtent actual = {plane->interval, plane->owner};
    resource_effects_image_record_extents(image, &actual, 1);
    // The declaration recognizes the actual native writer. Neither the guest bytes nor a different Vulkan image
    // can use these opaque optimal-tiled contents as a canonical byte projection.
    if (resource_effects_image_emitted_intervals(image, &plane->interval, &plane->owner, 1, output, 0)) return 1;
    resource_effects_image_written_interval(image, plane->interval);
    return 0;
}

static int placed_plane_write_locked(VkNativeImageHold *hold, RcRegistryPosition output,
                                     RcRegistryNativeRecording recording, int whole, int authored) {
    VkImagePlane *plane = &hold->plane;
    if (!plane->owner.id || !hold->uses || plane->birth != hold->fact.generation || !recording.part ||
        !recording.command || !rc_registry_position_valid(output) || !(output.ordinal & 1)) return 0;
    const uint64_t identity = (uint64_t)(uintptr_t)hold->image;
    const RcRegistryImageBinding binding = {identity, plane->owner};
    if (!rc_registry_position_compare(plane->output, output) && plane->batch == recording.part) {
        if (!authored || placed_plane_effect_locked(hold, output)) return 1;
        placed_unknown_write_locked(hold);
        return 0;
    }
    RcRegistryNativeAttachment prior;
    RcRegistry *registry = rc_registry_runtime();
    const RcRegistryPosition read = {output.scene, output.ordinal - 1};
    if ((!whole && !placed_plane_predecessor_locked(hold, read, recording, &prior)) ||
        !rc_registry_placed_image_written(registry, binding, plane->interval, output, whole) ||
        !rc_registry_native_attachment_write(registry, binding, plane->birth, output, recording, whole) ||
        (authored && !placed_plane_effect_locked(hold, output))) {
        rc_registry_native_attachment_discard(registry, binding);
        plane->output = (RcRegistryPosition){0};
        return 0;
    }
    // The registry tracks opaque backing hazards. None of this publishes a raw or alternate byte projection.
    plane->output = output;
    plane->batch = recording.part;
    plane->completed = 0;
    if (whole) plane->initialization = (RcRegistryNativeImageOrder){output, recording};
    if (rt_knob("PLACED_IMAGE_TRACE", "0")) {
        static unsigned budget[2];
        const unsigned world = frame_step_world_us() >= 0;
        if (__atomic_fetch_add(&budget[world], 1, __ATOMIC_RELAXED) < 32) {
            const VkNativePlacement *physical = &hold->fact.placement;
            rt_log("resource-core placed-image written world=%u scene=%llu ordinal=%llu part=%llu command=%#llx "
                   "whole=%d seed_scene=%llu seed_ordinal=%llu birth=%llu owner=%llu image=%p format=%u aspect=%u "
                   "mapping=%llu backing=%llu native_pool=%llu memory=%p offset=%llu bytes=%llu",
                   world, (unsigned long long)output.scene, (unsigned long long)output.ordinal,
                   (unsigned long long)recording.part, (unsigned long long)recording.command, whole,
                   (unsigned long long)plane->initialization.initialized.scene,
                   (unsigned long long)plane->initialization.initialized.ordinal,
                   (unsigned long long)plane->birth, (unsigned long long)plane->owner.id, (void *)hold->image,
                   (unsigned)plane->recipe.format, (unsigned)plane->recipe.aspect,
                   (unsigned long long)plane->interval.mapping, (unsigned long long)plane->interval.range.backing,
                   (unsigned long long)hold->pool_placement->native_publication, (void *)physical->memory,
                   (unsigned long long)physical->offset, (unsigned long long)physical->size);
        }
    }
    return 1;
}

int vk_native_placed_seed(const VkImagePlaneWrite *write) {
    VkNativeImageHold *hold = write->native;
    if (!hold) return 0;
    native_image_lock();
    const int exact = hold->pool_placement && hold->plane.owner.id == write->plane.owner.id &&
        hold->plane.birth == write->plane.birth && placed_plane_write_locked(hold, write->output,
            (RcRegistryNativeRecording){write->batch, vk_exec_recording_command()}, 1, 0);
    plat_rmutex_unlock(&cmd_lock);
    return exact;
}
