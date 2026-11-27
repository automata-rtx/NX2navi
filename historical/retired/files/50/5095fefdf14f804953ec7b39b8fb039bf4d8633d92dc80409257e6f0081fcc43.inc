#include "focused_material_observation.h"

FocusedMaterial focused_material_info(const tex_t *texture, VkImage image) {
    FocusedMaterial result = {0};
    TexKey key;
    make_key(texture, &key);
    lock();
    Tex *entry = nvn_hm_get(&by_key, &key);
    TextureMaterialInstance *instance = image ? content_use_image_find(image) : NULL;
    TextureMaterial *material = instance ? instance->material :
        entry && (!image || entry->pub.image == image) ? entry->material : NULL;
    const MaterialSource *provider = material ? material->provider : NULL;
    if (provider) {
        result.material = material->id;
        result.provider = (uintptr_t)provider;
        result.provider_format = provider->representation.format;
        result.recipe_format = provider->recipe.d.format;
        result.target_encoding = provider->format.astc_bc;
    }
    if (instance && provider) result.format = provider->representation.format;
    else if (entry && (!image || entry->pub.image == image)) result.format = entry->pub.format;
    unlock();
    return result;
}

int focused_cpu_sample_evict(const tex_t *texture, VkImage image) {
    TexKey key;
    make_key(texture, &key);
    lock();
    Tex *entry = nvn_hm_get(&by_key, &key);
    TextureMaterial *material = entry && entry->pub.image == image ? entry->material : NULL;
    const MaterialSource *provider = material ? material->provider : NULL;
    int result = provider && material->resident.bytes && content_residency_reclaimable(material, 1) &&
        content_reclaim(UINT64_MAX, 1) && entry->material == material && material->provider == provider &&
        !entry->pub.image && !material->resident.image;
    unlock();
    return result;
}
