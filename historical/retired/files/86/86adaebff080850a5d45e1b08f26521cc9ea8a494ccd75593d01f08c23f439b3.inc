static int named_native_eligible(const Tex *entry) {
    return entry && entry->pub.image && nvn_gpu_only(entry->pub.addr) && !entry->material &&
        !from_storage(entry) && !entry->retiring && !entry->pub.gone &&
        !entry->up_retry && !entry->overwritten && !entry->superseded;
}

static Tex *named_native_winner_locked(const VkTextureTableCut *cut, uint32_t cell) {
    const ImageTableRegistration *selected = texture_table_registration_at_locked(cut, cell, NULL);
    if (!selected || selected->finalized || selected->wanted || !nvn_gpu_only((uintptr_t)selected->descriptor.mem)) return NULL;
    TexKey key;
    make_key(&selected->descriptor, &key);
    TexSlot query = {.used = 1, .t = selected->descriptor};
    Tex *own;
    Tex *entry = slot_resident_choice(&query, &key, 0, &own, NULL);
    if (!entry && own && !own->superseded) entry = own;
    return entry == own && named_native_eligible(entry) ? entry : NULL;
}

int vk_texture_table_native_mapping_locked(const VkTextureTableCut *cut, uint32_t cell,
                                           VkTextureTableNativeMapping *out) {
    const ImageTableRegistration *selected = texture_table_registration_at_locked(cut, cell, NULL);
    if (!selected || selected->finalized || selected->wanted) return 0;
    const uint64_t topology = vk_native_effect_topology();
    VkNativeMapping mapping;
    const int mapped = vk_native_mapping_capture(&selected->descriptor, &mapping);
    if (topology != vk_native_effect_topology()) return 0;
    *out = (VkTextureTableNativeMapping){.topology = topology, .mapped = mapped};
    return 1;
}

int vk_texture_table_native_capture_locked(const VkTextureTableCut *cut, uint32_t cell, VkImage image, uintptr_t winner,
                                           VkTextureTableNativeProof *out) {
    const Tex *entry = named_native_winner_locked(cut, cell);
    if (!entry || (uintptr_t)entry != winner || entry->pub.image != image) return 0;
    out->winner = winner;
    memcpy(&out->image, &entry->pub, sizeof out->image);
    return 1;
}

int vk_texture_table_native_current_locked(const VkTextureTableCut *cut, uint32_t cell,
                                           const VkTextureTableNativeProof *proof, const VkTextureTableViewHold *hold) {
    if (!hold || !vk_native_image_hold_matches(hold->native, proof->image.image) ||
        vk_texture_table_view_retired_locked((VkTextureTableViewHold *)hold)) return 0;
    Tex *entry = named_native_winner_locked(cut, cell);
    if (!entry || (uintptr_t)entry != proof->winner || memcmp(&entry->pub, &proof->image, sizeof proof->image)) return 0;
    // This is the exact key's existing native winner under the same resident priority as slot_resolve.
    // Native-only freshness has no upload or source permission to renew. Keep its ordinary use credit.
    if (!entry->released && (!entry->uploaded || entry->checked != submit_epoch)) {
        entry->checked = submit_epoch;
        entry->checked_authority = rc_registry_authority_epoch(rc_registry_runtime());
        entry->use_round = look_round;
        entry->use_frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    }
    return 1;
}

