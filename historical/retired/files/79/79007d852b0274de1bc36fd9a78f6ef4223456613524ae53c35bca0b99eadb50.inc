// Choose the current resident representation of the authored slot before looking at cold preparation.
// Logical priority belongs to the slot's format and view. Physical placement belongs to the chosen image.
static Tex *slot_resident_choice(const TexSlot *slot, const TexKey *key, int cpu_slot, Tex **exact) {
    Tex *entry = nvn_hm_get(&by_key, key);
    if (entry && !native_texture_mapping_matches(entry, &slot->t)) entry = NULL;
    *exact = entry;
    if (entry && !entry->released && !slot->finalized) return entry;
    Tex *compatible = NULL;
    for (Tex *p = nvn_hm_get(&by_addr, &key->addr); p; p = p->next_at) {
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

VkDirectSourceStatus vk_texture_direct_source_locked(int id, const VkTexImage **image, view_t *view, int *has_view) {
    if (id < 0 || id >= ntslots || !tslots[id].used || pool_ctx || !vk_exec_recording_fence()) return VK_DIRECT_SOURCE_OTHER;
    TexSlot *slot = &tslots[id];
    if (slot->t.d.target != NVN_TEXTURE_TARGET_2D) return VK_DIRECT_SOURCE_OTHER;
    const uint32_t generation = agen[sinfo[id] & 0xffff];
    const int current = slot->sample_owned == SLOT_SAMPLE_NATIVE && slot->ce && slot->cgen == generation;
    Tex *entry = current ? slot->ce : NULL;
    if (!entry || !native_texture_mapping_matches(entry, &slot->t)) {
        TexKey key;
        make_key(&slot->t, &key);
        Tex *exact;
        entry = slot_resident_choice(slot, &key, tex_mirrored(&slot->t), &exact);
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
