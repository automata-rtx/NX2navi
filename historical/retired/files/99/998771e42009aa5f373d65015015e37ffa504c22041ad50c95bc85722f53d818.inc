static int texture_placed_recording_handed(uint64_t id, uint64_t scene, uint64_t fence) {
    for (const TextureUseBatch *part = texture_uses.sealed_head; part; part = part->next) {
        if (part->id != id) continue;
        return part->fence == scene && part->fence <= fence &&
            __atomic_load_n(&part->handover, __ATOMIC_ACQUIRE) == TEXTURE_BATCH_HANDED;
    }
    return 0;
}

const VkTexImage *vk_texture_placed_transfer_load(const tex_t *texture, const VkTexImage *chosen, RcRegistryPosition at,
        uint64_t fence, VkImagePlane *plane, RcRegistryNativeAttachment *version, uint64_t *read_part) {
    if (!texture || !chosen || !chosen->bound || !rc_registry_position_valid(at) || fence != vk_exec_recording_fence())
        return NULL;
    lock();
    const VkTexImage *selected = NULL;
    if (vk_texture_image_live_locked(chosen)) {
        uint64_t batch = 0;
        VkNativeImageHold *hold = texture_native_use(texture, chosen->image, &batch, 1, NULL);
        if (hold && vk_native_placed_transfer_version(hold, chosen, at, version)) {
            const int active = batch == version->recording.part && vk_exec_recording_command() == version->recording.command;
            const int queued = version->completed || texture_placed_recording_handed(version->recording.part, version->output.scene, fence);
            if (active || queued) {
                selected = vk_native_placed_transfer_read(hold, chosen, at, version->version, queued, plane);
                if (selected) *read_part = batch;
            }
        }
    }
    unlock();
    return selected;
}
