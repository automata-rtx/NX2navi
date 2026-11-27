static void compare_capture(const tex_t *authored) {
    VkNativeMapping expected = {0}, observed = {0};
    const int status = vk_native_mapping_capture(authored, &expected);
    assert(texture_mapping_capture(authored, &observed) == status);
    if (status) assert(texture_mapping_same_result(&expected, &observed));
}

static void cache_cases(void) {
    setup_virtual();
    memset(&texture_mapping_cache_stats, 0, sizeof texture_mapping_cache_stats);
    VkNativeMapping observed = {0};
    tex_t authored = entry.t;
    memset(&texture_mapping_observe, 0, sizeof texture_mapping_observe);
    assert(vk_texture_table_mapping_cache_begin());
    assert(!vk_texture_table_mapping_cache_begin());
    compare_capture(&authored);

    const unsigned first_queries = mapping_queries;
    const uint64_t first_lock_checks = topology_checks;
    authored.d.width++;
    authored.serial++;
    assert(texture_mapping_capture(&authored, &observed));
    assert(mapping_queries == first_queries && topology_checks == first_lock_checks + 1);
    assert(texture_mapping_cache_stats.hits == 1);

    tex_t mismatch = authored;
    mismatch.pool = &alias_pool;
    compare_capture(&mismatch);
    mismatch = authored;
    mismatch.L.size++;
    compare_capture(&mismatch);
    mismatch = authored;
    mismatch.off++;
    compare_capture(&mismatch);
    mismatch = authored;
    mismatch.serial = virtual_fixture_mapping.texture_serial_cut;
    compare_capture(&mismatch);
    assert(texture_mapping_cache_stats.hits == 1);

    // An exclusive update can change physical placement before publishing the topology version.
    // The explicitly modelled shared-lock check must observe the publication before returning.
    virtual_fixture_mapping.physical_pool = &alias_pool;
    remap_after_lock = 1;
    assert(texture_mapping_capture(&authored, &observed));
    assert(observed.physical_pool == &alias_pool && !remap_after_lock);
    assert(texture_mapping_cache_stats.hits == 1 && texture_mapping_cache_stats.invalidated == 1);
    ++virtual_fixture_mapping.interval.mapping;
    compare_capture(&authored);
    assert(texture_mapping_cache_stats.hits == 1);
    vk_texture_table_mapping_cache_end();
    assert(vk_texture_table_mapping_cache_begin());
    compare_capture(&authored);
    compare_capture(&authored);
    assert(texture_mapping_cache_stats.hits == 2);
    vk_texture_table_mapping_cache_end();
    compare_capture(&authored);
    assert(texture_mapping_cache_stats.hits == 2);
    teardown();
    puts("Qualified mapping cache matched original queries, including same-address pool/extent changes and intervening remap.");
}
