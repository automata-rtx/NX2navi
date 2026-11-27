static struct {
    uint64_t frame_window, attempts, refused, accepted, compared, mismatches, projection_mismatches;
    uint64_t read_ns, original_ns, preflight_samples, preflight_ns, rejected_ns;
    uint64_t excluded[5], reason[VT_ORD_RESULT_COUNT], reason_ns[VT_ORD_RESULT_COUNT];
} named_ordinary_work;

static void named_table_ordinary_report(uint64_t frame, int mode) {
    if (frame / 60 == named_ordinary_work.frame_window) return;
    named_ordinary_work.frame_window = frame / 60;
    rt_log("resource-core ordinary-material rows frame=%llu mode=%d attempts=%llu refused=%llu accepted=%llu "
           "shadow_compared=%llu mismatches=%llu projection_mismatches=%llu accepted_read_ns=%llu "
           "original_ns=%llu preflight_samples=%llu preflight_ns=%llu rejected_ns=%llu",
           (unsigned long long)frame, mode, (unsigned long long)named_ordinary_work.attempts,
           (unsigned long long)named_ordinary_work.refused, (unsigned long long)named_ordinary_work.accepted,
           (unsigned long long)named_ordinary_work.compared, (unsigned long long)named_ordinary_work.mismatches,
           (unsigned long long)named_ordinary_work.projection_mismatches, (unsigned long long)named_ordinary_work.read_ns,
           (unsigned long long)named_ordinary_work.original_ns, (unsigned long long)named_ordinary_work.preflight_samples,
           (unsigned long long)named_ordinary_work.preflight_ns, (unsigned long long)named_ordinary_work.rejected_ns);
    char line[880];
    int offset = snprintf(line, sizeof line, "resource-core ordinary-material gates frame=%llu outer",
                          (unsigned long long)frame);
    for (unsigned i = 0; i < 5; ++i)
        offset += snprintf(line + offset, sizeof line - offset, " %llu",
                           (unsigned long long)named_ordinary_work.excluded[i]);
    offset += snprintf(line + offset, sizeof line - offset, " reason_count/ns");
    for (unsigned i = 0; i < VT_ORD_RESULT_COUNT; ++i)
        offset += snprintf(line + offset, sizeof line - offset, " %llu/%llu",
                           (unsigned long long)named_ordinary_work.reason[i],
                           (unsigned long long)named_ordinary_work.reason_ns[i]);
    rt_log("%s", line);
}

static int named_table_ordinary_projection_same(const TextureTableCell *a, const TextureTableCell *b, uint32_t kinds) {
    for (; kinds; kinds &= kinds - 1) {
        const unsigned k = (unsigned)__builtin_ctz(kinds);
        if (a->views[k].image != b->views[k].image || a->views[k].view != b->views[k].view ||
            a->views[k].hold != b->views[k].hold) return 0;
    }
    return 1;
}

static int named_table_ordinary_same(const TextureTableCell *a, const TextureTableCell *b) {
    if (!rc_range_equal(a->authored, b->authored) || !rc_range_equal(a->resolved, b->resolved) ||
        rc_registry_position_compare(a->refresh_by, b->refresh_by) || a->registration != b->registration ||
        a->retry != b->retry || a->cold != b->cold || a->history_standins != b->history_standins ||
        a->resolved_view != b->resolved_view || a->reusable != b->reusable ||
        a->compatibility_window != b->compatibility_window || a->selection.kind != b->selection.kind ||
        a->selection.serial != b->selection.serial || a->selection.resident != b->selection.resident ||
        a->selection.source_bytes != b->selection.source_bytes) return 0;
    return a->history_format == b->history_format;
}

static unsigned named_table_ordinary_gate(VkExec *ex, TextureTableRefresh *r, uint32_t id, uint64_t refused) {
    enum { ORDINARY_INDIRECT_KINDS = (1u << 2) | (1u << 3) };
    if (named_table_effective_selection(id).kind != VK_TABLE_SELECTION_ORDINARY) return 0;
    if (!named_table.installed || r->full || r->prefix_delta || r->replay || r->base ||
        ex->dc->table_prefix != TABLE_PREFIX_IDLE || r->cut != named_table.cut ||
        r->position.scene != named_table.position.scene || rc_registry_position_compare(r->position, named_table.position) < 0)
        return 1;
    if (!ex->dc->indirect_pipe_info || !(ex->dc->indirect_pipe_info->pool & VK_PIPE_POOL_INDIRECT) ||
        r->kinds != named_table.kinds || !r->kinds || (r->kinds & ~ORDINARY_INDIRECT_KINDS)) return 2;
    if (refused || ex->nfbl || named_table.retry[id] || named_table.compatibility_window[id] || !named_table.reusable[id])
        return 3;
    return 5;
}

