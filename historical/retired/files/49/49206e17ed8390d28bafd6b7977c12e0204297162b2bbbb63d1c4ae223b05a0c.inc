static TextureTableView indirect_desired_view(uint32_t entry) {
    return (TextureTableView){PL.image[entry], PL.view[entry], named_table.holds[entry]};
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

