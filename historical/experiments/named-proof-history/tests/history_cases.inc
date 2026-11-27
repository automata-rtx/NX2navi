enum { HISTORY_TEST_PROVIDERS = 4, HISTORY_TEST_ROWS = 11 };
typedef struct {
    uint64_t serial, image, checked, touched;
    unsigned ready, refusal;
} HistoryTestRow;

static void history_trace(unsigned mode, unsigned mutation, HistoryTestRow result[HISTORY_TEST_ROWS]) {
    static const unsigned order[HISTORY_TEST_ROWS] = {0, 1, 0, 2, 1, 0, 3, 2, 0, 3, 1};
    setup();
    Tex resident[HISTORY_TEST_PROVIDERS];
    VkNativeImageHold native[HISTORY_TEST_PROVIDERS];
    VkTextureTableViewHold held[HISTORY_TEST_PROVIDERS];
    for (unsigned i = 0; i < HISTORY_TEST_PROVIDERS; ++i) {
        resident[i] = entry;
        resident[i].uploaded = 0;
        resident[i].checked = 0;
        resident[i].t.d.width += i;
        resident[i].pub.image += i + 20;
        resident[i].t.serial += 1;
        make_key(&resident[i].t, &resident[i].key);
        *registration(i + 1) = (ImageTableRegistration){.descriptor = resident[i].t, .handle = {200 + i}};
        native[i] = (VkNativeImageHold){.image = resident[i].pub.image};
        publish_native(&native[i], 71 + i);
        held[i] = (VkTextureTableViewHold){.native = &native[i], .key = {0, 71 + i}};
    }
    memset(&texture_address_history_stats, 0, sizeof texture_address_history_stats);
    texture_address_history_stats.visits = 16;
    authority = 41;
    source_serial = 40;
    VkTextureTableAddressBatch batch = {0};
    if (mode) assert(vk_texture_table_address_history_begin(&batch, mode == 2));
    for (unsigned i = 0; i < HISTORY_TEST_ROWS; ++i) {
        if (i == 2) {
            switch (mutation) {
            case 1: ++authority; active_content = native[0].image; break;
            case 2: ++source_serial; ++resident[0].t.serial; break;
            case 3: ++topology_now; break;
            case 4: native[0].retired = 1; break;
            case 5: refuse_effect = 1; break;
            case 6: resident[0].released = 1; break;
            }
        }
        const unsigned j = order[i];
        exact_entry = address_head = &resident[j];
        const VkTableSelection installed = {2, &resident[j], VK_TABLE_SELECTION_NATIVE};
        uint64_t serial = 0;
        unsigned refusal = VK_TABLE_NATIVE_ACCEPTED;
        const int ready = (mode ? vk_texture_table_selection_history_locked : vk_texture_table_selection_unchanged_locked)(
            &cut, j + 1, registration(j + 1)->handle.id, installed, (RcSourceRange){1, gpu_address, 64},
            native[j].image, &held[j], &batch, &serial, &refusal);
        result[i] = (HistoryTestRow){serial, batch.image, resident[j].checked, resident[j].use_frame, ready != 0, refusal};
    }
    if (mode) vk_texture_table_address_history_end(&batch);
    if (mode == 1 && mutation == 0) {
        assert(texture_address_history_stats.agrees >= 5 && !texture_address_history_stats.differs);
        assert(!texture_address_history_stats.used);
    }
    if (mode == 2 && mutation == 0) assert(texture_address_history_stats.used >= 5);
    if (mode && mutation >= 1 && mutation <= 3)
        assert(texture_address_history_stats.invalidated && !texture_address_history_stats.used);
    if (mode && mutation == 5) assert(!texture_address_history_stats.used);
    for (unsigned i = 0; i < HISTORY_TEST_PROVIDERS; ++i) clear_native(native[i].image);
    active_content = 0;
    refuse_effect = 0;
    teardown();
}

static void history_cases(void) {
    for (unsigned mutation = 0; mutation <= 6; ++mutation) {
        HistoryTestRow ordinary[HISTORY_TEST_ROWS], shadow[HISTORY_TEST_ROWS], history[HISTORY_TEST_ROWS];
        history_trace(0, mutation, ordinary);
        history_trace(1, mutation, shadow);
        history_trace(2, mutation, history);
        for (unsigned i = 0; i < HISTORY_TEST_ROWS; ++i) {
            assert(ordinary[i].serial == shadow[i].serial && ordinary[i].serial == history[i].serial);
            assert(ordinary[i].image == shadow[i].image && ordinary[i].image == history[i].image);
            assert(ordinary[i].ready == shadow[i].ready && ordinary[i].ready == history[i].ready);
            assert(ordinary[i].refusal == shadow[i].refusal && ordinary[i].refusal == history[i].refusal);
            assert(ordinary[i].checked == shadow[i].checked && ordinary[i].checked == history[i].checked);
            assert(ordinary[i].touched == shadow[i].touched && ordinary[i].touched == history[i].touched);
        }
    }
    puts("Same-address history agrees with ordinary selection across interleaving, writes, remap, revocation and release.");
}

static void mapping_cases(void) {
    setup_virtual();
    memset(&texture_mapping_observe_stats, 0, sizeof texture_mapping_observe_stats);
    VkNativeMapping chosen;
    tex_t authored = entry.t;
    texture_mapping_observe_begin(topology_now);
    assert(texture_mapping_capture(&authored, &chosen));
    authored.d.width += 1;
    ++authored.serial;
    assert(texture_mapping_capture(&authored, &chosen));
    assert(texture_mapping_observe_stats.matches == 1);
    authored.pool = &alias_pool;
    assert(!texture_mapping_capture(&authored, &chosen));
    authored.pool = &window_pool;
    const uint64_t serial = authored.serial;
    authored.serial = virtual_fixture_mapping.texture_serial_cut;
    assert(!texture_mapping_capture(&authored, &chosen));
    authored.serial = serial;
    virtual_fixture_mapping.physical_pool = &alias_pool;
    assert(texture_mapping_capture(&authored, &chosen) && chosen.physical_pool == &alias_pool);
    assert(texture_mapping_observe_stats.changed == 1);
    ++topology_now;
    assert(texture_mapping_capture(&authored, &chosen));
    assert(texture_mapping_observe_stats.unstable == 1);
    assert(texture_mapping_observe_stats.queries == 6 && texture_mapping_observe_stats.ready == 4);
    texture_mapping_observe_end(gfx_counters.frames);
    assert(texture_mapping_capture(&authored, &chosen));
    assert(texture_mapping_observe_stats.queries == 6);
    teardown();
    puts("Mapping witness distinguished equal input, pool/serial changes, altered result, and unstable topology.");
}