static __attribute__((noinline)) int named_table_ordinary_cell(VkExec *ex, TextureTableRefresh *r,
    TextureTableCell *cell, uint64_t refused, int *status, int mode) {
    const uint32_t id = cell->id;
    const int sampled = !((r->position.ordinal / 2 + id) & 127u);
    const uint64_t entered = mode == 2 && sampled ? kern_now_ns() : 0;
    const unsigned gate = named_table_ordinary_gate(ex, r, id, refused);
    if (entered) {
        ++named_ordinary_work.preflight_samples;
        named_ordinary_work.preflight_ns += kern_now_ns() - entered;
    }
    if (gate < 5) {
        if (sampled) ++named_ordinary_work.excluded[gate];
        return 0;
    }
    ++named_ordinary_work.attempts;
    if (mode == 2 && !sampled) return 0;
    const uint64_t started = mode == 2 ? kern_now_ns() : 0;
    TextureTableCell candidate = {.id = id, .registration = named_table.registrations[id],
        .authored = named_table.authored[id], .resolved = named_table.resolved[id],
        .selection = named_table_effective_selection(id),
        .resolved_view = 1, .reusable = 1};
    TextureTableDirectViews held = {0};
    if (!rc_range_equal(candidate.authored, candidate.resolved)) goto refused_proof;
    for (uint32_t kinds = r->kinds; kinds; kinds &= kinds - 1) {
        const unsigned k = (unsigned)__builtin_ctz(kinds);
        const uint32_t index = k * VK_POOL_TEX + id;
        TextureTableView v = {PL.image[index], PL.view[index], named_table.holds[index]};
        if (!v.image || !v.view || !texture_table_direct_view_append(&held, v.image, v.hold)) goto refused_proof;
        candidate.views[k] = v;
    }
    const int result = vk_texture_table_ordinary_read_locked(r->cut, id, candidate.registration, &candidate.selection,
        candidate.resolved, held.image, held.hold, &candidate.refresh_by, mode == 2);
    const uint64_t elapsed = started ? kern_now_ns() - started : 0;
    ++named_ordinary_work.reason[result];
    named_ordinary_work.reason_ns[result] += elapsed;
    if (result < VT_ORD_ACCEPT_GLOBAL) {
        ++named_ordinary_work.refused;
        named_ordinary_work.rejected_ns += elapsed;
        return 0;
    }
    if (mode == 2) {
        named_ordinary_work.read_ns += elapsed;
        const uint64_t original_at = kern_now_ns();
        *status = named_table_resolve(r->cut, ex, r->kinds, cell, r->creation_deadline, refused, 0, NULL);
        named_ordinary_work.original_ns += kern_now_ns() - original_at;
        r->material_lookups += route_cadence_on != 0;
        ++named_ordinary_work.compared;
        ++named_ordinary_work.accepted;
        const int projection_same = *status == VK_TEXTURE_SAMPLE_READY &&
            named_table_ordinary_projection_same(&candidate, cell, r->kinds);
        named_ordinary_work.projection_mismatches += !projection_same;
        named_ordinary_work.mismatches += !projection_same || !named_table_ordinary_same(&candidate, cell);
        return 1;
    }
    for (uint32_t kinds = r->kinds; kinds; kinds &= kinds - 1)
        vk_texture_table_view_hold_retain(candidate.views[(unsigned)__builtin_ctz(kinds)].hold);
    *cell = candidate;
    ++named_ordinary_work.accepted;
    return 1;

refused_proof:
    if (sampled) ++named_ordinary_work.excluded[4];
    ++named_ordinary_work.refused;
    if (started) named_ordinary_work.rejected_ns += kern_now_ns() - started;
    return 0;
}
