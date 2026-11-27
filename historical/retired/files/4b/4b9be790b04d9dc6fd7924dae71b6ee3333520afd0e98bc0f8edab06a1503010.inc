uint64_t vk_mem_texture_dependency_snapshot_locked(const uint32_t *regions, uint32_t count, uint32_t epoch) {
    if (!epoch) return 0;
    uint64_t queries = 0;
    for (uint32_t first = 0; first < count && regions[first] < SNAP_REGIONS;) {
        uint32_t last = first;
        while (last + 1 < count && regions[last + 1] < SNAP_REGIONS && regions[last + 1] == regions[last] + 1) last++;
        queries += snap_regions(regions[first], regions[last], epoch);
        first = last + 1;
    }
    n_snap_calls += queries;
    return queries;
}

int vk_mem_texture_dependency_pages_locked(uint32_t region, uint32_t after, uint32_t epoch,
                                           void (*visit)(uint64_t, uint64_t, void *), void *user) {
    uint32_t version;
    if (!vk_mem_dependency_serial() || !vk_mem_dependency_region_locked(region, epoch, &version) || version < after)
        return 0;
    if (version == after) return 1;
    const uint64_t end = (uint64_t)(region + 1) << REG_SHIFT;
    uint64_t start = end;
    for (uint64_t page = (uint64_t)region << REG_SHIFT; page < end; page += UINT64_C(1) << GEN_PAGE_SHIFT) {
        const uint32_t *stamp = gen_slot(page, 0);
        if (stamp && *stamp > after) {
            if (start == end) start = page;
        } else if (start != end) {
            visit(start, page - start, user);
            start = end;
        }
    }
    if (start != end) visit(start, end - start, user);
    return 1;
}

