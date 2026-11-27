// The shadow sampler owns this observation for one prepare call. Watchers append dirty
// nodes during refresh; the observation never marks, cleans or retains a node.
enum {
    TABLE_CAUSE_PREEXISTING,
    TABLE_CAUSE_AUTHORED,
    TABLE_CAUSE_FRONTIER,
    TABLE_CAUSE_ADDRESS_NO_REGISTRATION,
    TABLE_CAUSE_ADDRESS_NO_SELECTION,
    TABLE_CAUSE_ADDRESS_NO_NATIVE_VIEW,
    TABLE_CAUSE_ADDRESS_NATIVE_PROOF,
    TABLE_CAUSE_ADDRESS_NEGATIVE_PROOF,
    TABLE_CAUSE_WATCH,
    TABLE_CAUSE_WATCH_FALLBACK,
    TABLE_CAUSE_PENDING_RETRY,
    TABLE_CAUSE_PREPARE_RETRY,
    TABLE_CAUSE_FULL,
    TABLE_CAUSE_PREFIX,
    TABLE_CAUSE_COUNT,
};

typedef struct {
    uint32_t cells, same_native, same_default, changed, incomparable, unfinished;
    uint32_t metadata_changed, retry, lookups, timed;
    uint64_t lookup_ns;
} NamedTableCauseCount;

typedef struct {
    NamedTableCauseCount count[TABLE_CAUSE_COUNT];
    uint64_t probe_init_ns;
    uint32_t plans, address_already_dirty, address_refused;
} NamedTableCauseStats;

typedef struct {
    NamedTableCauseStats *stats;
    uint32_t tail;
    uint8_t resumed, comparable;
    // The low nibble records the first dirty origin. The high nibble records an address
    // refusal pending attribution at the end of the address journal. Zero is unobserved.
    uint8_t cause[VK_POOL_TEX];
} NamedTableCauseProbe;

_Static_assert(TABLE_CAUSE_COUNT <= 15, "named table cause must fit in a nibble");

static _Thread_local NamedTableCauseProbe *named_table_cause;

static int named_table_cause_dirty(uint32_t id) {
    return (named_table.dirty[id / 64] >> (id % 64)) & 1;
}

static void named_table_cause_mark(uint32_t id, unsigned cause) {
    NamedTableCauseProbe *probe = named_table_cause;
    if (probe && !(probe->cause[id] & 15))
        probe->cause[id] |= 1 + (named_table_cause_dirty(id) ? TABLE_CAUSE_PREEXISTING : cause);
}

static void named_table_cause_address(uint32_t id, unsigned cause) {
    NamedTableCauseProbe *probe = named_table_cause;
    if (!probe) return;
    ++probe->stats->address_refused;
    probe->stats->address_already_dirty += named_table_cause_dirty(id) || probe->cause[id];
    if (!(probe->cause[id] >> 4)) probe->cause[id] |= (1 + cause) << 4;
}

static void named_table_cause_watch(FreshDeps *ranges, unsigned source) {
    NamedTableCauseProbe *probe = named_table_cause;
    for (uint32_t node = probe->tail ? fresh_deps_next(ranges, probe->tail) : fresh_deps_first(ranges);
         node; node = fresh_deps_next(ranges, node)) {
        const uint32_t id = (uint32_t)fresh_deps_owner(ranges, node) - 1;
        unsigned cause = TABLE_CAUSE_WATCH;
        if (!source) cause = TABLE_CAUSE_PREEXISTING;
        if (source == CAD_DIRTY_FALLBACK) cause = TABLE_CAUSE_WATCH_FALLBACK;
        const unsigned address = probe->cause[id] >> 4;
        if (source == CAD_DIRTY_ADDRESS && address) cause = address - 1;
        named_table_cause_mark(id, cause);
        probe->tail = node;
    }
}

