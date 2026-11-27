// These receipts borrow the ordinary address visitor's texture lock and last exactly one visit.
enum { TEXTURE_ADDRESS_HISTORY_ENTRIES = 2, TEXTURE_ADDRESS_HISTORY_RATE = 16 };

static struct {
    VkTextureTableAddressBatch *batch;
    VkTextureTableAddressBatch prior[TEXTURE_ADDRESS_HISTORY_ENTRIES];
    uint64_t source, topology, authority;
    unsigned count;
    int invalid, timed, use;
} texture_address_history;

static struct {
    uint64_t visits, sampled, last_hits, full_lookups, history_hits, agrees, differs, invalidated, used;
    uint64_t search_ns, record_ns, agree_full_ns, observe_ns, window;
} texture_address_history_stats;

static int texture_address_history_current(void) {
    if (texture_address_history.invalid) return 0;
    if (texture_address_history.authority && texture_address_history.topology &&
        texture_address_history.source && texture_address_history.source != UINT64_MAX &&
        texture_address_history.source == vk_texture_table_source_serial_locked() &&
        texture_address_history.topology == vk_native_effect_topology() &&
        texture_address_history.authority == rc_registry_authority_epoch(rc_registry_runtime())) return 1;
    texture_address_history.invalid = 1;
    ++texture_address_history_stats.invalidated;
    return 0;
}

int vk_texture_table_address_history_begin(VkTextureTableAddressBatch *batch, int use_history) {
    if (!route_cadence_on || texture_address_history.batch) return 0;
    const uint64_t visit = ++texture_address_history_stats.visits;
    const int timed = (visit & (TEXTURE_ADDRESS_HISTORY_RATE - 1)) == ((visit >> 4) & (TEXTURE_ADDRESS_HISTORY_RATE - 1));
    if (!use_history && !timed) return 0;
    const uint64_t at = timed ? kern_now_ns() : 0;
    texture_address_history.batch = batch;
    texture_address_history.count = 0;
    texture_address_history.invalid = 0;
    texture_address_history.timed = timed;
    texture_address_history.use = use_history;
    texture_address_history.source = vk_texture_table_source_serial_locked();
    texture_address_history.topology = vk_native_effect_topology();
    texture_address_history.authority = rc_registry_authority_epoch(rc_registry_runtime());
    if (timed) {
        ++texture_address_history_stats.sampled;
        if (!use_history) texture_mapping_observe_begin(texture_address_history.topology);
        texture_address_history_stats.observe_ns += kern_now_ns() - at;
    }
    return 1;
}

void vk_texture_table_address_history_end(VkTextureTableAddressBatch *batch) {
    if (texture_address_history.batch != batch) return;
    texture_address_history.batch = NULL;
    texture_address_history.count = 0;
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (texture_address_history.timed && !texture_address_history.use) texture_mapping_observe_end(frame);
    const uint64_t window = frame / 60;
    if (!texture_address_history.timed || window == texture_address_history_stats.window) return;
    texture_address_history_stats.window = window;
#define HISTORY_SIZE(field) (unsigned long long)texture_address_history_stats.field
    rt_log("resource-core address history frame=%llu mode=%s visits=%llu sampled=%llu last_hits=%llu full_lookups=%llu "
           "history_hits=%llu agrees=%llu differs=%llu invalidated=%llu used=%llu search_ns=%llu record_ns=%llu "
           "agree_full_ns=%llu observe_ns=%llu",
           (unsigned long long)frame, texture_address_history.use ? "use" : "shadow",
           HISTORY_SIZE(visits), HISTORY_SIZE(sampled), HISTORY_SIZE(last_hits),
           HISTORY_SIZE(full_lookups), HISTORY_SIZE(history_hits), HISTORY_SIZE(agrees), HISTORY_SIZE(differs),
           HISTORY_SIZE(invalidated), HISTORY_SIZE(used), HISTORY_SIZE(search_ns), HISTORY_SIZE(record_ns), HISTORY_SIZE(agree_full_ns),
           HISTORY_SIZE(observe_ns));
#undef HISTORY_SIZE
}

typedef struct {
    const Tex *resident;
    uint64_t serial, full_start, mapping_overhead;
    unsigned index;
    int compared;
} TextureAddressHistoryAttempt;

