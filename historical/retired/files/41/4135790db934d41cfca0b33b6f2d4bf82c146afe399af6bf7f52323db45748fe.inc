
uint64_t focused_striped_drop_payload(const tex_t *texture, VkImage image) {
    TexKey key;
    make_key(texture, &key);
    lock();
    Tex *entry = nvn_hm_get(&by_key, &key);
    TextureMaterial *material = entry && entry->pub.image == image ? entry->material : NULL;
    MaterialSource *source = material ? material->provider : NULL;
    uint64_t reclaimed = 0;
    if (source && source->segmented && source->stripes) {
        reclaimed = content_drop_providers(UINT64_MAX);
        if (material->provider != source || source->stripes || entry->pub.image != image ||
            material->resident.image != image || content_residency_reclaimable(material, 1))
            reclaimed = 0;
    }
    unlock();
    return reclaimed;
}
