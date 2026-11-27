static void texture_publication_native_updates(TextureImagePublication *publication) {
    while (publication->pending_native) {
        TexturePublicationNative *pending = publication->pending_native;
        publication->pending_native = pending->next;
        vk_native_image_release(pending->hold);
        free(pending);
    }
}

static void texture_publication_update_selected(TextureImagePublication *publication, uint32_t entry,
                                                 VkImage image, VkNativeImageHold *selected) {
    if (!publication || !publication->entry_limit || entry >= publication->entry_limit ||
        (selected && !vk_native_image_hold_matches(selected, image)))
        rt_fatal("vk: invalid indexed publication update");
    lock();
    TextureMaterialInstance *instance = image ? content_use_image_find(image) : NULL;
    uint32_t at = publication->entry_capacity ? texture_publication_entry_at(publication, entry) : 0;
    TexturePublicationEntry old = publication->entry_capacity ? publication->entries[at] : (TexturePublicationEntry){0};
    VkNativeImageHold *native = selected;
    if (instance || (native && old.native && old.image == image)) {
        if (native) vk_native_image_release(native);
        native = NULL;
    }
    if (!instance && !native && old.native && old.image == image) native = old.native;
    if ((old.use ? old.use->use.instance : NULL) == instance && old.native == native) { unlock(); return; }

    TextureUseNode *replacement = NULL;
    int published = instance || native;
    int had_entry = texture_publication_entry_live(&old);
    if (published && !had_entry) {
        if (publication->entry_count == publication->entry_limit)
            rt_fatal("vk: indexed publication exceeds its descriptor extent");
        texture_publication_entry_reserve(publication);
        at = texture_publication_entry_at(publication, entry);
        publication->entry_count++;
    }
    if (instance) {
        if (old.use && old.use->use.instance == instance) replacement = old.use;
        else {
            replacement = texture_use_insert(&publication->head, publication->buckets, instance, NULL);
            if (replacement->publication_refs == UINT32_MAX) rt_fatal("vk: material publication reference overflow");
            replacement->publication_refs++;
            TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(), 0);
            if (batch && publication->last_batch == batch->id)
                texture_use_insert(&batch->head, batch->buckets, instance, &replacement->use);
        }
    }
    if (published) publication->entries[at] = (TexturePublicationEntry){entry, replacement, image, native};
    else if (had_entry) texture_publication_entry_remove(publication, at);
    if (old.use && old.use != replacement && !--old.use->publication_refs && !old.use->publication_pending) {
        old.use->publication_pending = 1;
        old.use->publication_pending_next = publication->pending;
        publication->pending = old.use;
    }
    if (old.native && old.native != native) {
        TexturePublicationNative *pending = malloc(sizeof *pending);
        if (!pending) rt_fatal("vk: retaining old native descriptor image until update");
        *pending = (TexturePublicationNative){old.native, publication->pending_native};
        publication->pending_native = pending;
    }
    unlock();
}

void vk_texture_publication_update(TextureImagePublication *publication, uint32_t entry, VkImage image) {
    texture_publication_update_selected(publication, entry, image, NULL);
}

void vk_texture_publication_update_native(TextureImagePublication *publication, uint32_t entry, VkImage image,
                                           VkNativeImageHold *selected) {
    texture_publication_update_selected(publication, entry, image, selected);
}
