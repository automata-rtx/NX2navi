int vk_texture_plane_copy_prepare(const tex_t *texture, const VkTexImage *image, VkImageSubresourceRange range,
    const VkImagePlane *source, int source_projected, int whole, uint64_t fence, VkImagePlaneWrite *out, int *projected) {
    const RcRegistryPosition read = vk_exec_resource_position();
    VkNativeMapping mapped;
    if (!source || !source->owner.id || !image || source->recipe.image == image->image ||
        !rc_registry_position_valid(read) || (read.ordinal & 1) || fence != vk_exec_recording_fence() ||
        !vk_native_mapping_capture(texture, &mapped) || !rc_range_valid(source->interval.range) ||
        !rc_range_valid(mapped.interval.range)) return 0;
    const RcSourceRange src = source->interval.range, dst = mapped.interval.range;
    if (src.backing == dst.backing && src.offset < dst.offset + dst.size && dst.offset < src.offset + src.size) return 0;
    *projected = source_projected && (whole ?
        vk_texture_plane_clear_prepare(texture, image, range, fence, out) :
        vk_texture_plane_preserve_prepare(texture, image, range, fence, out));
    if (*projected) return 1;

    lock();
    uint64_t batch = 0;
    VkNativeImageHold *hold = texture_native_use(texture, image->image, &batch, 1, NULL);
    VkImagePlane plane;
    const RcRegistryNativeRecording recording = {batch, vk_exec_recording_command()};
    RcRegistryNativeAttachment prior;
    int ready = hold && vk_native_plane_acquire(hold, texture, image, &plane) &&
        plane.interval.mapping == mapped.interval.mapping && plane.interval.address == mapped.interval.address &&
        rc_range_equal(plane.interval.range, mapped.interval.range) &&
        (whole || vk_native_plane_attachment_read(hold, image, read, recording, &plane, &prior));
    if (ready) *out = (VkImagePlaneWrite){.plane = plane, .native = hold, .output = {read.scene, read.ordinal | 1},
                                         .batch = batch, .preserves = !whole};
    unlock();
    return ready;
}
