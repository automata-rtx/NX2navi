static int texture_placed_prepare_locked(const tex_t *texture, const VkTexImage *image, uint64_t fence, int whole,
                                         int require_effect, VkImagePlaneWrite *out) {
    RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read) || (read.ordinal & 1) || fence != vk_exec_recording_fence()) return 0;
    const RcRegistryPosition output = {read.scene, read.ordinal | 1};
    VkNativeMapping mapping;
    if (!vk_native_mapping_capture(texture, &mapping) ||
        (require_effect && !vk_native_effect_plane_check(mapping.interval, output))) return 0;
    uint64_t batch = 0;
    VkImagePlane plane;
    VkNativeImageHold *hold = texture_native_use(texture, image->image, &batch, 1, NULL);
    RcRegistryNativeAttachment prior;
    if (!hold || !vk_native_placed_plane_prepare(hold, texture, image, &plane) ||
        (!whole && !vk_native_plane_attachment_read(hold, image, read,
                    (RcRegistryNativeRecording){batch, vk_exec_recording_command()}, &plane, &prior)) ||
        (require_effect && !resource_effects_image_prepare_intervals((uint64_t)(uintptr_t)image->image, &plane.interval, 1))) return 0;
    *out = (VkImagePlaneWrite){.plane = plane, .native = hold, .output = output, .batch = batch, .preserves = !whole};
    return 1;
}

static int texture_placed_inline_clear_locked(Tex *e) {
    VkImagePlaneWrite written;
    return texture_placed_prepare_locked(&e->t, &e->pub, vk_exec_recording_fence(), 1, 0, &written) &&
        vk_native_placed_seed(&written);
}
