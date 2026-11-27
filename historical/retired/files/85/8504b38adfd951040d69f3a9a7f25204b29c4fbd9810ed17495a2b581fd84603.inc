// A selected view can outlive the material's current association before a descriptor set adopts it.
// Share one retained material use per physical image generation while any desired or suspended view exists.
#include "vk_texture_table.h"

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

void vk_texture_table_view_hold_retain(VkTextureTableViewHold *held) {
    if (held && __atomic_add_fetch(&held->refs, 1, __ATOMIC_RELAXED) < 2)
        rt_fatal("vk: invalid texture table view retain");
}

void vk_texture_table_view_hold_release_locked(VkTextureTableViewHold *held) {
    if (!held) return;
    if (!__atomic_sub_fetch(&held->refs, 1, __ATOMIC_ACQ_REL)) {
        nvn_hm_del(&texture_table_view_holds, held->key);
        if (held->material && !--held->material->publication_refs)
            texture_publication_use_remove(&texture_table_view_materials, held->material);
        vk_native_image_release(held->native);
        free(held);
    }
}

void vk_texture_table_view_hold_release(VkTextureTableViewHold *held) {
    if (!held) return;
    lock();
    vk_texture_table_view_hold_release_locked(held);
    unlock();
}

int vk_texture_table_view_retired_locked(VkTextureTableViewHold *held) {
    return held && (vk_native_image_hold_retired(held->native) ||
                    (held->material && held->material->use.instance->queued));
}

int vk_texture_table_view_indirect_ready(const VkTextureTableViewHold *held, VkImage image, uint64_t upload_submitted) {
    if (!held || !vk_native_image_hold_matches(held->native, image)) return 0;
    // The ordered named resolver already selected this exact image. Native storage can remain writable
    // under its original ordered effects while the descriptor and its retained view stay immutable.
    const TextureMaterialInstance *material = held->material ? held->material->use.instance : NULL;
    return !material || material->upload_sequence <= upload_submitted;
}
