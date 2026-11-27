// Force the production material eviction path while preserving the provider for the next real draw.
int focused_cpu_sample_evict(const tex_t *texture, VkImage image) {
    lock();
    TexKey key;
    make_key(texture, &key);
    Tex *entry = nvn_hm_get(&by_key, &key);
    TextureMaterial *material = entry && entry->pub.image == image ? entry->material : NULL;
    const MaterialSource *provider = material ? material->provider : NULL;
    int result = provider && material->resident.bytes && content_reclaim(material->resident.bytes, 1) &&
        entry->material == material && material->provider == provider && !entry->pub.image && !material->resident.image;
    unlock();
    return result;
}
