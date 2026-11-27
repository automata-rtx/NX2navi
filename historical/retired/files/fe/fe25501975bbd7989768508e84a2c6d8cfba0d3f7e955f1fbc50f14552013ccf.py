def instrumentation_dirty(row, reason):
    return f"named_table_dirty_observed({row}, CAD_DIRTY_{reason}_ROWS);"


base_text = (BASE / "texture_table_draw.inc").read_text(encoding="utf-8")
coverage_text = (COVERAGE / "texture_table_draw.inc").read_text(encoding="utf-8")
hook_start = coverage_text.index("    if (!issue.compute && vk_exec_named_worker_coverage_enabled)")
hook_end = coverage_text.index("    if (PL.marks)", hook_start)
hook = coverage_text[hook_start:hook_end]
assert coverage_text[:hook_start] + coverage_text[hook_end:] == base_text

edit("texture_table_draw.inc", [
    ("    if (PL.marks) named_marks_issue((int)issue.index, issue.kinds);",
     hook + "    if (PL.marks) named_marks_issue((int)issue.index, issue.kinds);"),
    ("static void named_table_retry_cell(", """static void named_table_dirty_observed(uint32_t cell, unsigned reason) {
    if (route_cadence_on && !((named_table.dirty[cell / 64] >> (cell % 64)) & 1))
        route_cadence_add(reason, 1);
    named_table_dirty(cell, NULL);
}

static void named_table_dirty_authored(uint32_t cell, void *unused) {
    (void)unused;
    named_table_dirty_observed(cell, CAD_DIRTY_AUTHORED_ROWS);
}

static void named_table_retry_cell("""),
    ("for (uint32_t i = 0; i < named_table.frontier.count; i++) named_table_dirty(named_table.frontier.ids[i], NULL);",
     "for (uint32_t i = 0; i < named_table.frontier.count; i++)\n            "
     + instrumentation_dirty("named_table.frontier.ids[i]", "FRONTIER")),
    ("if (named_table.frontier.deadline[id] <= position.ordinal) named_table_dirty(id, NULL);",
     "if (named_table.frontier.deadline[id] <= position.ordinal) " + instrumentation_dirty("id", "FRONTIER")),
    ("        named_table_dirty((uint32_t)fresh_deps_owner(named_table.watch.ranges, node) - 1, NULL);",
     "        " + instrumentation_dirty("(uint32_t)fresh_deps_owner(named_table.watch.ranges, node) - 1", "WATCH")),
    ("if (later_frame || named_table.retry[id] == VK_TEXTURE_TABLE_BUDGET) named_table_dirty(id, NULL);",
     "if (later_frame || named_table.retry[id] == VK_TEXTURE_TABLE_BUDGET) " + instrumentation_dirty("id", "RETRY")),
    ("r.cut, named_table_dirty, NULL))\n        r.full = 1;",
     "r.cut, named_table_dirty_authored, NULL))\n        r.full = 1;"),
    ("static int named_table_continuation_work(", """static unsigned named_table_prefix_fallback_reason(const NamedTableBase *prefix,
    const TextureTableRefresh *r, RcRegistryPosition original, int journals, int epoch, int writes, int census) {
    if (!prefix) return CAD_PREFIX_NO_BASE;
    if (prefix->proof_mode != 2) return CAD_PREFIX_MODE;
    if (prefix->epoch != named_table.projection_epoch) return CAD_PREFIX_EPOCH;
    if (prefix->kinds != r->kinds) return CAD_PREFIX_KINDS;
    if (!named_table_prefix_forward(r->position) || rc_registry_position_compare(r->position, original))
        return CAD_PREFIX_ORDER;
    for (uint32_t pending = r->kinds; pending; pending &= pending - 1)
        if (res_view_type(pool_kind_type(__builtin_ctz(pending))) == VK_IMAGE_VIEW_TYPE_3D)
            return CAD_PREFIX_VOLUME;
    if (!named_table_continuation_delta_on()) return CAD_PREFIX_DISABLED;
    if (!writes) return CAD_PREFIX_WRITES;
    if (!journals) return CAD_PREFIX_JOURNAL;
    if (!epoch) return CAD_PREFIX_PROOF_EPOCH;
    if (census) return CAD_PREFIX_CENSUS;
    return CAD_PREFIX_LIVE_JOURNAL;
}

static int named_table_continuation_work("""),
    ("    const uint64_t *proof_dirty = carry_proof && named_table_prefix_changes(r.cut, proof_mask) &&\n"
     "        named_table_proof_epoch_current(proof_epoch) ? proof_mask : NULL;",
     "    const int journal_ok = carry_proof && named_table_prefix_changes(r.cut, proof_mask);\n"
     "    const int epoch_ok = journal_ok && named_table_proof_epoch_current(proof_epoch);\n"
     "    const uint64_t *proof_dirty = epoch_ok ? proof_mask : NULL;"),
    ("    if (r.full) vk_texture_table_members_locked(r.cut, named_table_dirty, NULL);",
     "    if (route_cadence_on && r.full && ex->dc->table_prefix_cut)\n"
     "        route_cadence_add(named_table_prefix_fallback_reason(prefix, &r, ex->dc->table_prefix_at,\n"
     "            journal_ok, epoch_ok, writes_known, census), 1);\n"
     "    if (r.full) vk_texture_table_members_locked(r.cut, named_table_dirty, NULL);"),
    ("    uint64_t before_writes = PL.logn;",
     "    uint64_t before_writes = PL.logn;\n"
     "    const uint64_t driver_writes = route_cadence_on ? PL.writes : 0;\n"
     "    const int cut_rotation = route_cadence_on && r->cut != named_table.cut;\n"
     "    const int capture = route_cadence_work_capture && named_table.watch.capture;"),
    ("        named_table.live -= named_table.registrations[cell->id] != 0;",
     "        if (capture && cell->id % 257 == 17)\n"
     "            route_cadence_event(CAD_TABLE_CELLS, cell->id, cell->authored.offset, cell->resolved.offset);\n"
     "        named_table.live -= named_table.registrations[cell->id] != 0;"),
    ("        route_cadence_add(CAD_DESCRIPTOR_WRITES, PL.logn - before_writes);",
     "        route_cadence_add(CAD_DESCRIPTOR_WRITES, PL.logn - before_writes);\n"
     "        route_cadence_add(CAD_PHYSICAL_WRITES, PL.writes - driver_writes);\n"
     "        route_cadence_add(CAD_CUT_ROTATIONS, cut_rotation);\n"
     "        route_cadence_add(CAD_CUT_WITHOUT_WRITES, cut_rotation && PL.writes == driver_writes);"),
])
