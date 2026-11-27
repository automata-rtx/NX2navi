// Choose the current resident representation of the authored slot before looking at cold preparation.
// Logical priority belongs to the slot's format and view. Physical placement belongs to the chosen image.
static Tex *slot_resident_choice(const TexSlot *slot, const TexKey *key, int cpu_slot, Tex **exact,
                                 int *address_present) {
    Tex *entry = nvn_hm_get(&by_key, key);
    if (entry && !native_texture_mapping_matches(entry, &slot->t)) entry = NULL;
    *exact = entry;
    if (entry && !entry->released && !slot->finalized) {
        // Every exact entry is linked to its address before publication in by_key.
        if (address_present) *address_present = 1;
        return entry;
    }
    Tex *compatible = NULL;
    Tex *head = nvn_hm_get(&by_addr, &key->addr);
    if (address_present) *address_present = head != NULL;
    for (Tex *p = head; p; p = p->next_at) {
        if (p->released || p->key.d.target != key->d.target || !native_texture_mapping_matches(p, &slot->t)) continue;
        if (same_but_swizzle(&p->key, key) && (!cpu_slot || !slot->finalized || alias_has_gpu_content(p))) return p;
        if (!compatible && (!cpu_slot || alias_has_gpu_content(p)) && follow_size_ok(p, key)) compatible = p;
    }
    return compatible;
}

static int direct_sample_representation(const Tex *entry) {
    return entry && entry->pub.image && !entry->pub.gone && entry->pub.type == VK_IMAGE_TYPE_2D &&
        entry->pub.aspect == VK_IMAGE_ASPECT_COLOR_BIT && entry->pub.samples == 1 &&
        !entry->pub.skip && entry->pub.layers == 1 && (entry->pub.usage & VK_IMAGE_USAGE_SAMPLED_BIT) &&
        (!from_storage(entry) || entry->pub.gpu_owned) && !content_use_image_find(entry->pub.image);
}

// An independently placed depth image can follow its established descriptor association. This path
// uses only the already prepared selection at the same texture epoch and grants lifetime custody.
static int direct_depth_cached(int id, const TexSlot *slot, const Tex *entry, VkImage attachment) {
    return attachment && entry && entry == slot->ce && slot->cgen == agen[sinfo[id] & 0xffff] &&
        entry->pub.image && entry->pub.image != attachment && !entry->pub.gone && !entry->retiring &&
        entry->pub.format == VK_FORMAT_D32_SFLOAT && entry->pub.aspect == VK_IMAGE_ASPECT_DEPTH_BIT &&
        entry->pub.type == VK_IMAGE_TYPE_2D && entry->pub.samples == 1 && !entry->pub.skip &&
        entry->pub.layers == 1 && (entry->pub.usage & VK_IMAGE_USAGE_SAMPLED_BIT) &&
        nvn_gpu_only(entry->pub.addr) && (!from_storage(entry) || entry->pub.gpu_owned) &&
        native_texture_mapping_matches(entry, &slot->t);
}

VkDirectSourceStatus vk_texture_direct_source_locked(int id, VkImage depth_attachment,
        const VkTexImage **image, view_t *view, int *has_view) {
    if (id < 0 || id >= ntslots || !tslots[id].used || pool_ctx || !vk_exec_recording_fence()) return VK_DIRECT_SOURCE_OTHER;
    TexSlot *slot = &tslots[id];
    if (slot->t.d.target != NVN_TEXTURE_TARGET_2D) return VK_DIRECT_SOURCE_OTHER;
    Tex *prepared = slot->ce;
    if (direct_depth_cached(id, slot, prepared, depth_attachment) && slot->cepoch == submit_epoch &&
        prepared->wr_fence <= vk_exec_recording_fence() && !prepared->released && !prepared->up_retry) {
        content_use(prepared);
        touch(prepared);
        *image = &prepared->pub;
        if (view) *view = slot->cview;
        if (has_view) *has_view = slot->chas_view;
        return VK_DIRECT_SOURCE_READY;
    }
    const uint32_t generation = agen[sinfo[id] & 0xffff];
    const int current = slot->sample_owned == SLOT_SAMPLE_NATIVE && slot->ce && slot->cgen == generation;
    Tex *entry = current ? slot->ce : NULL;
    if (!entry || !native_texture_mapping_matches(entry, &slot->t)) {
        TexKey key;
        make_key(&slot->t, &key);
        Tex *exact;
        entry = slot_resident_choice(slot, &key, tex_mirrored(&slot->t), &exact, NULL);
        if (!entry && !tex_mirrored(&slot->t) && exact && !exact->superseded) entry = exact;
    }
    if (!direct_sample_representation(entry) || entry->retiring) return VK_DIRECT_SOURCE_OTHER;

    RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read)) return VK_DIRECT_SOURCE_OTHER;
    int acquire = !current || entry != slot->ce;
    if (acquire && !rc_registry_position_open(rc_registry_runtime(), read)) return VK_DIRECT_SOURCE_OTHER;
    // Only an in-turn initial choice can publish a new resident source. Existing associations retain the
    // renderer's replay ordering and are invalidated by each change in the address bucket or placement.
    if ((acquire || entry->wr_fence > read.scene) && vk_exec_turn_due()) {
        tex_deferred = 1;
        return VK_DIRECT_SOURCE_DEFERRED;
    }
    if (entry->wr_fence > read.scene) return VK_DIRECT_SOURCE_OTHER;
    if (acquire) {
        int selected_view;
        slot_result_view(slot, entry, &slot->cview, &selected_view);
        slot->chas_view = (uint8_t)selected_view;
        slot->ce = entry;
        slot->cgen = generation;
        slot->cepoch = submit_epoch;
        slot->sample_owned = SLOT_SAMPLE_NATIVE;
        slot->cheld = slot->cwant = 0;
        slot->absent_mapping = slot->absent_protection = 0;
    }
    touch(entry);
    *image = &entry->pub;
    if (view) *view = slot->cview;
    if (has_view) *has_view = slot->chas_view;
    return VK_DIRECT_SOURCE_READY;
}
