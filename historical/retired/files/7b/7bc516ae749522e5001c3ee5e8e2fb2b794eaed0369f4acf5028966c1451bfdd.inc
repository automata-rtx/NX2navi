static TextureTableView indirect_desired_view(uint32_t entry) {
    return (TextureTableView){PL.image[entry], PL.view[entry], named_table.holds[entry]};
}

static int indirect_seed_can_retry(IndirectSeedWait *wait, const TextureTableRefresh *plan,
                                   const SamplerSelection *selection, uint32_t kinds) {
    if (!wait->reason) return 1;
    if (wait->reason == INDIRECT_SEED_DEFAULTS)
        return named_table_default(2) && named_table_default(3) && Z.samp;
    if (wait->reason == INDIRECT_SEED_CAPACITY) {
        const NvnSamplerAuthored *samplers = selection->authored;
        if (wait->released != indirect_pool.released_roots ||
            wait->pool != vk_texture_table_cut_pool(plan->cut) || wait->kinds != kinds ||
            wait->sampler != samplers->incarnation || wait->revision != samplers->revision ||
            wait->policy != selection->policy.revision) return 1;
        if (wait->frame == plan->frame) return 0;
        if (wait->lineage != PL.unjournaled_images || wait->cursor > PL.logn ||
            PL.logn - wait->cursor > INDIRECT_REBASE_LIMIT || PL.logn - wait->cursor > POOL_LOG) return 1;
        // A physical replacement can reduce slot demand without reducing row count. Use only the
        // admitted families' journal, once per frame, and skip traffic that cannot affect the seed.
        for (uint64_t q = wait->cursor; q < PL.logn; ++q) {
            uint32_t entry = PL.log[q % POOL_LOG];
            uint32_t kind = entry / VK_POOL_TEX;
            if (kind >= 2 && kind <= 3 && (kinds & (1u << kind)) && PL.last[entry] == q + 1) return 1;
        }
        wait->cursor = PL.logn;
        wait->frame = plan->frame;
        return 0;
    }
    const uint32_t mask = 1u << wait->kind;
    if (!(kinds & mask)) return 1;
    // The named planner emits unresolved cells in ascending logical order. Read only the blocked
    // cell at today's cut, using the current overlay before any inherited installed value.
    uint32_t lo = 0, hi = plan->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (plan->cells[mid].id < wait->cell) lo = mid + 1;
        else hi = mid;
    }
    TextureTableView view = {0};
    if (lo < plan->count && plan->cells[lo].id == wait->cell) {
        if (plan->cells[lo].history_standins & mask) return 0;
        view = plan->cells[lo].views[wait->kind];
    } else if (!plan->full) {
        view = indirect_desired_view(wait->kind * VK_POOL_TEX + wait->cell);
    }
    if (!view.image) return 1;
    uint64_t submitted, completed;
    vk_upload_progress(&submitted, &completed);
    return view.view && vk_texture_table_view_indirect_ready(view.hold, view.image, submitted);
}

static void indirect_seed_wait_view(IndirectSeedWait *wait, uint32_t kind, uint32_t cell) {
    if (!wait) return;
    wait->reason = INDIRECT_SEED_VIEW;
    wait->kind = kind;
    wait->cell = cell;
}

static int indirect_seed_patch(IndirectSeedWait *wait, uint32_t root, uint32_t kind, uint32_t cell,
                               TextureTableView view, uint64_t submitted) {
    if (indirect_patch_visible(root, kind - 2, cell, view, submitted)) return 1;
    if (wait && view.image && (!view.view || !vk_texture_table_view_indirect_ready(view.hold, view.image, submitted)))
        indirect_seed_wait_view(wait, kind, cell);
    return 0;
}

static int indirect_history_complete(const IndirectRoot *root) {
    return root && root->image_lineage == PL.unjournaled_images && root->image_cursor <= PL.logn &&
        PL.logn - root->image_cursor <= POOL_LOG && PL.logn - root->image_cursor <= INDIRECT_REBASE_LIMIT;
}

// PL.last uses the same one-based positions as direct bank catch-up. Owner-only replacements are
// also journaled. A newer selected plan cell takes precedence over the installed desired projection.
static uint32_t indirect_rebase_entries(uint32_t current, uint32_t kinds, const uint64_t *overlay) {
    const IndirectRoot *previous = &indirect_pool.root[current - 1];
    uint32_t count = 0;
    indirect_pool.rebase_records += PL.logn - previous->image_cursor;
    for (uint64_t q = previous->image_cursor; q < PL.logn; ++q) {
        const uint32_t entry = PL.log[q % POOL_LOG];
        const uint32_t kind = entry / VK_POOL_TEX;
        if (kind < 2 || kind > 3 || !(kinds & (1u << kind)) || PL.last[entry] != q + 1) continue;
        const uint32_t id = entry % VK_POOL_TEX;
        if (overlay[id / 64] & (UINT64_C(1) << (id % 64))) continue;
        if (!indirect_view_matches(current, kind - 2, id, indirect_desired_view(entry)))
            indirect_pool.rebase_entries[count++] = entry;
    }
    return count;
}

