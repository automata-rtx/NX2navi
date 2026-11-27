static TextureUseBatch *texture_publication_use_locked(TextureImagePublication *publication, int create_batch) {
    RWT_REGION(work_use, RWT_REGION_PUBLICATION_USE);
    // An indexed set can acquire its first material after an earlier draw used the empty set. Remember that real
    // batch too, so the later descriptor update captures its incoming instance before the set can reach the GPU.
    TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(),
        create_batch || publication->head || publication->entry_limit || publication->direct_native);
    if (batch && publication->last_batch != batch->id) {
        for (TextureUseNode *p = publication->head; p; p = p->next)
            texture_batch_insert(batch, p->use.instance, &p->use);
        direct_native_packet_use(publication, batch);
        publication->last_batch = batch->id;
    }
    return batch;
}
uint64_t vk_sampler_publication_use(TextureImagePublication *images, VkSamplerSetLease *lease, int sealed_images) {
    lock();
    // The combined named set cannot be rewritten or destroyed while the recorder owns its lease.
    // That publication already retains the exact material of every projected view.
    if (!sealed_images) texture_publication_use_locked(images, 0);
    uint64_t part = texture_sampler_publication_use_locked(lease, sealed_images ? images : NULL);
    unlock();
    return part;
}

void vk_texture_publication_use(TextureImagePublication *publication) {
    if (!publication) return;
    RWT_REGION_CALL(RWT_REGION_PUBLICATION_LOCK, lock());
    texture_publication_use_locked(publication, 0);
    unlock();
}
// Descriptor pools retain the union of their published instances until their completion owner releases them.
// Extending that union also captures new entries for this recording segment; unchanged entries are hash lookups.
void vk_texture_publication_add_and_use(TextureImagePublication *publication, const VkImage *images, size_t count) {
    if (!publication) return;
    if (publication->entry_limit) rt_fatal("vk: indexed publication used as an unindexed descriptor union");
    lock();
    TextureUseBatch *batch = texture_publication_use_locked(publication, count != 0);
    for (size_t i = 0; i < count; ++i) {
        if (!images[i]) continue;
        TextureMaterialInstance *instance = content_use_image_find(images[i]);
        if (!instance) continue;
        TextureUseNode *previous_head = publication->head;
        TextureUseNode *published = texture_use_insert(&publication->head, publication->buckets, instance, NULL);
        // The active batch already owns all earlier publication entries. Only an insertion adds a new use.
        if (batch && previous_head != publication->head)
            texture_batch_insert(batch, instance, &published->use);
    }
    unlock();
}

