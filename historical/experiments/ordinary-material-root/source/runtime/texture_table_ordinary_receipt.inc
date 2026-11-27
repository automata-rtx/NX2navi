int vk_texture_table_ordinary_receipt_mode(void) {
    static int configured;
    if (!configured) {
        int mode = rt_knob("TEXTURE_TABLE_ORDINARY_RECEIPT", "0");
        configured = mode == 1 || mode == 2 ? mode : -1;
    }
    return configured > 0 ? configured : 0;
}

// Resolve the current winner without constructing or uploading an image. The stored address is compared only
// after finding a current entry in the texture index. The installed view hold, not the entry pointer, owns it.
int vk_texture_table_ordinary_read_locked(const VkTextureTableCut *cut, uint32_t cell, uint64_t registration,
    VkTableSelection *prior, RcSourceRange range, VkImage image, const VkTextureTableViewHold *hold,
    RcRegistryPosition *deadline, int shadow) {
    if (tex_deferred || prior->kind != VK_TABLE_SELECTION_ORDINARY || !prior->serial || !image || !hold ||
        !hold->material || !rc_range_valid(range) || !vk_texture_table_cut_current_locked(cut)) return VT_ORD_SCOPE;
    int current;
    const ImageTableRegistration *selected = texture_table_registration_at_locked(cut, cell, &current);
    if (!selected || !current || selected->handle.id != registration || selected->finalized || selected->wanted)
        return VT_ORD_REGISTRATION;
    TexSlot slot = {.used = 1, .t = selected->descriptor, .v = selected->view, .has_view = selected->has_view};
    TexKey key;
    make_key(&slot.t, &key);
    if (nvn_gpu_only(key.addr) || !tex_mirrored(&slot.t) ||
        !rc_range_equal(range, (RcSourceRange){1, key.addr, slot.t.L.size})) return VT_ORD_REGISTRATION;
    Tex *own;
    int address_present;
    Tex *entry = slot_resident_choice(&slot, &key, 1, &own, &address_present);
    if (!address_present || !entry || entry != own || entry != prior->resident) return VT_ORD_WINNER;
    if (entry->t.serial != slot.t.serial || entry->pub.image != image || entry->pub.addr != range.offset ||
        entry->t.L.size != range.size || entry->released || entry->retiring || entry->overwritten ||
        entry->superseded || entry->gpu_dirty || entry->pub.gpu_owned || entry->pub.gone ||
        !from_storage(entry) || !entry->uploaded || entry->up_retry || entry->material_writable ||
        entry->content_revision || entry->checked != submit_epoch || entry->material_version.id != prior->serial)
        return VT_ORD_LIFETIME;
    const TextureMaterial *material = entry->material;
    if (!material || !material->ready || !material->provider || !material->resident.instance ||
        material->resident.image != image || material->resident.instance != hold->material->use.instance ||
        material->resident.instance->queued ||
        !rc_input_equal(&entry->material_version.input, &material->input) ||
        !vk_native_image_hold_current(hold->native, image, hold->key[1])) return VT_ORD_LIFETIME;
    // A global transition can belong to unrelated memory. Prove this exact range independently before
    // reusing its material; a change to the bound bytes is dirty even while the physical image is unchanged.
    const uint64_t bytes = vk_mem_dependency_serial();
    const int range_check = bytes != prior->source_bytes;
    if (!bytes || !prior->source_bytes ||
        !vk_mem_dependency_range_unchanged(range.offset, range.size, prior->source_bytes)) return VT_ORD_BYTES;
    const RcRegistryPosition at = vk_exec_resource_position();
    const RcRegistryReadObservation old_read = entry->source_read_permission;
    const TextureBindingProof old_binding = entry->binding_proof, old_schedule = entry->pool_binding_proof;
    const RcRegistryPosition old_edge = entry->pool_schedule_edge;
    int result = VT_ORD_PERMISSION;
    if (source_binding_current(entry) && entry->material_version.id == prior->serial) {
        result = VT_ORD_SCHEDULE;
        if (source_table_schedule(entry, 1, at, deadline)) {
            result = VT_ORD_RACE;
            if (source_binding_proof_stable(&entry->binding_proof) &&
                entry->pool_binding_proof.authority == rc_registry_authority_epoch(rc_registry_runtime()) &&
                vk_mem_dependency_range_unchanged(range.offset, range.size, bytes))
                result = range_check ? VT_ORD_ACCEPT_RANGE : VT_ORD_ACCEPT_GLOBAL;
        }
    }
    if (shadow || result < VT_ORD_ACCEPT_GLOBAL) {
        entry->source_read_permission = old_read;
        entry->binding_proof = old_binding;
        entry->pool_binding_proof = old_schedule;
        entry->pool_schedule_edge = old_edge;
    } else {
        resolve_stale = 0;
        entry->named_table_selected = 1;
    }
    if (result >= VT_ORD_ACCEPT_GLOBAL) prior->source_bytes = bytes;
    return result;
}
