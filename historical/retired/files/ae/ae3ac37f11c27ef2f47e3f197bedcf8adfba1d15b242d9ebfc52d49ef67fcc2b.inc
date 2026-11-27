int vk_texture_table_view_indirect_ready(const VkTextureTableViewHold *held, VkImage image, uint64_t upload_submitted) {
    if (!held || !vk_native_image_hold_matches(held->native, image)) return 0;
    // The ordered named resolver already selected this exact image. Native storage can remain writable
    // under its original ordered effects while the descriptor and its retained view stay immutable.
    const TextureMaterialInstance *material = held->material ? held->material->use.instance : NULL;
    return !material || material->upload_sequence <= upload_submitted;
}
