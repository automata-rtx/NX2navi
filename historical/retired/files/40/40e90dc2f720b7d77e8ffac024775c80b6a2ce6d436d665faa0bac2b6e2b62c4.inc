static Tex *named_marks_native(const TextureImagePublication *publication, uint32_t index, uint64_t address) {
    if (!publication->entry_capacity) return NULL;
    const TexturePublicationEntry *entry = &publication->entries[texture_publication_entry_at(publication, index)];
    if (!texture_publication_entry_live(entry) || !entry->image || !entry->native) return NULL;
    for (Tex *tex = nvn_hm_get(&by_addr, &address); tex; tex = tex->next_at)
        if (tex->pub.image == entry->image && vk_native_image_hold_matches(entry->native, entry->image)) return tex;
    return NULL;
}

void vk_texture_table_apply_marks_locked(const VkTextureTableCut *cut, const TextureImagePublication *publication,
                                         uint32_t kinds, const uint32_t *marks) {
    if (!cut || !publication || !kinds) return;
    const uint64_t now = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    const uint32_t count = cut->members->identity.count < VK_POOL_TEX ? cut->members->identity.count : VK_POOL_TEX;
    uint32_t marked = 0;
    for (uint32_t cell = 0; cell < count; cell++) {
        if (marks && !marks[cell]) continue;
        const ImageTableRegistration *selected = image_table_registration_find(&texture_table_registrations,
            cut->members->identity.incarnation, cell, &cut->registrations);
        if (!selected) continue;
        Tex *sources[VK_POOL_KINDS];
        uint32_t n = 0, missing = 0;
        for (uint32_t pending = kinds; pending; pending &= pending - 1) {
            uint32_t kind = (uint32_t)__builtin_ctz(pending);
            Tex *tex = named_marks_native(publication, kind * VK_POOL_TEX + cell, (uintptr_t)selected->descriptor.mem);
            if (!tex) { missing++; continue; }
            uint32_t i = 0;
            while (i < n && sources[i] != tex) i++;
            if (i == n) sources[n++] = tex;
        }
        if (!marks || n > 1 || (n == 1 && missing)) {
            // The index alone did not identify a view among different physical owners, or this exact set
            // could not admit private mark storage. Protect those owners without crediting a sample.
            for (uint32_t i = 0; i < n; ++i) sources[i]->named_marks_guard_frame = now;
            continue;
        }
        marked++;
        if (n == 1) {
            Tex *tex = sources[0];
            // A compatibility alias can preserve this physical image while its current logical descriptor
            // changes. Its old marked image is still safe to protect, but cannot credit that newer source.
            if (tex->t.serial != selected->descriptor.serial) tex->named_marks_guard_frame = now;
            else {
                tex->samp_frame = now;
                if (tex->retiring && !tex->released && vk_texture_table_cut_current_locked(cut)) retire_cancel(tex);
            }
            continue;
        }
        // A stand-in mark revives only the captured original registration, never a newly reused global
        // cell or storage remapped since the original descriptor's registration.
        if (!vk_texture_table_cut_current_locked(cut) || !selected->mapping ||
            !mem_mapping_range_unchanged((uintptr_t)selected->descriptor.mem, selected->descriptor.L.size,
                                         selected->mapping) ||
            selected->finalized) continue;
        TexKey key;
        make_key(&selected->descriptor, &key);
        Tex *owned = nvn_hm_get(&by_key, &key);
        if (owned && !owned->released && owned->retiring && native_texture_mapping_matches(owned, &selected->descriptor))
            retire_cancel(owned);
        if (holds.n && nvn_hm_del(&holds, &key)) {
            ImageTableRegistration *record = (ImageTableRegistration *)selected;
            record->wanted = 1;
            n_disuse_back++;
            tex_gen_bump(key.addr);
        }
    }
    if (marks && marked) marks_note_read(marked);
}

