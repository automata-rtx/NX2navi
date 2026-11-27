static Tex *named_marks_native(const TextureImagePublication *publication, uint32_t index, uint64_t address) {
    if (!publication->entry_capacity) return NULL;
    const TexturePublicationEntry *entry = &publication->entries[texture_publication_entry_at(publication, index)];
    if (!texture_publication_entry_live(entry) || !entry->image || !entry->native) return NULL;
    for (Tex *tex = nvn_hm_get(&by_addr, &address); tex; tex = tex->next_at)
        if (tex->pub.image == entry->image && vk_native_image_hold_matches(entry->native, entry->image)) return tex;
    return NULL;
}

void vk_texture_table_apply_indirect_mark_locked(const VkTextureTableCut *cut, uint32_t cell, VkImage image,
                                                 const VkTextureTableViewHold *hold) {
    const ImageTableRegistration *selected = texture_table_registration_at_locked(cut, cell, NULL);
    if (!selected) return;
    uint64_t address = (uintptr_t)selected->descriptor.mem;
    if (image && hold) {
        // The remapped mark names one exact typed view, so an unrelated typed fallback cannot hide its owner.
        for (Tex *tex = nvn_hm_get(&by_addr, &address); tex; tex = tex->next_at) {
            if (tex->pub.image != image || !vk_native_image_hold_matches(hold->native, image)) continue;
            uint64_t now = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
            if (tex->t.serial != selected->descriptor.serial) tex->named_marks_guard_frame = now;
            else {
                tex->samp_frame = now;
                if (tex->retiring && !tex->released && vk_texture_table_cut_current_locked(cut)) retire_cancel(tex);
            }
            marks_note_read(1);
            return;
        }
        return;
    }
    if (!vk_texture_table_cut_current_locked(cut) || !selected->mapping || selected->finalized ||
        !mem_mapping_range_unchanged(address, selected->descriptor.L.size, selected->mapping)) return;
    TexKey key;
    make_key(&selected->descriptor, &key);
    Tex *owned = nvn_hm_get(&by_key, &key);
    if (owned && !owned->released && owned->retiring && native_texture_mapping_matches(owned, &selected->descriptor))
        retire_cancel(owned);
    if (holds.n && nvn_hm_del(&holds, &key)) {
        ((ImageTableRegistration *)selected)->wanted = 1;
        n_disuse_back++;
        tex_gen_bump(key.addr);
    }
    marks_note_read(1);
}

