int vk_texture_table_view_retired_locked(VkImage image, VkNativeImageHold *hold) {
    if (vk_native_image_hold_retired(hold)) return 1;
    TextureMaterialInstance *instance = content_use_image_find(image);
    return instance && instance->queued;
}

int vk_texture_table_require_entry_locked(const VkTextureTableCut *cut, uint32_t cell) {
    if (!cut || cell >= cut->members->identity.count) return 0;
    const ImageTableRegistration *selected = image_table_registration_find(&texture_table_registrations,
        cut->members->identity.incarnation, cell, &cut->registrations);
    if (!selected) return 0;
    TexKey key;
    make_key(&selected->descriptor, &key);
    const Tex *own = nvn_hm_get(&by_key, &key);
    if (own && own->pub.image && !own->pub.gone && native_texture_mapping_matches(own, &selected->descriptor))
        return own->retiring != 0;
    uint8_t converted;
    if (own && own->material && own->material->ready && own->material->provider &&
        native_texture_mapping_matches(own, &selected->descriptor) &&
        cpu_sample_shape(&selected->descriptor, selected->has_view ? &selected->view : NULL, &converted)) return 0;
    const Tex *alias = nvn_hm_get(&by_addr, &key.addr);
    for (; alias; alias = alias->next_at)
        if (alias->pub.image && !alias->pub.gone && !alias->released &&
            alias->key.d.target == key.d.target && native_texture_mapping_matches(alias, &selected->descriptor) &&
            same_but_swizzle(&alias->key, &key)) return alias->retiring != 0;
    if (selected->finalized && selected->finalized <= cut->registrations.publication) return 0;
    if (!selected->descriptor.mem) return 0;
    VkTexImage metadata;
    if (!nvn_hm_get(&by_addr, &key.addr) && !shader_metadata_cold(&selected->descriptor, &metadata)) return 0;
    // Only readable, potentially viewable authored storage needs cold creation. It resolves through
    // its retained original descriptor even if a later pool now occupies the original guest key.
    TexSlot original = {.used = 1, .t = selected->descriptor};
    return slot_storage_readable(&original);
}