// A prefix may keep an already selected immutable CPU material. Certify the exact cell and
// its selected material at the original operation before any later registration can intervene.
int vk_texture_table_prefix_view_locked(const VkTextureTableCut *cut, uint32_t cell, uint64_t registration,
        VkImage image, const VkTextureTableViewHold *held) {
    const ImageTableRegistration *selected = image_table_registration_find(&texture_table_registrations,
        cut->members->identity.incarnation, cell, &cut->registrations);
    if (!selected || selected->finalized || selected->handle.id != registration || !held || !held->material) {
        rt_log("probe-vkexec: prefix eligibility cell=%u selected=%u older=%u matches=%u held=%u material=%u",
            cell, selected != NULL, selected && selected->finalized, selected && selected->handle.id == registration,
            held != NULL, held && held->material);
        return 0;
    }
    TexKey key;
    make_key(&selected->descriptor, &key);
    Tex *entry = nvn_hm_get(&by_key, &key);
    const typeof(ordinary_path) before = ordinary_path;
    const int exact = entry && entry->t.serial == selected->descriptor.serial && !entry->released && !entry->superseded &&
        !entry->overwritten && !entry->retiring && !entry->up_retry && !entry->pub.gone &&
        entry->pub.image == image && !entry->pub.gpu_owned && from_storage(entry) &&
        entry->material && entry->material->ready && entry->material->resident.image == image &&
        entry->material->resident.instance == held->material->use.instance;

    const int current = exact && source_binding_current(entry);
    rt_log("probe-vkexec: prefix eligibility cell=%u exact=%u current=%u entry=%u serial=%u same_material=%u "
           "unordered=%llu stamp=%llu feedback=%llu mapping=%llu protection=%llu registry=%llu "
           "scope=%llu unchecked=%llu race=%llu",
        cell, exact, current, entry != NULL, entry && entry->t.serial == selected->descriptor.serial,
        entry && entry->material && entry->material->resident.instance == held->material->use.instance,
        (unsigned long long)(ordinary_path.unordered - before.unordered),
        (unsigned long long)(ordinary_path.stamp - before.stamp),
        (unsigned long long)(ordinary_path.feedback - before.feedback),
        (unsigned long long)(ordinary_path.mapping - before.mapping),
        (unsigned long long)(ordinary_path.protection - before.protection),
        (unsigned long long)(ordinary_path.registry - before.registry),
        (unsigned long long)(ordinary_path.scope - before.scope),
        (unsigned long long)(ordinary_path.unchecked - before.unchecked),
        (unsigned long long)(ordinary_path.race - before.race));
    return current;
}

