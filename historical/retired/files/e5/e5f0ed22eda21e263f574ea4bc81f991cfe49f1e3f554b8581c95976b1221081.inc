static uint32_t indirect_prepare(const TextureTableRefresh *plan, const SamplerSelection *selection) {
    const uint32_t image_kinds = plan->kinds & INDIRECT_IMAGE_KINDS;
    if (!plan->cut || !image_kinds || !selection->authored || plan->replay) return 0;
    const NvnSamplerAuthored *samplers = selection->authored;
    uint32_t current = indirect_pool.current;
    IndirectRoot *previous = current ? &indirect_pool.root[current - 1] : NULL;
    const int same_samplers = previous && previous->lease.pool_id == samplers->incarnation &&
        previous->lease.version == samplers->revision && previous->lease.policy == selection->policy.revision;
    const int history = indirect_history_complete(previous);
    const int installed = named_table.installed &&
        vk_texture_table_cut_pool(named_table.cut) == vk_texture_table_cut_pool(plan->cut);
    const int sparse_seed = !plan->full && !previous && !indirect_pool.sparse_seed_done && installed;
    const int full_seed = plan->full && !history;
    if (plan->full && !full_seed) {
        // The direct install already calculates the physical changes of a full plan. Consume its
        // exact journal on the next sparse operation instead of walking the same projection twice.
        indirect_pool.refused_full_plan++;
        return 0;
    }
    IndirectSeedWait *seed = sparse_seed || full_seed ? &indirect_pool.seed_wait[full_seed] : NULL;
    if (seed) {
        if (!indirect_seed_can_retry(seed, plan, selection, image_kinds)) {
            indirect_pool.seed_waiting++;
            return 0;
        }
        indirect_pool.seed_retries += seed->reason != 0;
        *seed = (IndirectSeedWait){.reason = INDIRECT_SEED_CAPACITY, .released = indirect_pool.released_roots,
            .cursor = PL.logn, .lineage = PL.unjournaled_images, .frame = plan->frame,
            .pool = vk_texture_table_cut_pool(plan->cut), .kinds = image_kinds,
            .sampler = samplers->incarnation, .revision = samplers->revision, .policy = selection->policy.revision};
    }
    if (!plan->full && !sparse_seed && (!history || !installed)) {
        if (previous) indirect_pool.refused_journal++;
        else indirect_pool.refused_no_seed++;
        return 0;
    }
    uint64_t overlay[(VK_POOL_TEX + 63) / 64];
    uint32_t rebase = 0;
    if (sparse_seed || (history && previous->image_cursor != PL.logn)) {
        memset(overlay, 0, sizeof overlay);
        for (uint32_t i = 0; i < plan->count; ++i) {
            const uint32_t id = plan->cells[i].id;
            overlay[id / 64] |= UINT64_C(1) << (id % 64);
        }
        if (!sparse_seed) rebase = indirect_rebase_entries(current, image_kinds, overlay);
    }
    if (same_samplers && history && previous->cut == plan->cut && previous->kinds == image_kinds &&
        previous->image_cursor == PL.logn && !plan->changed) return current;
    uint32_t root = indirect_root_clone(current);
    if (!root) { indirect_pool.refused_space++; return 0; }
    uint64_t submitted, completed;
    vk_upload_progress(&submitted, &completed);
    (void)completed;
    if (full_seed || sparse_seed) {
        indirect_clear_family(root, 0);
        indirect_clear_family(root, 1);
    } else {
        for (uint32_t gone = previous->kinds & ~image_kinds; gone; gone &= gone - 1)
            indirect_clear_family(root, (uint32_t)__builtin_ctz(gone) - 2);
    }
    if (sparse_seed) {
        // Bootstrap from the retained installed projection. After success, journal succession
        // replaces this dense walk until a genuine loss needs an authoritative full plan.
        for (uint32_t kinds = image_kinds; kinds; kinds &= kinds - 1) {
            uint32_t kind = (uint32_t)__builtin_ctz(kinds);
            for (uint32_t id = 0; id < VK_POOL_TEX; ++id) {
                uint32_t entry = kind * VK_POOL_TEX + id;
                if (!PL.image[entry] || (overlay[id / 64] & (UINT64_C(1) << (id % 64)))) continue;
                const TextureTableView view = indirect_desired_view(entry);
                if (!indirect_seed_patch(seed, root, kind, id, view, submitted)) goto unavailable;
                indirect_pool.seed_cells++;
            }
        }
    }
    for (uint32_t i = 0; i < rebase; ++i) {
        const uint32_t entry = indirect_pool.rebase_entries[i];
        if (!indirect_patch_visible(root, entry / VK_POOL_TEX - 2, entry % VK_POOL_TEX,
                                    indirect_desired_view(entry), submitted)) goto unavailable;
    }
    for (uint32_t i = 0; i < plan->count; ++i) {
        const TextureTableCell *cell = &plan->cells[i];
        if (cell->history_standins & image_kinds) {
            indirect_seed_wait_view(seed, (uint32_t)__builtin_ctz(cell->history_standins & image_kinds), cell->id);
            goto unavailable;
        }
        for (uint32_t kinds = image_kinds; kinds; kinds &= kinds - 1) {
            uint32_t kind = (uint32_t)__builtin_ctz(kinds);
            if (!indirect_seed_patch(seed, root, kind, cell->id, cell->views[kind], submitted)) goto unavailable;
        }
    }
    if (!same_samplers) {
        indirect_clear_family(root, 2);
        for (uint32_t id = 0; id < samplers->count && id < VK_POOL_SAMP; ++id) {
            VkSampler sampler = vk_sampler_publication_cell_locked(&samplers->cells[id], selection->policy);
            if (!sampler || sampler == Z.samp) continue;
            const IndirectSlotKey key = {.sampler = sampler};
            IndirectSlot *slot = indirect_slot_get(2, &key);
            if (!slot || !indirect_patch(root, 2, id, slot)) goto unavailable;
        }
    }
    if (!indirect_pool.defaults) {
        const IndirectSlotKey image = {.view = named_table_default(2)};
        const IndirectSlotKey array = {.view = named_table_default(3)};
        const IndirectSlotKey sampler = {.sampler = Z.samp};
        if (!image.view || !array.view || !sampler.sampler) {
            if (seed) seed->reason = INDIRECT_SEED_DEFAULTS;
            goto unavailable;
        }
        indirect_slot_write(0, 0, &image);
        indirect_slot_write(1, 0, &array);
        indirect_slot_write(2, 0, &sampler);
        indirect_pool.defaults = 1;
    }
    IndirectRoot *r = &indirect_pool.root[root - 1];
    r->cut = plan->cut;
    r->kinds = image_kinds;
    vk_texture_table_cut_retain_locked(r->cut);
    r->lease.pool_id = samplers->incarnation;
    r->lease.version = samplers->revision;
    r->lease.policy = selection->policy.revision;
    indirect_pool.seeds += sparse_seed || full_seed;
    indirect_pool.rebased += rebase != 0;
    indirect_pool.rebase_slots += rebase;
    return root;
unavailable:
    indirect_root_release(root);
    return 0;
}