int vk_texture_table_sample_locked(const VkTextureTableCut *cut, uint32_t cell, uint16_t type,
                                    const VkExec *exec, int require_entry, VkTextureTableSample *out) {
    *out = (VkTextureTableSample){0};
    if (!cut || cell >= cut->members->identity.count) return VK_TEXTURE_TABLE_ABSENT;
    const ImageTableRegistration *selected = image_table_registration_find(&texture_table_registrations,
        cut->members->identity.incarnation, cell, &cut->registrations);
    if (!selected) return VK_TEXTURE_TABLE_ABSENT;
    TexSlot original = {.used = 1, .t = selected->descriptor, .v = selected->view, .has_view = selected->has_view};
    original.finalized = selected->finalized && selected->finalized <= cut->registrations.publication;
    out->registration = selected->handle.id;
    out->authored = (RcSourceRange){1, (uint64_t)(uintptr_t)original.t.mem, original.t.L.size};
    TexKey original_key;
    VkTexImage metadata;
    make_key(&original.t, &original_key);
    if (!nvn_hm_get(&by_addr, &original_key.addr) && !shader_metadata_cold(&original.t, &metadata))
        return VK_TEXTURE_TABLE_ABSENT;
    if (!original.finalized && selected->mapping && cpu_sample_shape(&original.t, original.has_view ? &original.v : NULL,
                                               &original.cpu_sample_astc_policy)) {
        original.cpu_sample_mapping = vk_texture_table_cut_current_locked(cut) ? mem_mapping_serial() : selected->mapping;
        if (!type) type = original.t.d.target == NVN_TEXTURE_TARGET_2D_ARRAY ? 0x103 : 0x003;
        if ((!original.cpu_sample_astc_policy || !vk_hdr_track) &&
            cpu_sample_feedback_slot_locked(&original, -1, type, exec)) {
            int ready = cpu_sample_prepare_slot_locked(&original, (int)cell, selected->handle.id, 0,
                                                       &out->sample, &out->cpu);
            if (ready != VK_TEXTURE_SAMPLE_FALLBACK) {
                out->ordinary = ready == VK_TEXTURE_SAMPLE_READY;
                if (out->ordinary) {
                    out->resolved = out->authored;
                    const RcRegistryReadObservation *origin = &out->cpu.version.origin;
                    RcRegistryReadSchedule schedule;
                    if (rc_registry_read_schedule(rc_registry_runtime(), origin, origin->scope,
                            vk_exec_resource_position(), &schedule) == RC_REGISTRY_OK) out->refresh_by = schedule.next_read;
                    else out->refresh_by = rc_registry_sealed_deadline(origin->sealed_through);
                }
                return ready;
            }
        }
    }

    // Compatibility selects a representation of this authored descriptor only. It may follow a
    // compatible GPU producer at the same storage, but never reselects the logical slot by number.
    if (!vk_texture_table_cut_current_locked(cut) && original.t.mem && original.t.L.size && selected->mapping &&
            !mem_mapping_range_unchanged((uintptr_t)original.t.mem, original.t.L.size, selected->mapping))
        return VK_TEXTURE_SAMPLE_UNAVAILABLE;
    int has_view, old_pool_context = pool_ctx, old_budget = create_budget, old_deferred = create_deferred;
    create_deferred = 0;
    create_budget = require_entry ? -1 : 0;
    pool_ctx = !require_entry;
    resolve_held = 0;
    in_lookup = 1;
    Tex *entry = slot_resolve(&original, &out->sample.view, &has_view);
    in_lookup = 0;
    pool_ctx = old_pool_context;
    create_budget = old_budget;
    int optional = create_deferred;
    create_deferred = old_deferred;
    out->sample.has_view = (uint8_t)has_view;
    if (tex_deferred) return VK_TEXTURE_SAMPLE_DEFERRED;
    if (optional) return VK_TEXTURE_SAMPLE_UNAVAILABLE;
    if (!entry) return require_entry ? VK_TEXTURE_SAMPLE_UNAVAILABLE : VK_TEXTURE_TABLE_ABSENT;
    int current = entry->released || source_binding_ready(entry);
    if (!entry->released && (!entry->uploaded || entry->checked != submit_epoch || !current)) {
        if (!current || !pool_deps_certificate(entry)) make_fresh_snap(entry);
        if (tex_deferred) return VK_TEXTURE_SAMPLE_DEFERRED;
        entry->checked = submit_epoch;
        entry->checked_authority = rc_registry_authority_epoch(rc_registry_runtime());
    }
    content_use(entry);
    out->sample.image = &entry->pub;
    out->resolved = (RcSourceRange){1, entry->pub.addr, entry->t.L.size};
    if (from_storage(entry) && !entry->released && !entry->pub.gpu_owned) {
        RcRegistryPosition position = vk_exec_resource_position();
        if (source_binding_ordered(entry) && source_binding_current(entry)) {
            RcRegistryPosition write = entry->source_read_permission.next_write;
            RcRegistryPosition seal = rc_registry_sealed_deadline(entry->source_read_permission.sealed_through);
            if (rc_registry_position_valid(write) && write.ordinal > 1) write.ordinal--;
            out->refresh_by = !rc_registry_position_valid(write) ||
                (rc_registry_position_valid(seal) && rc_registry_position_compare(seal, write) < 0) ? seal : write;
        } else if (!source_binding_compat_receipt(entry, &out->refresh_by) && position.ordinal < UINT64_MAX) {
            out->refresh_by = (RcRegistryPosition){position.scene, position.ordinal + 1};
        }
    }
    return VK_TEXTURE_SAMPLE_READY;
}
