"""Use one exact original native transfer pair without publishing an opaque byte projection."""


def header(text, replace):
    anchor = 'void vk_native_placed_unknown_write_reason(VkImage, const char *);'
    return replace(text, anchor, '''typedef struct {
    const VkTexImage *destination;
    VkImagePlane plane;
    VkDeviceMemory source_memory, destination_memory;
    uint64_t source_offset, source_bytes, destination_offset, destination_bytes;
} VkTransferCustodyPair;
int vk_native_transfer_custody_pair(VkNativeImageHold *, const VkImagePlane *, const VkImagePlane *, VkTransferCustodyPair *);
int vk_texture_transfer_custody_pair(const tex_t *, const VkTexImage *, const VkImagePlane *, uint64_t,
    uint64_t, VkTransferCustodyPair *);
void vk_texture_transfer_custody_written(const VkTexImage *, VkImage);

''' + anchor)


def memory(text, replace):
    anchor = 'int vk_native_placed_overlap(VkImage src, VkImage dst) {'
    return replace(text, anchor, '''int vk_native_transfer_custody_pair(VkNativeImageHold *destination, const VkImagePlane *dst,
        const VkImagePlane *src, VkTransferCustodyPair *out) {
    if (!destination || !dst || !src || !out || !src->recipe.image || src->recipe.image == dst->recipe.image) return 0;
    native_image_lock();
    const VkNativeImageHold *source = *native_image_link(src->recipe.image);
    int exact = source && source->uses && destination->uses && source->pool_placement &&
        source->fact.generation == src->birth && source->plane.owner.id == src->owner.id &&
        destination->image == dst->recipe.image && destination->fact.generation == dst->birth &&
        destination->plane.owner.id == dst->owner.id;
    if (exact) {
        const VkNativePlacement *a = &source->fact.placement, *b = &destination->fact.placement;
        exact = a->memory && b->memory && a->size && b->size && a->size <= UINT64_MAX - a->offset &&
            b->size <= UINT64_MAX - b->offset && !placed_overlap(a, b);
        if (exact) *out = (VkTransferCustodyPair){.destination = &destination->immutable_plane_recipe, .plane = *dst,
            .source_memory = a->memory, .destination_memory = b->memory, .source_offset = a->offset,
            .source_bytes = a->size, .destination_offset = b->offset, .destination_bytes = b->size};
    }
    plat_rmutex_unlock(&cmd_lock);
    return exact;
}

''' + anchor)


def texture_uses(text, replace):
    anchor = 'void vk_texture_attachment_written(VkImage image, uint64_t fence, int retained) {'
    return replace(text, anchor, '''int vk_texture_transfer_custody_pair(const tex_t *texture, const VkTexImage *chosen,
        const VkImagePlane *source, uint64_t source_part, uint64_t fence, VkTransferCustodyPair *out) {
    if (!texture || !chosen || !source_part || fence != vk_exec_recording_fence()) return 0;
    lock();
    int ready = 0;
    if (vk_texture_image_live_locked(chosen)) {
        uint64_t batch = 0;
        VkImagePlane dest;
        VkNativeImageHold *hold = texture_native_use(texture, chosen->image, &batch, 1, NULL);
        ready = hold && batch == source_part && (chosen->bound ? vk_native_placed_plane_prepare(hold, texture, chosen, &dest) :
            vk_native_plane_acquire(hold, texture, chosen, &dest)) && vk_native_transfer_custody_pair(hold, &dest, source, out);
    }
    unlock();
    return ready;
}

''' + anchor)


def texture(text, replace):
    anchor = 'void vk_texture_gpu_written(const tex_t *t) {'
    return replace(text, anchor, '''void vk_texture_transfer_custody_written(const VkTexImage *selected, VkImage issued) {
    lock();
    // The original writable lookup selected this Tex member. Reuse it instead of rediscovering a
    // destination by address after the retained command already bound an exact native output.
    if (!selected || selected->image != issued || !vk_texture_image_live_locked(selected))
        rt_fatal("vk: retained copy destination changed at emission");
    gpu_written_prepared((Tex *)selected);
    unlock();
}

''' + anchor)