// Resolve exactly the descriptor in the authored cut with the same optional creation budget and
// disuse policy as the ordinary pool fill. An absent native image becomes the renderer's typed
// default for this cut, with retry or source-change invalidation carried by the caller.
int vk_texture_table_sample_locked(const VkTextureTableCut *cut, uint32_t cell, uint64_t creation_deadline, uint64_t refused_registration,
                                    VkTextureTableSample *out) {
    *out = (VkTextureTableSample){.outcome = VK_TEXTURE_TABLE_UNREGISTERED};
    if (!cut || cell >= cut->members->identity.count) return VK_TEXTURE_SAMPLE_READY;
    const ImageTableRegistration *selected = image_table_registration_find(&texture_table_registrations,
        cut->members->identity.incarnation, cell, &cut->registrations);
    if (!selected) return VK_TEXTURE_SAMPLE_READY;
    TexSlot original = {.used = 1, .t = selected->descriptor, .v = selected->view, .has_view = selected->has_view};
    original.finalized = selected->finalized != 0;
    if (vk_texture_table_cut_current_locked(cut)) original.cwant = selected->wanted;
    out->registration = selected->handle.id;
    out->serial = original.t.serial;
    out->format = original.t.d.format;
    out->target = original.t.d.target;
    out->authored = (RcSourceRange){1, (uint64_t)(uintptr_t)original.t.mem, original.t.L.size};
    out->gpu = nvn_gpu_only(out->authored.offset);
    if (!vk_texture_table_cut_current_locked(cut) &&
        image_table_registration_find(&texture_table_registrations, cut->members->identity.incarnation,
                                      cell, NULL) != selected) {
        // A superseded cell without an admitted view cannot recover its bytes from a live address.
        // The descriptor planner can still consume the exact lease captured before suspension.
        out->outcome = VK_TEXTURE_TABLE_HISTORY_UNAVAILABLE;
        RcRegistryPosition at = vk_exec_resource_position();
        if (at.ordinal < UINT64_MAX) out->refresh_by = (RcRegistryPosition){at.scene, at.ordinal + 1};
        return VK_TEXTURE_SAMPLE_READY;
    }
    TexKey key;
    VkTexImage metadata;
    make_key(&original.t, &key);
    if (!nvn_hm_get(&by_addr, &key.addr) && !shader_metadata_cold(&original.t, &metadata)) {
        out->outcome = VK_TEXTURE_TABLE_UNSUPPORTED;
        return VK_TEXTURE_SAMPLE_READY;
    }
    // This is the cell's first material read at the original ordered operation. Registration carries
    // the descriptor's identity. The ordinary resolver checks live host storage or NVN virtual placement
    // at this read, including compatible retained images for finalized objects and true unmapped defaults.
    int has_view, saved_pool = pool_ctx;
    int saved_lookup = in_lookup, saved_held = resolve_held, saved_preparing = named_table_preparing;
    NamedTextureWork *saved_work = named_texture_work;
    NamedTextureWork work = {.deadline = creation_deadline, .pressure = RC_ADMISSION_OK,
        .same_refusal = refused_registration == selected->handle.id};
    named_texture_work = &work;
    pool_ctx = 1;
    resolve_held = 0;
    in_lookup = 1;
    named_table_preparing = 1;
    Tex *entry = slot_resolve(&original, &out->sample.view, &has_view);
    in_lookup = saved_lookup;
    if (entry && original.cwant == 0 && selected->wanted && vk_texture_table_cut_current_locked(cut))
        ((ImageTableRegistration *)selected)->wanted = 0;
    if (entry && !tex_deferred) {
        // As in the original pooled lookup, optional upload/restore must also run under pool_ctx.
        // A failed optional update can leave a valid older view for this exact lookup.
        int current = entry->released || source_binding_ready(entry);
        if (!entry->released && (!entry->uploaded || entry->checked != submit_epoch || !current)) {
            if (!current || !pool_deps_certificate(entry)) make_fresh_snap(entry);
            if (!tex_deferred) {
                entry->checked = submit_epoch;
                entry->checked_authority = rc_registry_authority_epoch(rc_registry_runtime());
                touch(entry);
            }
        }
    }
    out->cold = (uint8_t)work.cold;
    out->admission = work.pressure;
    int held = resolve_held;
    named_texture_work = saved_work;
    named_table_preparing = saved_preparing;
    resolve_held = saved_held;
    pool_ctx = saved_pool;
    out->sample.has_view = (uint8_t)has_view;
    if (tex_deferred) {
        out->outcome = VK_TEXTURE_TABLE_WAIT_TURN;
        return VK_TEXTURE_SAMPLE_DEFERRED;
    }
    if (!entry) {
        out->outcome = work.pressure != RC_ADMISSION_OK || work.held_capacity ? VK_TEXTURE_TABLE_CAPACITY :
            work.yielded ? VK_TEXTURE_TABLE_BUDGET : held ? VK_TEXTURE_TABLE_DISUSED :
            !original.t.mem || original.absent_mapping || original.finalized ? VK_TEXTURE_TABLE_UNMAPPED :
            VK_TEXTURE_TABLE_NATIVE_MISSING;
        return VK_TEXTURE_SAMPLE_READY;
    }

    if (!entry->pub.image || entry->pub.gone) {
        out->outcome = entry->up_retry ? VK_TEXTURE_TABLE_UPLOAD_RETRY : VK_TEXTURE_TABLE_NATIVE_MISSING;
        return VK_TEXTURE_SAMPLE_READY;
    }

    entry->named_table_selected = 1;
    out->sample.image = &entry->pub;
    out->chosen_mapping = out->gpu ? entry->native_placement.original.interval.mapping : entry->source_stamp.mapping;
    out->outcome = entry->up_retry ? VK_TEXTURE_TABLE_UPLOAD_RETRY : VK_TEXTURE_TABLE_MATERIAL;
    out->resolved = (RcSourceRange){1, entry->pub.addr, entry->t.L.size};
    if (from_storage(entry) && !entry->released && !entry->pub.gpu_owned) {
        RcRegistryPosition position = vk_exec_resource_position();
        if (source_binding_ordered(entry) && source_binding_current(entry)) {
            out->ordinary = entry->material && entry->material->ready && entry->material->provider &&
                entry->material->resident.image == entry->pub.image && entry->material_version.id;
            if (!source_table_schedule(entry, 1, position, &out->refresh_by))
                out->refresh_by = rc_registry_sealed_deadline(entry->source_read_permission.sealed_through);
        } else if (source_binding_compat_receipt(entry, &out->refresh_by)) {
            // Failed schedule renewal retains the compatibility result's own finite deadline.
            source_table_schedule(entry, 0, position, &out->refresh_by);
        } else if (position.ordinal < UINT64_MAX) {
            out->refresh_by = (RcRegistryPosition){position.scene, position.ordinal + 1};
        }
    }
    return VK_TEXTURE_SAMPLE_READY;
}
