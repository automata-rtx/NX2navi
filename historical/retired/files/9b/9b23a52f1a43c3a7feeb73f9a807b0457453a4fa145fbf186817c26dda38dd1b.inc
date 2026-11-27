static void texture_table_epoch_range(uint64_t address, uint64_t size, void *opaque) {
    TextureTableEpoch *epoch = opaque;
    fresh_deps_mark_range(epoch->watch->ranges, address, size);
    table_epoch_stats.page_ranges++;
    table_epoch_stats.bytes += size;
}

static void texture_table_epoch_observe(TextureTableEpoch *epoch, uint32_t region) {
    uint32_t previous, version;
    const int certified = fresh_deps_region_snapshot(epoch->watch->ranges, region, &previous);
    if (certified < 0) return;
    const int tracked = vk_mem_dependency_region_locked(region, epoch->epoch, &version);
    if (certified && tracked && previous == version && vk_mem_dependency_serial()) {
        table_epoch_stats.clean_regions++;
        return;
    }
    if (certified && tracked &&
        vk_mem_texture_dependency_pages_locked(region, previous, epoch->epoch, texture_table_epoch_range, epoch)) {
        fresh_deps_accept_snapshot(epoch->watch->ranges, region, version);
        table_epoch_stats.exact_regions++;
    } else {
        table_epoch_stats.broad_nodes += fresh_deps_observe(epoch->watch->ranges, region, version,
                                                           tracked && vk_mem_dependency_serial());
        table_epoch_stats.broad_regions++;
    }
}

static void texture_table_epoch_event(uint32_t first, uint32_t last, void *opaque) {
    TextureTableEpoch *epoch = opaque;
    if (first > last || last >= TABLE_CPU_REGIONS) {
        fresh_deps_mark_all(epoch->watch->ranges);
        return;
    }
    for (uint32_t region = first; region <= last; ++region) texture_table_epoch_observe(epoch, region);
}

