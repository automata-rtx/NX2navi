VkNativeImageHold *vk_native_image_hold_selected(VkImage image) {
    if (!image) return NULL;
    native_image_lock();
    // The renderer has selected this live VkImage and view under the texture lock. Establish only
    // lifetime custody. An existing canonical placement and content epoch remain untouched.
    VkNativeImageHold *hold = native_image_register(image, 0);
    if (hold) {
        if (hold->uses == UINT_MAX) rt_fatal("vk: native image use count exhausted");
        hold->uses++;
        hold->table_selected = 1;
    }
    plat_rmutex_unlock(&cmd_lock);
    return hold;
}

int vk_native_image_hold_retired(const VkNativeImageHold *hold) {
    return hold && (__atomic_load_n(&hold->retired, __ATOMIC_ACQUIRE) ||
                    __atomic_load_n(&hold->table_disused, __ATOMIC_ACQUIRE));
}

int vk_native_image_hold_matches(const VkNativeImageHold *hold, VkImage image) {
    return hold && image && hold->image == image;
}

void vk_native_image_retain(VkNativeImageHold *hold) {
    if (!hold) return;
    native_image_lock();
    if (!hold->uses || hold->uses == UINT_MAX) rt_fatal("vk: invalid native image custody retain");
    hold->uses++;
    plat_rmutex_unlock(&cmd_lock);
}
