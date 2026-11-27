// Each packet retains one physical owner per selected image. The current part also takes its own reference
// when the packet is used. A late registration can invalidate a subsequent selection without altering either.
static void direct_native_packet_use(TextureImagePublication *publication, TextureUseBatch *batch) {
    for (TexturePublicationNative *p = publication->direct_native; p; p = p->next) {
        vk_native_image_retain(p->hold);
        texture_batch_adopt_native(batch, p->hold);
    }
}

static void direct_native_packet_release(TextureImagePublication *publication) {
    TexturePublicationNative *p = publication->direct_native;
    while (p) {
        TexturePublicationNative *next = p->next;
        vk_native_image_release(p->hold);
        free(p);
        p = next;
    }
    free(publication->direct_native_by_image.keys);
    free(publication->direct_native_by_image.vals);
}

static int direct_depth_cached(int id, const TexSlot *, const Tex *, VkImage attachment);

static VkNativeImageHold *direct_native_packet_hold(TextureImagePublication **packet,
                                                       VkImage image, uint64_t fence) {
    if (!*packet) *packet = vk_texture_publication_create(NULL, 0, NULL);
    TextureImagePublication *publication = *packet;
    if (publication->entry_limit) rt_fatal("vk: direct sample captured by indexed descriptor owner");
    VkNativeImageHold *hold = publication->direct_native_by_image.klen ?
        nvn_hm_get(&publication->direct_native_by_image, &image) : NULL;
    if (!hold) {
        // Existing canonical placement remains authoritative when it exists. For other aliases this
        // adopts lifetime custody of their selected Vulkan representation without guessing a placement.
        hold = vk_native_image_hold_selected(image);
        if (!hold) rt_fatal("vk: cannot retain selected native graphics sample");
        TexturePublicationNative *node = malloc(sizeof *node);
        if (!node) rt_fatal("vk: allocating native graphics sample packet ownership");
        if (!publication->direct_native_by_image.klen)
            nvn_hm_init(&publication->direct_native_by_image, sizeof image);
        nvn_hm_put(&publication->direct_native_by_image, &image, hold);
        *node = (TexturePublicationNative){hold, publication->direct_native};
        publication->direct_native = node;
        TextureUseBatch *batch = texture_use_active(fence, 1);
        vk_native_image_retain(hold);
        texture_batch_adopt_native(batch, hold);
    }
    return hold;
}

int vk_texture_direct_depth_pair_locked(TextureImagePublication **packet, int id, VkImage image,
        const VkTexImage *attachment, const tex_t *attachment_texture, uint64_t owners[2]) {
    const uint64_t fence = vk_exec_recording_fence();
    if (!fence || !vk_exec_recording_command() || !rc_registry_position_valid(vk_exec_resource_position()) ||
        id < 0 || id >= ntslots || !tslots[id].used || !attachment || !attachment_texture ||
        attachment->format != VK_FORMAT_D32_SFLOAT || !vk_texture_image_live_locked(attachment) ||
        !native_texture_mapping_matches((const Tex *)attachment, attachment_texture)) return 0;
    const TexSlot *slot = &tslots[id];
    const Tex *entry = slot->ce;
    if (!direct_depth_cached(id, slot, entry, attachment->image) || entry->pub.image != image) return 0;

    // These are the two views already selected by the draw and its render pass. Retention preserves
    // those Vulkan allocations without establishing defined bytes or changing either image layout.
    VkNativeImageHold *hold[2] = {direct_native_packet_hold(packet, image, fence),
        direct_native_packet_hold(packet, attachment->image, fence)};
    if (owners) {
        for (unsigned i = 0; i < 2; i++) {
            VkNativeImageFact fact;
            if (!vk_native_image_fact(hold[i], &fact, NULL)) rt_fatal("vk: missing retained D32 descriptor owner");
            owners[i] = fact.generation;
        }
    }
    return 1;
}

void vk_texture_direct_sample_locked(TextureImagePublication **packet, int id, VkImage image, VkImageView view,
                                      VkDirectNativeSample *sample) {
    if (sample) *sample = (VkDirectNativeSample){0};
    uint64_t fence = vk_exec_recording_fence();
    RcRegistryPosition position = vk_exec_resource_position();
    if (!packet || !image || !view || !fence || !vk_exec_recording_command() ||
        !rc_registry_position_valid(position) || id < 0 || id >= ntslots || !tslots[id].used) return;
    const TexSlot *slot = &tslots[id];
    const Tex *entry = slot->ce;
    if (!entry || slot->cgen != agen[sinfo[id] & 0xffff] || entry->pub.image != image || entry->pub.gone ||
        entry->pub.type != VK_IMAGE_TYPE_2D || entry->pub.samples != 1 || entry->pub.aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        !(entry->pub.usage & VK_IMAGE_USAGE_SAMPLED_BIT) || content_use_image_find(image) ||
        (from_storage(entry) && !entry->pub.gpu_owned && !entry->pub.bound) ||
        !native_texture_mapping_matches(entry, &slot->t)) return;
    VkNativeImageHold *hold = direct_native_packet_hold(packet, image, fence);
    if (!sample) return;
    TextureUseBatch *batch = texture_use_active(fence, 1);
    VkNativeImageFact fact;
    if (!vk_native_image_fact(hold, &fact, NULL)) rt_fatal("vk: missing selected native graphics sample owner");
    *sample = (VkDirectNativeSample){.position = position, .owner = fact.generation, .part = batch->id,
        .registration = sinfo[id] >> 16, .serial = entry->t.serial, .address = entry->pub.addr, .bytes = entry->t.L.size,
        .mapping = fact.placement.original.interval.mapping, .writer = entry->wr_fence, .format = entry->pub.format,
        .image = image, .view = view, .usage = entry->pub.usage, .bound = entry->pub.bound, .gpu_owned = entry->pub.gpu_owned,
        .direct_source = slot->sample_owned == SLOT_SAMPLE_NATIVE ? (fact.placement.original.interval.mapping ? 1 : 2) : 0,
        .authored_serial = slot->t.serial};
}
