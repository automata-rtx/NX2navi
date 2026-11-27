static int placed_transfer_shape(const VkNativeImageHold *hold, const VkTexImage *chosen) {
    return hold && chosen && hold->uses && hold->pool_placement && hold->plane.owner.id &&
        chosen->bound && !chosen->gone && !chosen->mirrored && hold->image == chosen->image &&
        hold->plane.birth == hold->fact.generation && hold->plane.recipe.format == chosen->format &&
        hold->plane.recipe.aspect == chosen->aspect && hold->plane.recipe.levels == chosen->levels &&
        hold->plane.recipe.layers == chosen->layers && hold->plane.recipe.width == chosen->width &&
        hold->plane.recipe.height == chosen->height;
}

int vk_native_placed_transfer_version(VkNativeImageHold *hold, const VkTexImage *chosen, RcRegistryPosition read,
                                      RcRegistryNativeAttachment *version) {
    native_image_lock();
    const int exact = placed_transfer_shape(hold, chosen) && rc_registry_placed_image_version(rc_registry_runtime(),
        plane_binding(hold), hold->plane.birth, read, version);
    plat_rmutex_unlock(&cmd_lock);
    return exact;
}

const VkTexImage *vk_native_placed_transfer_read(VkNativeImageHold *hold, const VkTexImage *chosen, RcRegistryPosition read,
        uint64_t expected, int already_queued, VkImagePlane *plane) {
    native_image_lock();
    const VkTexImage *selected = NULL;
    RcRegistryNativeAttachment version;
    if (placed_transfer_shape(hold, chosen) && rc_registry_placed_image_version(rc_registry_runtime(),
        plane_binding(hold), hold->plane.birth, read, &version) && version.version == expected &&
        rc_registry_placed_image_read_current(rc_registry_runtime(), plane_binding(hold), hold->plane.interval,
            version.output, hold->placed_layout.at.initialized, read, already_queued)) {
        *plane = hold->plane;
        selected = &hold->immutable_plane_recipe;
    }
    plat_rmutex_unlock(&cmd_lock);
    return selected;
}