static void named_table_cause_resolved(const TextureTableRefresh *r, const TextureTableCell *cell,
        int status, uint32_t retained, int timed, uint64_t elapsed) {
    NamedTableCauseProbe *probe = named_table_cause;
    const uint32_t id = cell->id;
    const unsigned origin = probe->cause[id] & 15;
    unsigned cause = origin ? origin - 1 : TABLE_CAUSE_PREEXISTING;
    if (r->prefix_delta) cause = TABLE_CAUSE_PREFIX;
    if (r->full) cause = TABLE_CAUSE_FULL;
    if (probe->resumed) cause = TABLE_CAUSE_PREPARE_RETRY;
    NamedTableCauseCount *count = &probe->stats->count[cause];
    ++count->cells;
    count->lookups += retained != r->kinds;
    count->timed += timed;
    count->lookup_ns += elapsed;
    if (status != VK_TEXTURE_SAMPLE_READY) { ++count->unfinished; return; }
    count->retry += cell->retry != 0;
    if (!probe->comparable) {
        ++count->incomparable;
        return;
    }
    int native = 0;
    for (uint32_t kinds = r->kinds; kinds; kinds &= kinds - 1) {
        const uint32_t kind = (uint32_t)__builtin_ctz(kinds);
        const uint32_t entry = kind * VK_POOL_TEX + id;
        const TextureTableView *view = &cell->views[kind];
        // The installer also records a descriptor-history change when only custody changes.
        if (PL.image[entry] != view->image || PL.view[entry] != view->view ||
            named_table.holds[entry] != view->hold) {
            ++count->changed;
            return;
        }
        native |= view->image != VK_NULL_HANDLE;
    }
    if (native) ++count->same_native;
    else ++count->same_default;
    const VkTableSelection old = named_table.selection[id];
    const VkTableSelection selected = cell->retry ? (VkTableSelection){0} : cell->selection;
    count->metadata_changed += cell->registration != named_table.registrations[id] ||
        !rc_range_equal(cell->authored, named_table.authored[id]) ||
        !rc_range_equal(cell->resolved, named_table.resolved[id]) ||
        old.kind != selected.kind || old.serial != selected.serial ||
        named_table.retry[id] != cell->retry;
}

static void named_table_cause_merge(NamedTableCauseStats *total, const NamedTableCauseStats *sample) {
    for (unsigned i = 0; i < TABLE_CAUSE_COUNT; ++i) {
        NamedTableCauseCount *t = &total->count[i];
        const NamedTableCauseCount *s = &sample->count[i];
        t->cells += s->cells;
        t->same_native += s->same_native;
        t->same_default += s->same_default;
        t->changed += s->changed;
        t->incomparable += s->incomparable;
        t->unfinished += s->unfinished;
        t->metadata_changed += s->metadata_changed;
        t->retry += s->retry;
        t->lookups += s->lookups;
        t->timed += s->timed;
        t->lookup_ns += s->lookup_ns;
    }
    total->probe_init_ns += sample->probe_init_ns;
    total->plans += sample->plans;
    total->address_already_dirty += sample->address_already_dirty;
    total->address_refused += sample->address_refused;
}

static void named_table_cause_report(const char *group, const NamedTableCauseStats *stats) {
    static const char *const names[TABLE_CAUSE_COUNT] = {
        "preexisting", "authored", "frontier", "address-no-registration", "address-no-selection",
        "address-no-native-view", "address-native-proof", "address-negative-proof", "watch",
        "watch-fallback", "pending-retry", "prepare-retry", "full", "prefix",
    };
    rt_log("named table causes group=%s plans=%u probe_init_ns=%llu address_refused=%u address_already_dirty=%u",
           group, stats->plans, (unsigned long long)stats->probe_init_ns, stats->address_refused,
           stats->address_already_dirty);
    for (unsigned i = 0; i < TABLE_CAUSE_COUNT; ++i) {
        const NamedTableCauseCount *c = &stats->count[i];
        if (!c->cells) continue;
        rt_log("named table causes group=%s reason=%s cells=%u same_native=%u same_default=%u changed=%u "
               "incomparable=%u unfinished=%u same_metadata_changed=%u retry=%u lookups=%u timed=%u lookup_sample_ns=%llu",
               group, names[i], c->cells, c->same_native, c->same_default, c->changed, c->incomparable,
               c->unfinished, c->metadata_changed, c->retry, c->lookups, c->timed,
               (unsigned long long)c->lookup_ns);
    }
}
