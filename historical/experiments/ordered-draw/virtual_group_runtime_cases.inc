static const char physical_pool, alias_pool;

static void setup_virtual(void) {
    setup();
    entry.t.pool = &window_pool;
    entry.t.pool_flags = VIRTUAL_FLAGS;
    entry.t.serial = 72;
    entry.t.off = 0x400;
    virtual_fixture_mapping = (VkNativeMapping){
        .interval = {{19, 32, 64}, 10, gpu_address}, .window = 91, .texture_serial_cut = 70,
        .virtual_offset = 0x400, .virtual_pool = &window_pool, .physical_pool = &physical_pool,
        .virtual_flags = VIRTUAL_FLAGS, .physical_flags = 128, .pool_memory = 14, .pool_offset = 20, .pool_size = 4000};
    owner.fact.placement = entry.native_placement = (VkNativePlacement){
        .original = virtual_fixture_mapping, .memory = 14, .offset = 52, .size = 256, .alignment = 8};
    for (uint32_t i = 1; i <= GROUP_ROWS; ++i) {
        registration(i)->descriptor = entry.t;
        registration(i)->descriptor.serial += i;
        install(i);
    }
    assert(named_address_groups->groups[named_address_groups->members[1].group].clean == GROUP_ROWS);
}

static void virtual_runtime_checks(void) {
    for (unsigned fault = 0; fault < 8; ++fault) {
        setup_virtual();
        entry.t.serial = 121;
        switch (fault) {
            case 1: ++virtual_fixture_mapping.interval.mapping; break;
            case 2: virtual_fixture_mapping.physical_pool = &alias_pool; break;
            case 3: ++topology_now; named_table.watch.group_topology = topology_now; break;
            case 4: ++entry.native_placement.offset; break;
            case 5: cut.current = 0; ++registration(GROUP_ROWS)->handle.id; break;
            case 6: ++registration(GROUP_ROWS)->descriptor.off; break;
            case 7: registration(GROUP_ROWS)->descriptor.serial = virtual_fixture_mapping.texture_serial_cut; break;
        }
        uint64_t expected[GROUP_ROWS + 1];
        uint32_t dirty = 0;
        for (uint32_t i = 1; i <= GROUP_ROWS; ++i) {
            uint64_t refresh = 0;
            const VkTableSelection selection = named_table_effective_selection(i);
            if (!vk_texture_table_selection_unchanged_locked(&cut, i, named_table.registrations[i], selection,
                    named_table.resolved[i], owner.image, &holds_by_row[i], NULL, &refresh, NULL)) dirty |= 1u << i;
            expected[i] = refresh ? refresh : selection.serial;
        }
        const uint64_t before = named_table_address_checks;
        const uint64_t avoided = named_address_group_work.avoided;
        texture_table_watch_address(gpu_address, &named_table.watch);
        uint32_t observed = 0;
        for (uint32_t node = fresh_deps_first(named_table.watch.ranges); node;
            node = fresh_deps_next(named_table.watch.ranges, node)) observed |= 1u << (fresh_deps_owner(named_table.watch.ranges, node) - 1);
        assert(observed == dirty);
        for (uint32_t i = 1; i <= GROUP_ROWS; ++i)
            if (!(dirty & (1u << i))) assert(named_table_effective_selection(i).serial == expected[i]);
        assert(named_table_address_checks - before == (fault ? GROUP_ROWS : 0));
        assert(named_address_group_work.avoided - avoided == (fault ? 0 : GROUP_ROWS));
        teardown();
    }
    setup_virtual();
    registration(1)->descriptor.pool = &alias_pool;
    install(1);
    assert(!named_address_groups->members[1].group);
    registration(1)->descriptor.pool = &window_pool;
    registration(1)->descriptor.serial = virtual_fixture_mapping.texture_serial_cut;
    install(1);
    assert(!named_address_groups->members[1].group);
    ++registration(1)->descriptor.serial;
    ++registration(1)->handle.id;
    install(1);
    assert(named_address_groups->members[1].group == named_address_groups->members[2].group);
    teardown();
    puts("Virtual address groups matched the original row proof across remap, pool/offset, cutoff and slot reuse.");
}
