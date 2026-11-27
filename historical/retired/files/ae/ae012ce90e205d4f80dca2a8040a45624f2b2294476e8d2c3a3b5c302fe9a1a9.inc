VkNativeImageHold *vk_native_image_hold_selected_generation(VkImage image, uint64_t *generation) {
    if (generation) *generation = 0;
    if (!image) return NULL;
    native_image_lock();
    // The renderer has selected this live VkImage and view under the texture lock. Establish only
    // lifetime custody. An existing canonical placement and content epoch remain untouched.
    VkNativeImageHold *hold = native_image_register(image, 0);
    if (hold) {
        if (hold->uses == UINT_MAX) rt_fatal("vk: native image use count exhausted");
        hold->uses++;
        hold->table_selected = 1;
        if (generation) *generation = hold->fact.generation;
    }
    plat_rmutex_unlock(&cmd_lock);
    return hold;
}

VkNativeImageHold *vk_native_image_hold_selected(VkImage image) {
    return vk_native_image_hold_selected_generation(image, NULL);
}

struct VkTextureTableViewHold {
    uint64_t key[3];
    VkNativeImageHold *native;
    TextureUseNode *material;
    uint32_t refs;
};

static nvn_hmap texture_table_view_holds;
static TextureImagePublication texture_table_view_materials;

VkTextureTableViewHold *vk_texture_table_view_hold_locked(VkImage image) {
    uint64_t generation;
    VkNativeImageHold *native = vk_native_image_hold_selected_generation(image, &generation);
    if (!native) return NULL;
    TextureMaterialInstance *material = content_use_image_find(image);
    const uint64_t key[] = {(uintptr_t)native, generation, material ? material->value.id : 0};
    if (!texture_table_view_holds.klen) nvn_hm_init(&texture_table_view_holds, sizeof key);
    VkTextureTableViewHold *held = nvn_hm_get(&texture_table_view_holds, key);
    if (held) {
        vk_texture_table_view_hold_retain(held);
        vk_native_image_release(native);
        return held;
    }
    held = calloc(1, sizeof *held);
    if (!held) {
        vk_native_image_release(native);
        return NULL;
    }
    memcpy(held->key, key, sizeof held->key);
    held->native = native;
    held->refs = 1;
    if (material) {
        held->material = texture_use_insert(&texture_table_view_materials.head, texture_table_view_materials.buckets,
                                            material, NULL);
        held->material->publication_refs++;
    }
    nvn_hm_put(&texture_table_view_holds, held->key, held);
    return held;
}

VkTextureTableViewHold *legacy_view_hold_locked(VkImage image) {
    VkNativeImageHold *native = vk_native_image_hold_selected(image);
    VkNativeImageFact fact;
    if (!native || !vk_native_image_fact(native, &fact, NULL)) {
        vk_native_image_release(native);
        return NULL;
    }
    TextureMaterialInstance *material = content_use_image_find(image);
    const uint64_t key[] = {(uintptr_t)native, fact.generation, material ? material->value.id : 0};
    if (!texture_table_view_holds.klen) nvn_hm_init(&texture_table_view_holds, sizeof key);
    VkTextureTableViewHold *held = nvn_hm_get(&texture_table_view_holds, key);
    if (held) {
        vk_texture_table_view_hold_retain(held);
        vk_native_image_release(native);
        return held;
    }
    held = calloc(1, sizeof *held);
    if (!held) {
        vk_native_image_release(native);
        return NULL;
    }
    memcpy(held->key, key, sizeof held->key);
    held->native = native;
    held->refs = 1;
    if (material) {
        held->material = texture_use_insert(&texture_table_view_materials.head, texture_table_view_materials.buckets,
                                            material, NULL);
        held->material->publication_refs++;
    }
    nvn_hm_put(&texture_table_view_holds, held->key, held);
    return held;
}

