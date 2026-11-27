static uint32_t indirect_prepare(const TextureTableRefresh *plan, const SamplerSelection *selection) {
    const uint32_t image_kinds = plan->kinds & INDIRECT_IMAGE_KINDS;
    if (!plan->cut || !image_kinds || !selection->authored || plan->replay) return 0;
    const NvnSamplerAuthored *samplers = selection->authored;
    uint32_t current = indirect_pool.current;
    IndirectRoot *previous = current ? &indirect_pool.root[current - 1] : NULL;
    const int same_samplers = previous && previous->lease.pool_id == samplers->incarnation &&
        previous->lease.version == samplers->revision && previous->lease.policy == selection->policy.revision;
    const int same_projection = previous && previous->projection == named_table.projection_epoch &&
        previous->cut == named_table.cut && previous->kinds == image_kinds;
    if (same_samplers && same_projection && !plan->changed) return current;
    const int seed = !same_projection && !plan->full;
    if (seed && (!named_table.installed ||
        vk_texture_table_cut_pool(named_table.cut) != vk_texture_table_cut_pool(plan->cut) ||
        indirect_pool.seed_frame == plan->frame + 1)) {
        indirect_pool.refused_no_seed++;
        return 0;
    }
    uint32_t root = indirect_root_clone(current);
    if (!root) { indirect_pool.refused_space++; return 0; }
    uint64_t submitted, completed;
    vk_upload_progress(&submitted, &completed);
    (void)completed;
    if (plan->full || seed) {
        indirect_clear_family(root, 0);
        indirect_clear_family(root, 1);
    }
    if (seed) {
        // The sparse plan inherits these exact retained views. Seed unchanged cells from that
        // projection and let the sparse plan supply revised entries at the current operation.
        indirect_pool.seed_frame = plan->frame + 1;
        uint64_t changed[(VK_POOL_TEX + 63) / 64] = {0};
        for (uint32_t i = 0; i < plan->count; ++i)
            changed[plan->cells[i].id / 64] |= UINT64_C(1) << (plan->cells[i].id % 64);
        for (uint32_t kinds = image_kinds; kinds; kinds &= kinds - 1) {
            uint32_t kind = (uint32_t)__builtin_ctz(kinds);
            for (uint32_t id = 0; id < VK_POOL_TEX; ++id) {
                uint32_t entry = kind * VK_POOL_TEX + id;
                if (!PL.image[entry] || (changed[id / 64] & (UINT64_C(1) << (id % 64)))) continue;
                const TextureTableView view = {PL.image[entry], PL.view[entry], named_table.holds[entry]};
                if (!indirect_patch_visible(root, kind - 2, id, view, submitted)) goto unavailable;
                indirect_pool.seed_cells++;
            }
        }
        indirect_pool.seeds++;
    }
    for (uint32_t i = 0; i < plan->count; ++i) {
        const TextureTableCell *cell = &plan->cells[i];
        if (cell->history_standins & image_kinds) goto unavailable;
        for (uint32_t kinds = image_kinds; kinds; kinds &= kinds - 1) {
            uint32_t kind = (uint32_t)__builtin_ctz(kinds);
            if (!indirect_patch_visible(root, kind - 2, cell->id, cell->views[kind], submitted)) goto unavailable;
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
        if (!image.view || !array.view || !sampler.sampler) goto unavailable;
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
    return root;
unavailable:
    indirect_root_release(root);
    return 0;
}

