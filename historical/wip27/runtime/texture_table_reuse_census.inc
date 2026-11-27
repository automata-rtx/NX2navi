// An observation only. Dirty masks conservatively include every pending cell.
// A clean cell is not a reusable historical view without an original-cut proof.
static struct {
    uint64_t plans, retries, full_prefix, full_other, shape, moved_projection, position, journal_loss;
    uint64_t same_cut, journal_cut, adjacent_empty, adjacent_empty_ns, setup_ns;
    uint64_t dirty, clean_proved, clean_unproved, proved_samples, unproved_samples;
    uint64_t proved_sample_ns, unproved_sample_ns;
    uint64_t eligible, reused, eligible_samples, eligible_apply_ns, eligible_resolve_ns;
    uint64_t proof_setup_ns, proof_capture_ns, proof_captures, proof_epoch_retries;
} table_reuse_census;

static int table_reuse_census_on(void) {
    if (!replay_route_scope) return 0;
    static int mode;
    if (!mode) mode = rt_knob("TEXTURE_TABLE_REUSE_CENSUS", "0") ? 2 : 1;
    return mode == 2;
}

static void table_reuse_mark(uint32_t id, void *opaque) {
    uint64_t *dirty = opaque;
    if (dirty) dirty[id / 64] |= UINT64_C(1) << (id % 64);
}

static uint64_t *table_reuse_probe(const TextureTableRefresh *r, const NamedTableBase *prefix) {
    // The named planning lock serializes these temporary masks, including across a yielding texture lookup.
    static uint64_t dirty[(VK_POOL_TEX + 63) / 64];
    if (!prefix) { table_reuse_census.full_other++; return NULL; }
    table_reuse_census.full_prefix++;
    if (!named_table.installed || r->kinds != named_table.kinds ||
        vk_texture_table_cut_pool(r->cut) != vk_texture_table_cut_pool(named_table.cut)) {
        table_reuse_census.shape++;
        return NULL;
    }
    if (prefix->epoch != named_table.projection_epoch) {
        table_reuse_census.moved_projection++;
        return NULL;
    }
    if (r->position.scene != named_table.position.scene || r->position.ordinal < named_table.position.ordinal) {
        table_reuse_census.position++;
        return NULL;
    }
    for (uint32_t word = 0; word < (VK_POOL_TEX + 63) / 64; ++word)
        dirty[word] = named_table.dirty[word] | named_table.pending[word];
    if (r->cut == named_table.cut) table_reuse_census.same_cut++;
    else if (vk_texture_table_changes_locked(named_table.cut, r->cut, table_reuse_mark, dirty))
        table_reuse_census.journal_cut++;
    else {
        table_reuse_census.journal_loss++;
        return NULL;
    }
    return dirty;
}

void vk_exec_table_reuse_census_report(int start) {
    if (!table_reuse_census.plans) return;
    rt_log("replay table reuse: start=%d plans=%llu retries=%llu full_prefix=%llu full_other=%llu shape=%llu "
           "moved_projection=%llu position=%llu journal_loss=%llu same_cut=%llu journal_cut=%llu "
           "adjacent_empty=%llu adjacent_empty_ns=%llu setup_ns=%llu dirty=%llu clean_proved=%llu "
           "clean_unproved=%llu proved_samples=%llu proved_sample_ns=%llu unproved_samples=%llu unproved_sample_ns=%llu "
           "eligible=%llu reused=%llu eligible_samples=%llu eligible_apply_ns=%llu eligible_resolve_ns=%llu "
           "proof_setup_ns=%llu proof_capture_ns=%llu proof_captures=%llu proof_epoch_retries=%llu",
           start, (unsigned long long)table_reuse_census.plans, (unsigned long long)table_reuse_census.retries,
           (unsigned long long)table_reuse_census.full_prefix, (unsigned long long)table_reuse_census.full_other,
           (unsigned long long)table_reuse_census.shape, (unsigned long long)table_reuse_census.moved_projection,
           (unsigned long long)table_reuse_census.position, (unsigned long long)table_reuse_census.journal_loss,
           (unsigned long long)table_reuse_census.same_cut, (unsigned long long)table_reuse_census.journal_cut,
           (unsigned long long)table_reuse_census.adjacent_empty, (unsigned long long)table_reuse_census.adjacent_empty_ns,
           (unsigned long long)table_reuse_census.setup_ns, (unsigned long long)table_reuse_census.dirty,
           (unsigned long long)table_reuse_census.clean_proved, (unsigned long long)table_reuse_census.clean_unproved,
           (unsigned long long)table_reuse_census.proved_samples, (unsigned long long)table_reuse_census.proved_sample_ns,
           (unsigned long long)table_reuse_census.unproved_samples, (unsigned long long)table_reuse_census.unproved_sample_ns,
           (unsigned long long)table_reuse_census.eligible, (unsigned long long)table_reuse_census.reused,
           (unsigned long long)table_reuse_census.eligible_samples, (unsigned long long)table_reuse_census.eligible_apply_ns,
           (unsigned long long)table_reuse_census.eligible_resolve_ns, (unsigned long long)table_reuse_census.proof_setup_ns,
           (unsigned long long)table_reuse_census.proof_capture_ns, (unsigned long long)table_reuse_census.proof_captures,
           (unsigned long long)table_reuse_census.proof_epoch_retries);
    memset(&table_reuse_census, 0, sizeof table_reuse_census);
}