def xfer(text, replace):
    text = replace(text, '''    NativeTransferSource retained = {0};
    VkImagePlaneWrite output = {0};''', '''    NativeTransferSource retained = {0};
    VkTransferCustodyPair pair = {0};
    VkImagePlaneWrite output = {0};''')
    text = replace(text, '''        if (!decline && s.img->bound && d.img->bound && vk_native_placed_overlap(s.img->image, d.img->image))
            decline = "physical-alias";''', '''        const int identical = s.img->image == d.img->image && s.level == d.level &&
            s.layer0 == d.layer0 && s.nz == d.nz && s.z == d.z && s.x == d.x && s.y == d.y;
        if (s.img->format == VK_FORMAT_D32_SFLOAT && identical) return;
        if (s.img->bound && d.img->bound && vk_native_placed_overlap(s.img->image, d.img->image)) {
            if (s.img->format == VK_FORMAT_D32_SFLOAT) {
                // Vulkan cannot copy between overlapping selected placements. A separate exact source
                // representation is needed before this command can derive any destination contents.
                transfer_plane_decline("physical-alias", p, &s, &d, &cp);
                return;
            }
            if (!decline) decline = "physical-alias";
        }''')
    text = replace(text, 's.img->bound && !d.img->bound && s.img->format == VK_FORMAT_D32_SFLOAT &&',
                   's.img->bound && s.img->format == VK_FORMAT_D32_SFLOAT &&')
    text = replace(text, '''            if (retained.image && !retained.custody_part) {''', '''            if (retained.custody_part && !vk_texture_transfer_custody_pair(p->dst, d.img, &retained.plane,
                    retained.custody_part, ex->fence, &pair)) {
                retained.custody_part = 0;
                retained.image = NULL;
                decline = "destination-custody-unproved";
            }
            if (retained.image) {''')
    text = replace(text, '''                                                   whole, ex->fence, &output, &projected))
                    decline = "destination-unproved";
            } else if (!retained.image) decline = "source-unproved";''',
        '''                                                   whole, ex->fence, &output, &projected) && !retained.custody_part)
                    decline = "destination-unproved";
            } else if (!decline) decline = "source-unproved";''')
    text = replace(text, '''        vkCmdCopyImage(ex->cb, input, VK_IMAGE_LAYOUT_GENERAL, d.img->image, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);''',
        '''        const VkImage destination = pair.destination ? pair.destination->image : d.img->image;
        vkCmdCopyImage(ex->cb, input, VK_IMAGE_LAYOUT_GENERAL, destination, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);''')
    text = replace(text, '''if (retained.custody_part && rt_knob("NATIVE_TRANSFER_TRACE", "0")) {''',
                   '''if (pair.destination && rt_knob("NATIVE_TRANSFER_TRACE", "0")) {''')
    text = replace(text, '''"source_image=%p source_birth=%llu source_owner=%llu source_mapping=%llu destination_image=%p "
                   "format=%u w=%u h=%u definedness=opaque", world, (unsigned long long)at.scene,''',
        '''"source_image=%p source_birth=%llu source_owner=%llu source_mapping=%llu destination_image=%p "
                   "destination_birth=%llu destination_owner=%llu destination_mapping=%llu destination_bound=%u "
                   "src_memory=%p src_offset=%llu src_bytes=%llu dst_memory=%p dst_offset=%llu dst_bytes=%llu "
                   "output_registered=%d format=%u w=%u h=%u definedness=opaque", world, (unsigned long long)at.scene,''')
    text = replace(text, '''                   (unsigned long long)retained.plane.interval.mapping, (void *)d.img->image,
                   (unsigned)d.img->format, d.w, d.h);''', '''                   (unsigned long long)retained.plane.interval.mapping, (void *)pair.destination->image,
                   (unsigned long long)pair.plane.birth, (unsigned long long)pair.plane.owner.id,
                   (unsigned long long)pair.plane.interval.mapping, (unsigned)pair.destination->bound,
                   (void *)pair.source_memory, (unsigned long long)pair.source_offset, (unsigned long long)pair.source_bytes,
                   (void *)pair.destination_memory, (unsigned long long)pair.destination_offset,
                   (unsigned long long)pair.destination_bytes, owned, (unsigned)d.img->format, d.w, d.h);''')
    text = replace(text, '''    if (owned) transfer_plane_receipt(&retained, &output, &s, &d, projected);
    else {''', '''    if (owned && !pair.destination) transfer_plane_receipt(&retained, &output, &s, &d, projected);
    if (!owned) {''')
    return replace(text, '''    resource_image_written((uint64_t)(uintptr_t)d.img->image, d.img->addr);
    vk_texture_gpu_written(p->dst);
    gpu_output_copy_destination(&d, GPU_OUTPUT_COPY_IMAGE);''', '''    if (pair.destination) vk_texture_transfer_custody_written(d.img, pair.destination->image);
    else {
        resource_image_written((uint64_t)(uintptr_t)d.img->image, d.img->addr);
        vk_texture_gpu_written(p->dst);
    }
    gpu_output_copy_destination(&d, GPU_OUTPUT_COPY_IMAGE);''')
