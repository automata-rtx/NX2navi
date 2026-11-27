static int serial_proof(Fixture *fixture, Snapshot before, VkTextureTableAddressBatch *batch, uint64_t *serial,
                        unsigned *refusal) {
    return vk_texture_table_selection_unchanged_locked(&fixture->cut, 1, before.registration,
        before.selection, before.resolved, before.image, before.holder, batch, serial, refusal);
}

static void native_serial_checks(void) {
    static const unsigned reasons[] = {
        VK_TABLE_NATIVE_ACCEPTED, VK_TABLE_NATIVE_REGISTRATION, VK_TABLE_NATIVE_RANGE, VK_TABLE_NATIVE_ORDER,
        VK_TABLE_NATIVE_ORDER, VK_TABLE_NATIVE_FEEDBACK, VK_TABLE_NATIVE_STATE, VK_TABLE_NATIVE_CUSTODY,
        VK_TABLE_NATIVE_STATE, VK_TABLE_NATIVE_BACKING, VK_TABLE_NATIVE_WINNER, VK_TABLE_NATIVE_WINNER,
        VK_TABLE_NATIVE_RESIDENT, VK_TABLE_NATIVE_WINNER,
    };
    Fixture fixture;
    for (unsigned adverse = 0; adverse < 14; ++adverse) {
        reset(&fixture, 0, 0);
        turn_due = refuse_effect = 0;
        VkNativeImageHold native = {.image = 98};
        VkTextureTableViewHold held = {.native = &native, .key = {0, 11}};
        publish_native(&native, held.key[1]);
        Tex *entry = add(&fixture, 0, native.image, 1, 0);
        Snapshot before = snapshot(&fixture, VK_TABLE_SELECTION_NATIVE, &held);
        before.selection.resident = entry;
        ++entry->t.serial;
        switch (adverse) {
            case 1: fixture.cut.registration.handle.id++; break;
            case 2: entry->t.L.size++; break;
            case 3: entry->wr_fence = gfx_counters.frames + 1; break;
            case 4: turn_due = 1; break;
            case 5: refuse_effect = 1; break;
            case 6: entry->up_retry = 1; break;
            case 7: publish_native(&native, held.key[1] + 1); break;
            case 8: entry->released = 1; break;
            case 9: active_content = entry->pub.image; break;
            case 10: entry->native_placement.original.interval.mapping++; break;
            case 11: add(&fixture, 1, 99, 1, 0); break;
            case 12: before.selection.resident = &fixture.entries[1]; break;
            case 13:
                fixture.cut.registration.descriptor.d.width *= 2;
                add(&fixture, 1, 99, 1, 0);
                break;
        }
        assert(!previous_native_proof(&fixture.cut, 1, before.registration, before.selection,
                                      before.resolved, before.image, before.holder, NULL));
        uint64_t serial = 0;
        unsigned refusal = VK_TABLE_NATIVE_ACCEPTED;
        VkTextureTableAddressBatch batch = {0};
        const int accepted = serial_proof(&fixture, before, &batch, &serial, &refusal);
        assert(accepted == (adverse == 0));
        assert(refusal == reasons[adverse]);
        assert(serial == (accepted ? entry->t.serial : 0));
        install_snapshot(&fixture, before);
        assert(named_table_address_affected(2, NULL) == !accepted);
        assert(named_table.selection[1].serial == (accepted ? entry->t.serial : before.selection.serial));
        if (!accepted) continue;
        Snapshot current = snapshot(&fixture, VK_TABLE_SELECTION_NATIVE, &held);
        assert(current.selection.serial == serial && current.image == before.image && current.holder == before.holder);
        assert(current.registration == before.registration && rc_range_equal(current.resolved, before.resolved));
        assert(current.has_view == before.has_view && !memcmp(&current.view, &before.view, sizeof current.view));
        const uint64_t checked = effect_checks;
        serial = 0;
        assert(serial_proof(&fixture, before, &batch, &serial, NULL));
        assert(serial == entry->t.serial && effect_checks == checked && batch.shared == 1);
        serial = 0;
        assert(serial_proof(&fixture, current, &batch, &serial, NULL) && !serial);
    }
    turn_due = refuse_effect = 0;
    puts("Native serial refresh preserved the full resolver output and refused thirteen adverse transitions.");
}