void vk_texture_table_apply_marks_locked(const VkTextureTableCut *cut, const TextureImagePublication *publication,
                                         uint32_t kinds, const uint32_t *marks) {
    if (!cut || !publication || !kinds) return;
    const uint64_t now = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    const uint32_t count = cut->members->identity.count < VK_POOL_TEX ? cut->members->identity.count : VK_POOL_TEX;
    uint32_t marked = 0;
    for (uint32_t cell = 0; cell < count; cell++) {
        if (marks && !marks[cell]) continue;
        const ImageTableRegistration *selected = texture_table_registration_at_locked(cut, cell, NULL);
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
    const ImageTableRegistration *selected = texture_table_registration_at_locked(cut, cell, NULL);
    if (!selected || selected->finalized || selected->handle.id != registration || !held || !held->material)
        return 0;
    TexKey key;
    make_key(&selected->descriptor, &key);
    Tex *entry = nvn_hm_get(&by_key, &key);
    return entry && entry->t.serial == selected->descriptor.serial && !entry->released && !entry->superseded &&
        !entry->overwritten && !entry->retiring && !entry->up_retry && !entry->pub.gone &&
        entry->pub.image == image && !entry->pub.gpu_owned && from_storage(entry) &&
        entry->material && entry->material->ready && entry->material->resident.image == image &&
        entry->material->resident.instance == held->material->use.instance && source_binding_current(entry);
}

static void named_table_touch_native(Tex *entry) {
    if (!entry->released && (!entry->uploaded || entry->checked != submit_epoch)) {
        entry->checked = submit_epoch;
        entry->checked_authority = rc_registry_authority_epoch(rc_registry_runtime());
        int saved_pool = pool_ctx, saved_preparing = named_table_preparing;
        pool_ctx = named_table_preparing = 1;
        touch(entry);
        named_table_preparing = saved_preparing;
        pool_ctx = saved_pool;
    }
    entry->named_table_selected = 1;
}

static int named_table_same_native_choice(const VkTextureTableAddressBatch *batch, const tex_t *texture,
                                         int finalized) {
    const tex_t *prior = batch->descriptor;
    if (prior->mem != texture->mem || batch->finalized != finalized ||
        prior->has_layout != texture->has_layout || memcmp(prior->layout, texture->layout, sizeof prior->layout) ||
        memcmp(&prior->d, &texture->d, sizeof prior->d)) return 0;
    // The resident resolver's mapping probe always refuses non-virtual textures before reading
    // any pool state. Virtual descriptors additionally depend on the pool incarnation and extent.
    if (!((texture->pool_flags | prior->pool_flags) & NVN_MEMORY_POOL_FLAGS_VIRTUAL)) return 1;
    const VkNativeMapping *mapped = &batch->resident->native_placement.original;
    // A successful mapped winner proved the original window identity. Within that immutable
    // window all initialization serials newer than its creation cutoff select the same mapping.
    int same_serial_class = texture->serial == prior->serial || (mapped->interval.mapping &&
        prior->serial > mapped->texture_serial_cut && texture->serial > mapped->texture_serial_cut);
    return texture->pool_flags == prior->pool_flags && texture->pool == prior->pool &&
        texture->off == prior->off && same_serial_class && texture->L.size == prior->L.size &&
        batch->topology && vk_native_effect_topology_current(batch->topology);
}

static int named_table_group_selector_equal(const VkTableNativeGroupKey *key, const ImageTableRegistration *record) {
    const tex_t *t = &record->descriptor;
    if (key->authored.offset != (uintptr_t)t->mem || key->authored.size != t->L.size ||
        key->finalized != (record->finalized != 0) || key->has_layout != t->has_layout ||
        memcmp(key->layout, t->layout, sizeof key->layout) || memcmp(&key->descriptor, &t->d, sizeof t->d)) return 0;
    const VkNativeMapping *m = &key->placement.original;
    if (!(t->pool_flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL)) return !m->interval.mapping;
    // A live mapping covers every registered object in the same post-window serial class.
    return m->interval.mapping && t->pool == m->virtual_pool && t->pool_flags == m->virtual_flags &&
        t->off >= 0 && (uint64_t)t->off == m->virtual_offset && t->serial > m->texture_serial_cut;
}

static int named_table_group_mapping_equal(const VkNativeMapping *a, const VkNativeMapping *b) {
    return vk_native_mapping_equal(a, b) && a->texture_serial_cut == b->texture_serial_cut &&
        a->virtual_offset == b->virtual_offset && a->virtual_pool == b->virtual_pool &&
        a->physical_pool == b->physical_pool && a->virtual_flags == b->virtual_flags &&
        a->physical_flags == b->physical_flags && a->pool_memory == b->pool_memory &&
        a->pool_offset == b->pool_offset && a->pool_size == b->pool_size;
}

static int named_table_group_placement_equal(const VkNativePlacement *a, const VkNativePlacement *b) {
    return named_table_group_mapping_equal(&a->original, &b->original) && a->memory == b->memory &&
        a->offset == b->offset && a->size == b->size && a->alignment == b->alignment;
}

int vk_texture_table_native_group_key_locked(const VkTextureTableCut *cut, uint32_t cell, uint64_t registration,
        VkTableSelection selection, RcSourceRange authored, RcSourceRange resolved, VkImage image,
        const VkTextureTableViewHold *held, VkTableNativeGroupKey *key) {
    if (selection.kind != VK_TABLE_SELECTION_NATIVE || !selection.resident || !selection.serial ||
        !image || !held || !held->native || held->material || !held->key[1] ||
        authored.backing != RC_GUEST_COMPATIBILITY_BACKING || resolved.backing != authored.backing ||
        !rc_range_valid(authored) || !rc_range_valid(resolved) || authored.offset != resolved.offset ||
        !nvn_gpu_only(authored.offset) || !vk_texture_table_cut_current_locked(cut) ||
        !vk_native_image_hold_current(held->native, image, held->key[1])) return 0;
    int current;
    const ImageTableRegistration *record = texture_table_registration_at_locked(cut, cell, &current);
    if (!record || !current || record->handle.id != registration) return 0;
    *key = (VkTableNativeGroupKey){.authored = authored, .resolved = resolved, .resident = selection.resident,
        .owner = held->native, .image = image, .generation = held->key[1], .finalized = record->finalized != 0,
        .has_layout = record->descriptor.has_layout};
    memcpy(&key->descriptor, &record->descriptor.d, sizeof key->descriptor);
    memcpy(key->layout, record->descriptor.layout, sizeof key->layout);
    if (record->descriptor.pool_flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) {
        VkNativeMapping mapped;
        VkNativeImageFact fact;
        const uint64_t topology = vk_native_effect_topology();
        if (!topology || !vk_native_mapping_capture(&record->descriptor, &mapped) ||
            !vk_native_image_fact(held->native, &fact, NULL) || fact.generation != held->key[1] ||
            !fact.placement.memory || !fact.placement.size ||
            !named_table_group_mapping_equal(&mapped, &fact.placement.original) ||
            !vk_native_effect_topology_current(topology)) return 0;
        key->topology = topology;
        key->placement = fact.placement;
    }
    return named_table_group_selector_equal(key, record);
}

int vk_texture_table_native_group_key_equal(const VkTableNativeGroupKey *a, const VkTableNativeGroupKey *b) {
    return a->resident == b->resident && a->owner == b->owner && a->image == b->image &&
        a->generation == b->generation && !!a->topology == !!b->topology &&
        (!a->topology || named_table_group_placement_equal(&a->placement, &b->placement)) &&
        a->finalized == b->finalized && a->has_layout == b->has_layout &&
        rc_range_equal(a->authored, b->authored) && rc_range_equal(a->resolved, b->resolved) &&
        !memcmp(a->layout, b->layout, sizeof a->layout) && !memcmp(&a->descriptor, &b->descriptor, sizeof a->descriptor);
}

int vk_texture_table_native_group_prove_locked(const VkTextureTableCut *cut, uint32_t cell, uint64_t registration,
        const VkTableNativeGroupKey *key, uint64_t topology, uint64_t *serial) {
    if (!vk_texture_table_cut_current_locked(cut)) return 0;
    int current;
    const ImageTableRegistration *record = texture_table_registration_at_locked(cut, cell, &current);
    if (!record || !current || record->handle.id != registration || !named_table_group_selector_equal(key, record)) return 0;
    if (key->topology) {
        VkNativeMapping mapped;
        // The installation epoch can change for an unrelated mapping. Recheck the complete
        // original mapping identity against the live placement at the current observation.
        if (!vk_native_mapping_capture(&record->descriptor, &mapped) ||
            !named_table_group_mapping_equal(&mapped, &key->placement.original)) return 0;
    }
    const TexSlot slot = {.t = record->descriptor, .used = 1, .finalized = key->finalized};
    TexKey texkey;
    make_key(&slot.t, &texkey);
    Tex *exact;
    Tex *entry = slot_resident_choice(&slot, &texkey, 0, &exact, NULL);
    if (!entry || entry != key->resident || entry->pub.image != key->image || !entry->t.serial ||
        entry->released || entry->retiring || entry->overwritten || entry->superseded || entry->up_retry || entry->pub.gone ||
        (key->topology ? !named_table_group_placement_equal(&entry->native_placement, &key->placement) :
         entry->native_placement.original.interval.mapping != 0) || from_storage(entry) || entry->material ||
        content_use_image_find(entry->pub.image) ||
        !entry->uploaded || entry->wr_fence > vk_exec_recording_fence() ||
        !rc_range_equal(key->resolved, (RcSourceRange){RC_GUEST_COMPATIBILITY_BACKING, entry->pub.addr, entry->t.L.size}) ||
        !vk_exec_effects_read_allowed(key->resolved.offset, key->resolved.size) ||
        !vk_native_image_hold_current(key->owner, key->image, key->generation) ||
        !vk_native_effect_topology_current(topology)) return 0;
    // The first successful row would do this once for the resident in this texture epoch.
    named_table_touch_native(entry);
    *serial = entry->t.serial;
    return 1;
}

static int named_table_native_refused(unsigned *refusal, unsigned reason) {
    if (refusal) *refusal = reason;
    return 0;
}

static int named_table_refresh_native_serial(const Tex *entry, VkTableSelection selection, RcSourceRange resolved,
        int already_checked, uint64_t *refreshed_serial, unsigned *refusal) {
    if (entry->t.serial == selection.serial) return 1;
    // entry_of can reuse one active native allocation for a new guest object. The current winner
    // and the retained allocation generation have already been matched by the caller. The resident
    // tag is compared only against that live winner while the texture lock is held.
    if (!refreshed_serial || entry != selection.resident || !entry->t.serial)
        return named_table_native_refused(refusal, VK_TABLE_NATIVE_RESIDENT);
    if (entry->released || entry->superseded)
        return named_table_native_refused(refusal, VK_TABLE_NATIVE_STATE);
    if (!already_checked) {
        const uint64_t fence = vk_exec_recording_fence();
        if (!fence || entry->wr_fence > fence || vk_exec_turn_due())
            return named_table_native_refused(refusal, VK_TABLE_NATIVE_ORDER);
        if (!rc_range_valid(resolved))
            return named_table_native_refused(refusal, VK_TABLE_NATIVE_RANGE);
        if (!vk_exec_effects_read_allowed(resolved.offset, resolved.size))
            return named_table_native_refused(refusal, VK_TABLE_NATIVE_FEEDBACK);
    }
    *refreshed_serial = entry->t.serial;
    return 1;
}

static int named_table_shared_choice(const VkTextureTableAddressBatch *batch, const ImageTableRegistration *selected,
        VkTableSelection selection, RcSourceRange resolved, VkImage image, const VkTextureTableViewHold *held,
        int allow_batch_serial, uint64_t *refreshed_serial) {
    return batch && batch->descriptor && selection.kind == VK_TABLE_SELECTION_NATIVE && held && !held->material &&
        batch->owner == held->native && batch->image == image && batch->generation == held->key[1] &&
        rc_range_equal(resolved, (RcSourceRange){1, batch->resident->pub.addr, batch->resident->t.L.size}) &&
        named_table_same_native_choice(batch, &selected->descriptor, selected->finalized != 0) &&
        !vk_native_image_hold_retired(held->native) &&
        named_table_refresh_native_serial(batch->resident, selection, resolved,
            allow_batch_serial && batch->refresh_serial == batch->resident->t.serial, refreshed_serial, NULL);
}

#include "texture_address_history.h"
#include "texture_address_history.inc"

static int named_table_use_shared(VkTextureTableAddressBatch *batch, uint64_t *refreshed_serial) {
    // The table already holds the allocation. Preserve the ordinary native disuse marks.
    named_table_touch_native(batch->resident);
    ++batch->shared;
    if (route_cadence_on) {
        ++texture_table_address_census.shared_proofs;
        texture_table_address_census.shared_serials += refreshed_serial && *refreshed_serial;
    }
    if (refreshed_serial && *refreshed_serial) batch->refresh_serial = *refreshed_serial;
    return 1;
}

// Only filters address notifications. Authored changes, writes, mapping/protection changes,
// retry deadlines and journal overflow still dirty the projection independently.
static inline __attribute__((always_inline)) int named_table_selection_unchanged(const VkTextureTableCut *cut, uint32_t cell,
        uint64_t registration, VkTableSelection selection, RcSourceRange resolved,
        VkImage image, const VkTextureTableViewHold *held, VkTextureTableAddressBatch *batch,
        uint64_t *refreshed_serial, unsigned *refusal, int observe) {
    int selected_current;
    const ImageTableRegistration *selected = texture_table_registration_at_locked(cut, cell, &selected_current);
    if (!selected || !selected_current || selected->handle.id != registration || !selection.kind)
        return named_table_native_refused(refusal, VK_TABLE_NATIVE_REGISTRATION);
    // All rows in this visit observe the same resident chain and material index under the
    // texture lock. Check the member's installed image, source range and retained owner even
    // when an earlier member already proved the winning resident.
    if (named_table_shared_choice(batch, selected, selection, resolved, image, held, 1, refreshed_serial)) {
        if (observe && texture_address_history.timed) ++texture_address_history_stats.last_hits;
        return named_table_use_shared(batch, refreshed_serial);
    }
    TextureAddressHistoryAttempt history __attribute__((cleanup(texture_address_history_finish))) = {0};
    if (observe && selection.kind == VK_TABLE_SELECTION_NATIVE) {
        history = texture_address_history_search(selected, selection, resolved, image, held);
        if ((!history.serial || refreshed_serial) && texture_address_history_apply(&history, selected, batch)) {
            if (refreshed_serial) *refreshed_serial = history.serial;
            return named_table_use_shared(batch, refreshed_serial);
        }
    }
    TexSlot slot = {.t = selected->descriptor, .used = 1, .finalized = selected->finalized != 0};
    TexKey key;
    make_key(&slot.t, &key);
    const int cpu = tex_mirrored(&slot.t);
    if (selection.kind == VK_TABLE_SELECTION_NATIVE && (cpu || !nvn_gpu_only(key.addr)))
        return named_table_native_refused(refusal, VK_TABLE_NATIVE_BACKING);
    Tex *exact;
    int address_present;
    const uint64_t topology = batch && selection.kind == VK_TABLE_SELECTION_NATIVE &&
        (slot.t.pool_flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) ? vk_native_effect_topology() : 0;
    Tex *entry = slot_resident_choice(&slot, &key, cpu, &exact, &address_present);
    if (!address_present) {
        VkTexImage metadata;
        if (!shader_metadata_cold(&slot.t, &metadata))
            return named_table_native_refused(refusal, VK_TABLE_NATIVE_WINNER);
    }
    // slot_resolve can restore a released material before making its final choice. Leave that
    // operation, including any retry, on the original path.
    if (!entry && cpu && slot.finalized && exact && exact->released && exact->material && !exact->pub.image) return 0;
    if (!entry && exact && (cpu ? slot.finalized && stale_kept(exact) : !exact->superseded))
        entry = exact;
    if (selection.kind != VK_TABLE_SELECTION_NATIVE) {
        if (image || held || rc_range_valid(resolved)) return 0;
        if (selection.kind == VK_TABLE_SELECTION_FINALIZED_EMPTY) return cpu && slot.finalized && !entry;
        if (selection.kind == VK_TABLE_SELECTION_DISUSED) {
            if (entry) return entry->retiring != 0;
            return slot.t.mem && !(cpu && slot.finalized) && holds.n && nvn_hm_get(&holds, &key);
        }
        // slot_storage_readable records absence only after confirming the address has no alias
        // and its mapping and protection remained stable during the read.
        if (selection.kind != VK_TABLE_SELECTION_UNMAPPED || entry || slot.finalized || !slot.t.mem ||
            (holds.n && nvn_hm_get(&holds, &key))) return 0;
        return !slot_storage_readable(&slot) && slot.absent_mapping && slot.absent_protection;
    }
    if (!image || !held) return named_table_native_refused(refusal, VK_TABLE_NATIVE_VIEW);
    if (!entry || entry->pub.image != image) return named_table_native_refused(refusal, VK_TABLE_NATIVE_WINNER);
    if (!rc_range_equal(resolved, (RcSourceRange){1, entry->pub.addr, entry->t.L.size}))
        return named_table_native_refused(refusal, VK_TABLE_NATIVE_RANGE);
    if (entry->retiring || entry->overwritten || entry->up_retry || entry->pub.gone)
        return named_table_native_refused(refusal, VK_TABLE_NATIVE_STATE);
    if (held->material || from_storage(entry) || entry->material || content_use_image_find(image))
        return named_table_native_refused(refusal, VK_TABLE_NATIVE_BACKING);
    if (!vk_native_image_hold_current(held->native, image, held->key[1]))
        return named_table_native_refused(refusal, VK_TABLE_NATIVE_CUSTODY);
    if (!named_table_refresh_native_serial(entry, selection, resolved, 0, refreshed_serial, refusal)) return 0;
    if (observe) texture_address_history_result(&history, entry, refreshed_serial ? *refreshed_serial : 0, batch);
    // A native image needs no upload. Preserve the normal named lookup's disuse accounting.
    named_table_touch_native(entry);
    if (route_cadence_on && batch) ++texture_table_address_census.full_proofs;
    if (batch) *batch = (VkTextureTableAddressBatch){.descriptor = &selected->descriptor, .resident = entry,
        .owner = held->native, .image = image, .topology = topology,
        .refresh_serial = refreshed_serial ? *refreshed_serial : 0,
        .generation = held->key[1], .shared = batch->shared, .finalized = slot.finalized};
    return 1;
}

int vk_texture_table_selection_unchanged_locked(const VkTextureTableCut *cut, uint32_t cell,
        uint64_t registration, VkTableSelection selection, RcSourceRange resolved,
        VkImage image, const VkTextureTableViewHold *held, VkTextureTableAddressBatch *batch,
        uint64_t *refreshed_serial, unsigned *refusal) {
    return named_table_selection_unchanged(cut, cell, registration, selection, resolved, image, held, batch,
        refreshed_serial, refusal, 0);
}

int vk_texture_table_selection_history_locked(const VkTextureTableCut *cut, uint32_t cell,
        uint64_t registration, VkTableSelection selection, RcSourceRange resolved,
        VkImage image, const VkTextureTableViewHold *held, VkTextureTableAddressBatch *batch,
        uint64_t *refreshed_serial, unsigned *refusal) {
    if (!batch || texture_address_history.batch != batch)
        return vk_texture_table_selection_unchanged_locked(cut, cell, registration, selection, resolved, image, held,
            batch, refreshed_serial, refusal);
    return named_table_selection_unchanged(cut, cell, registration, selection, resolved, image, held, batch,
        refreshed_serial, refusal, 1);
}

#include "texture_table_ordinary_receipt.inc"

// Resolve exactly the descriptor in the authored cut with the same optional creation budget and
// disuse policy as the ordinary pool fill. An absent native image becomes the renderer's typed
// default for this cut, with retry or source-change invalidation carried by the caller.
int vk_texture_table_sample_locked(const VkTextureTableCut *cut, uint32_t cell, uint64_t creation_deadline, uint64_t refused_registration,
                                    VkTextureTableSample *out) {
    *out = (VkTextureTableSample){.outcome = VK_TEXTURE_TABLE_UNREGISTERED};
    if (!cut || cell >= cut->members->identity.count) return VK_TEXTURE_SAMPLE_READY;
    const int cut_current = vk_texture_table_cut_current_locked(cut);
    int selected_current;
    const ImageTableRegistration *selected = texture_table_registration_at_locked(cut, cell, &selected_current);
    if (!selected) return VK_TEXTURE_SAMPLE_READY;
    TexSlot original = {.used = 1, .t = selected->descriptor, .v = selected->view, .has_view = selected->has_view};
    original.finalized = selected->finalized != 0;
    if (cut_current) original.cwant = selected->wanted;
    out->registration = selected->handle.id;
    out->serial = original.t.serial;
    out->format = original.t.d.format;
    out->target = original.t.d.target;
    out->authored = (RcSourceRange){1, (uint64_t)(uintptr_t)original.t.mem, original.t.L.size};
    out->gpu = nvn_gpu_only(out->authored.offset);
    if (!selected_current) {
        // A superseded cell without an admitted view cannot recover its bytes from a live address.
        // The descriptor planner can still consume the exact lease captured before suspension.
        out->outcome = VK_TEXTURE_TABLE_HISTORY_UNAVAILABLE;
        RcRegistryPosition at = vk_exec_resource_position();
        if (at.ordinal < UINT64_MAX) out->refresh_by = (RcRegistryPosition){at.scene, at.ordinal + 1};
        return VK_TEXTURE_SAMPLE_READY;
    }
    const uint64_t ordinary_bytes = vk_texture_table_ordinary_receipt_mode() ? vk_mem_dependency_serial() : 0;
    // This is the cell's first material read at the original ordered operation. Registration carries
    // the descriptor's identity. The ordinary resolver checks live host storage or NVN virtual placement
    // at this read, including compatible retained images for finalized objects and true unmapped defaults.
    int has_view, unsupported = 0, saved_pool = pool_ctx;
    int saved_lookup = in_lookup, saved_held = resolve_held, saved_preparing = named_table_preparing;
    NamedTextureWork *saved_work = named_texture_work;
    NamedTextureWork work = {.deadline = creation_deadline, .pressure = RC_ADMISSION_OK,
        .same_refusal = refused_registration == selected->handle.id};
    named_texture_work = &work;
    pool_ctx = 1;
    resolve_held = 0;
    in_lookup = 1;
    named_table_preparing = 1;
    Tex *entry = slot_resolve(&original, &out->sample.view, &has_view, &unsupported);
    in_lookup = saved_lookup;
    if (entry && original.cwant == 0 && selected->wanted && vk_texture_table_cut_current_locked(cut))
        ((ImageTableRegistration *)selected)->wanted = 0;
    int ordered_ready = 0;
    uint64_t compatibility_epoch = 0;
    if (entry && !tex_deferred) {
        // As in the original pooled lookup, optional upload/restore must also run under pool_ctx.
        // A failed optional update can leave a valid older view for this exact lookup.
        int current = entry->released || source_binding_ready(entry);
        if (!entry->released && (!entry->uploaded || entry->checked != submit_epoch || !current)) {
            if (!current || !pool_deps_certificate(entry)) {
                compatibility_epoch = rc_registry_ordered_epoch(rc_registry_runtime());
                make_fresh_snap(entry);
            }
            if (!tex_deferred) {
                entry->checked = submit_epoch;
                entry->checked_authority = rc_registry_authority_epoch(rc_registry_runtime());
                touch(entry);
            }
        } else if (current && !entry->released && from_storage(entry) && !entry->pub.gpu_owned) {
            ordered_ready = source_binding_ordered(entry);
        }
    }
    out->cold = (uint8_t)work.cold;
    out->admission = work.pressure;
    int held = resolve_held;
    named_texture_work = saved_work;
    named_table_preparing = saved_preparing;
    resolve_held = saved_held;
    pool_ctx = saved_pool;
    if (unsupported) {
        out->sample.view = (view_t){0};
        out->outcome = VK_TEXTURE_TABLE_UNSUPPORTED;
        return VK_TEXTURE_SAMPLE_READY;
    }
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
        if (out->outcome == VK_TEXTURE_TABLE_DISUSED) out->selection.kind = VK_TABLE_SELECTION_DISUSED;
        else if (out->outcome == VK_TEXTURE_TABLE_UNMAPPED) {
            if (original.finalized && tex_mirrored(&original.t)) out->selection.kind = VK_TABLE_SELECTION_FINALIZED_EMPTY;
            else if (original.absent_mapping && original.absent_protection) out->selection.kind = VK_TABLE_SELECTION_UNMAPPED;
        }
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
    if (out->gpu && !tex_mirrored(&original.t) && !from_storage(entry) && !entry->up_retry &&
        !entry->overwritten && !entry->material && entry->t.serial && !content_use_image_find(entry->pub.image))
        out->selection = (VkTableSelection){.serial = entry->t.serial, .resident = entry, .kind = VK_TABLE_SELECTION_NATIVE};
    if (from_storage(entry) && !entry->released && !entry->pub.gpu_owned) {
        RcRegistryPosition position = vk_exec_resource_position();
        int scheduled = 0;
        // The successful ordered check above used this same entry and position. No upload
        // or texture-lock release intervened. A concurrent authority change requires a new check.
        if (source_binding_ordered(entry) &&
            ((ordered_ready && source_binding_proof_stable(&entry->binding_proof)) || source_binding_current(entry))) {
            out->ordinary = entry->material && entry->material->ready && entry->material->provider &&
                entry->material->resident.image == entry->pub.image && entry->material_version.id;
            scheduled = source_table_schedule(entry, 1, position, &out->refresh_by);
            if (!scheduled)
                out->refresh_by = rc_registry_sealed_deadline(entry->source_read_permission.sealed_through);
            else if (out->ordinary && !out->gpu && !original.finalized && !entry->material_writable &&
                     !entry->content_revision && entry->uploaded && !entry->up_retry && !entry->retiring &&
                     !entry->overwritten && !entry->superseded && entry->t.serial == original.t.serial &&
                     rc_range_equal(out->authored, out->resolved)) {
                out->reusable = 1;
                if (ordinary_bytes && ordinary_bytes == vk_mem_dependency_serial() &&
                    !selected->wanted && entry->t.mem == original.t.mem &&
                    rc_input_exact(&entry->material->input) &&
                    rc_input_equal(&entry->material_version.input, &entry->material->input))
                    out->selection = (VkTableSelection){.resident = entry, .serial = entry->material_version.id,
                        .source_bytes = ordinary_bytes, .kind = VK_TABLE_SELECTION_ORDINARY};
            }
        } else if (source_binding_compat_receipt(entry, &out->refresh_by)) {
            // Failed schedule renewal retains the compatibility result's own finite deadline.
            scheduled = source_table_schedule(entry, 0, position, &out->refresh_by);
        } else if (compatibility_epoch && entry->source_blocked && entry->last_ch == 0 &&
            !out->gpu && !original.finalized && !entry->content_revision && !entry->material_writable &&
            !entry->up_retry && !entry->retiring && !entry->overwritten && !entry->superseded &&
            entry->t.serial == original.t.serial && rc_range_equal(out->authored, out->resolved) &&
            !rc_registry_position_compare(position, entry->compatibility_position) &&
            !vk_exec_turn_due() &&
            vk_exec_effects_read_allowed(out->resolved.offset, out->resolved.size) &&
            rc_registry_compatibility_window(rc_registry_runtime(), entry->source_handle, out->resolved,
                                             position, compatibility_epoch, &out->refresh_by)) {
            // An earlier producer may still prevent a CPU authority proof. The already
            // prepared compatibility image can keep serving this scene until another producer,
            // or until a source/mapping/byte notification reaches the desired table.
            if (!out->refresh_by.scene || out->refresh_by.scene > position.scene) {
                if (position.scene == UINT64_MAX) {
                    if (position.ordinal < UINT64_MAX)
                        out->refresh_by = (RcRegistryPosition){position.scene, position.ordinal + 1};
                } else {
                    out->refresh_by = (RcRegistryPosition){position.scene + 1, 1};
                }
            }
            scheduled = 1;
            out->compatibility_window = 1;
        } else if (position.ordinal < UINT64_MAX) {
            out->refresh_by = (RcRegistryPosition){position.scene, position.ordinal + 1};
            out->operation_only = 1;
        }
        // A failed scheduling query leaves only the finite binding permission. Keep its
        // conservative refresh in this scene even if the global seal is in a later one.
        if (!scheduled && out->refresh_by.scene) out->refresh_by.scene = position.scene;
    }
    return VK_TEXTURE_SAMPLE_READY;
}
