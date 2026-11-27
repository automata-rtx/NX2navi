"""Keep native fallback operands independent of exact logical image authority."""


def header(text, replace):
    text = replace(text, '    uint64_t version, int already_queued, VkImagePlane *);',
                   '    uint64_t version, int already_queued, VkImagePlane *, int *opaque);')
    text = replace(text, '    const VkTexImage *destination;\n    VkImagePlane plane;',
                   '    VkTexImage destination;\n    VkImagePlane plane;')
    return replace(text, 'int vk_native_transfer_custody_pair(VkNativeImageHold *, const VkImagePlane *, const VkImagePlane *, VkTransferCustodyPair *);',
                   'int vk_native_transfer_custody_pair(VkNativeImageHold *, const VkTexImage *, const VkImagePlane *, VkTransferCustodyPair *);')


def memory(text, replace):
    text = replace(text, '''int vk_native_transfer_custody_pair(VkNativeImageHold *destination, const VkImagePlane *dst,
        const VkImagePlane *src, VkTransferCustodyPair *out) {
    if (!destination || !dst || !src || !out || !src->recipe.image || src->recipe.image == dst->recipe.image) return 0;''',
        '''int vk_native_transfer_custody_pair(VkNativeImageHold *destination, const VkTexImage *dst,
        const VkImagePlane *src, VkTransferCustodyPair *out) {
    if (!destination || !dst || !src || !out || !src->recipe.image || src->recipe.image == dst->image) return 0;''')
    text = replace(text, '''        destination->image == dst->recipe.image && destination->fact.generation == dst->birth &&
        destination->plane.owner.id == dst->owner.id;''',
        '''        destination->image == dst->image && destination->fact.generation && !destination->retired;''')
    text = replace(text, '''        if (exact) *out = (VkTransferCustodyPair){.destination = &destination->immutable_plane_recipe, .plane = *dst,
            .source_memory = a->memory, .destination_memory = b->memory, .source_offset = a->offset,
            .source_bytes = a->size, .destination_offset = b->offset, .destination_bytes = b->size};''',
        '''        if (exact) {
            *out = (VkTransferCustodyPair){.destination = *dst, .plane = destination->plane,
                .source_memory = a->memory, .destination_memory = b->memory, .source_offset = a->offset,
                .source_bytes = a->size, .destination_offset = b->offset, .destination_bytes = b->size};
            out->plane.birth = destination->fact.generation;
            out->plane.interval = b->original.interval;
        }''')
    text = replace(text, '''        uint64_t expected, int already_queued, VkImagePlane *plane) {''',
                   '''        uint64_t expected, int already_queued, VkImagePlane *plane, int *opaque) {''')
    return replace(text, '''        plane_binding(hold), hold->plane.birth, read, &version) && version.version == expected &&
        rc_registry_placed_image_read_checked(rc_registry_runtime(), plane_binding(hold), hold->plane.interval,
            version.output, hold->placed_layout.at.initialized, read, already_queued,
            vk_sync_graphics_queue_epoch(), hold->placed_frontier, trace ? &decision : NULL)) {
        *plane = hold->plane;
        selected = &hold->immutable_plane_recipe;
    }''', '''        plane_binding(hold), hold->plane.birth, read, &version) && version.version == expected) {
        const int checked = rc_registry_placed_image_read_checked(rc_registry_runtime(), plane_binding(hold),
            hold->plane.interval, version.output, hold->placed_layout.at.initialized, read, already_queued,
            vk_sync_graphics_queue_epoch(), hold->placed_frontier, trace || opaque ? &decision : NULL);
        // An unresolved writer forbids a typed content claim. The original command may still retain the
        // exact already-selected physical image for its fallback, with a separate disjoint destination check.
        const int fallback = !checked && opaque && decision.gate == RC_PLACED_COPY_BLOCKED &&
            decision.blocker_kind == RC_REGISTRY_UNKNOWN && !decision.blocker_scope;
        if (checked || fallback) {
            if (opaque) *opaque = fallback;
            *plane = hold->plane;
            selected = &hold->immutable_plane_recipe;
        }
    }''')


def uses(text, replace):
    text = replace(text, '''                selected = vk_native_placed_transfer_read(hold, chosen, at, version->version, queued, plane);''',
        '''                int opaque = 0;
                selected = vk_native_placed_transfer_read(hold, chosen, at, version->version, queued, plane,
                    allow_opaque ? &opaque : NULL);
                if (opaque) {
                    version->version = 0;
                    version->initialized = (RcRegistryPosition){0};
                }''')
    return replace(text, '''    if (vk_texture_image_live_locked(chosen)) {
        uint64_t batch = 0;
        VkImagePlane dest;
        VkNativeImageHold *hold = texture_native_use(texture, chosen->image, &batch, 1, NULL);
        ready = hold && batch == source_part && (chosen->bound ? vk_native_placed_plane_prepare(hold, texture, chosen, &dest) :
            vk_native_plane_acquire(hold, texture, chosen, &dest)) && vk_native_transfer_custody_pair(hold, &dest, source, out);
    }''', '''    TextureUseBatch *batch = texture_use_active(fence, 0);
    if (batch && batch->id == source_part && vk_texture_image_live_locked(chosen) &&
        native_texture_mapping_matches((const Tex *)chosen, texture)) {
        VkNativeImageHold *hold = vk_native_image_acquire(chosen->image);
        if (hold) {
            ready = vk_native_transfer_custody_pair(hold, chosen, source, out);
            if (ready) texture_batch_adopt_native(batch, hold);
            else vk_native_image_release(hold);
        }
    }''')


def xfer(text, replace):
    text = replace(text, 'pair.destination ? pair.destination->image : d.img->image',
                   'pair.destination.image ? pair.destination.image : d.img->image')
    text = text.replace('pair.destination->', 'pair.destination.')
    text = text.replace('!pair.destination)', '!pair.destination.image)')
    text = text.replace('if (pair.destination &&', 'if (pair.destination.image &&')
    return replace(text, '    if (pair.destination) vk_texture_transfer_custody_written',
                   '    if (pair.destination.image) vk_texture_transfer_custody_written')