static TextureAddressHistoryAttempt texture_address_history_search(const ImageTableRegistration *selected,
        VkTableSelection selection, RcSourceRange resolved, VkImage image, const VkTextureTableViewHold *held) {
    TextureAddressHistoryAttempt attempt = {0};
    const int timed = texture_address_history.timed;
    if (timed) ++texture_address_history_stats.full_lookups;
    const uint64_t start = timed ? kern_now_ns() : 0;
    for (unsigned i = 0; i < texture_address_history.count && texture_address_history_current(); ++i) {
        const VkTextureTableAddressBatch *prior = &texture_address_history.prior[i];
        const Tex *entry = prior->resident;
        if (entry->pub.image != image || entry->released || entry->retiring || entry->superseded ||
            entry->overwritten || entry->up_retry || entry->pub.gone || entry->material || from_storage(entry)) continue;
        uint64_t serial = 0;
        if (named_table_shared_choice(prior, selected, selection, resolved, image, held, 0, &serial) &&
            vk_native_image_hold_current(held->native, image, held->key[1]) &&
            !content_use_image_find(image) && texture_address_history_current()) {
            attempt.resident = entry;
            attempt.serial = serial;
            attempt.index = i;
            if (timed) ++texture_address_history_stats.history_hits;
            break;
        }
    }
    if (timed) {
        attempt.full_start = kern_now_ns();
        attempt.mapping_overhead = texture_mapping_observe_stats.bookkeeping_ns;
        texture_address_history_stats.search_ns += attempt.full_start - start;
    }
    return attempt;
}

static void texture_address_history_finish(TextureAddressHistoryAttempt *attempt) {
    if (texture_address_history.timed && attempt->resident && !attempt->compared && texture_address_history_current())
        ++texture_address_history_stats.differs;
}

static int texture_address_history_apply(TextureAddressHistoryAttempt *attempt, const ImageTableRegistration *selected,
                                        VkTextureTableAddressBatch *batch) {
    if (!attempt->resident || !texture_address_history.use || !texture_address_history_current()) return 0;
    const uint64_t start = texture_address_history.timed ? kern_now_ns() : 0;
    VkTextureTableAddressBatch hit = texture_address_history.prior[attempt->index];
    for (unsigned i = attempt->index; i; --i) texture_address_history.prior[i] = texture_address_history.prior[i - 1];
    texture_address_history.prior[0] = *batch;
    hit.descriptor = &selected->descriptor;
    hit.refresh_serial = attempt->serial;
    hit.shared = batch->shared;
    *batch = hit;
    attempt->compared = 1;
    ++texture_address_history_stats.used;
    if (texture_address_history.timed) texture_address_history_stats.record_ns += kern_now_ns() - start;
    return 1;
}

static void texture_address_history_result(TextureAddressHistoryAttempt *attempt, Tex *entry, uint64_t serial,
                                          const VkTextureTableAddressBatch *batch) {
    const int timed = texture_address_history.timed;
    const uint64_t now = timed ? kern_now_ns() : 0;
    const int current = texture_address_history_current();
    if (timed && attempt->resident && current) {
        if (attempt->resident == entry && attempt->serial == serial) {
            ++texture_address_history_stats.agrees;
            const uint64_t elapsed = now - attempt->full_start;
            const uint64_t mapping_overhead = texture_mapping_observe_stats.bookkeeping_ns - attempt->mapping_overhead;
            texture_address_history_stats.agree_full_ns += elapsed > mapping_overhead ? elapsed - mapping_overhead : 0;
        } else ++texture_address_history_stats.differs;
    }
    attempt->compared = 1;
    if (current && batch->descriptor) {
        // The last receipt is about to be replaced by the real full lookup's result.
        for (unsigned i = TEXTURE_ADDRESS_HISTORY_ENTRIES - 1; i; --i)
            texture_address_history.prior[i] = texture_address_history.prior[i - 1];
        texture_address_history.prior[0] = *batch;
        if (texture_address_history.count < TEXTURE_ADDRESS_HISTORY_ENTRIES) ++texture_address_history.count;
    }
    if (timed) texture_address_history_stats.record_ns += kern_now_ns() - now;
}
