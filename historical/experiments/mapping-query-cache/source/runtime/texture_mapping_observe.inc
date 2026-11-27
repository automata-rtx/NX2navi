// Scope is one sampled exact-address journal visit under the texture lock. Always run the real
// mapping query, including its pool lock. The four entries only measure repeated positive inputs.
enum { MAPPING_OBSERVE_ENTRIES = 4 };
static struct {
    VkNativeMapping prior[MAPPING_OBSERVE_ENTRIES];
    uint64_t topology;
    unsigned count, next;
    int reuse, invalid;
} texture_mapping_observe;

static struct {
    uint64_t visits, queries, ready, matches, changed, unstable, query_ns, repeat_ns, bookkeeping_ns, window;
} texture_mapping_observe_stats;

static struct {
    uint64_t visits, queries, hits, invalidated, ready_misses, window;
} texture_mapping_cache_stats;

static void texture_mapping_observe_begin(uint64_t topology) {
    texture_mapping_observe.topology = topology;
    texture_mapping_observe.count = texture_mapping_observe.next = 0;
    texture_mapping_observe.reuse = texture_mapping_observe.invalid = 0;
    ++texture_mapping_observe_stats.visits;
}

static void texture_mapping_observe_end(uint64_t frame) {
    if (!texture_mapping_observe.topology) return;
    texture_mapping_observe.topology = 0;
    if (frame / 60 == texture_mapping_observe_stats.window) return;
    texture_mapping_observe_stats.window = frame / 60;
#define MAPPING_TOTAL(key) (unsigned long long)texture_mapping_observe_stats.key
    rt_log("resource-core address mapping frame=%llu visits=%llu queries=%llu ready=%llu matches=%llu "
           "changed=%llu unstable=%llu query_ns=%llu repeat_ns=%llu bookkeeping_ns=%llu",
           (unsigned long long)frame, MAPPING_TOTAL(visits), MAPPING_TOTAL(queries), MAPPING_TOTAL(ready),
           MAPPING_TOTAL(matches), MAPPING_TOTAL(changed), MAPPING_TOTAL(unstable), MAPPING_TOTAL(query_ns),
           MAPPING_TOTAL(repeat_ns), MAPPING_TOTAL(bookkeeping_ns));
#undef MAPPING_TOTAL
}

static int texture_mapping_same_input(const VkNativeMapping *proof, const tex_t *texture) {
    return texture->pool == proof->virtual_pool && texture->pool_flags == proof->virtual_flags &&
        texture->off >= 0 && (uint64_t)texture->off == proof->virtual_offset &&
        (uintptr_t)texture->mem == proof->interval.address && texture->L.size == proof->interval.range.size &&
        texture->serial > proof->texture_serial_cut;
}

static int texture_mapping_same_result(const VkNativeMapping *a, const VkNativeMapping *b) {
    return vk_native_mapping_equal(a, b) && a->texture_serial_cut == b->texture_serial_cut &&
        a->virtual_pool == b->virtual_pool && a->virtual_flags == b->virtual_flags && a->virtual_offset == b->virtual_offset &&
        a->physical_pool == b->physical_pool && a->physical_flags == b->physical_flags &&
        a->pool_memory == b->pool_memory && a->pool_offset == b->pool_offset && a->pool_size == b->pool_size;
}

static void texture_mapping_remember(const VkNativeMapping *mapping) {
    texture_mapping_observe.prior[texture_mapping_observe.next] = *mapping;
    texture_mapping_observe.next = (texture_mapping_observe.next + 1) % MAPPING_OBSERVE_ENTRIES;
    if (texture_mapping_observe.count < MAPPING_OBSERVE_ENTRIES) ++texture_mapping_observe.count;
}

int vk_texture_table_mapping_cache_begin(void) {
    if (texture_mapping_observe.topology) return 0;
    const uint64_t topology = vk_native_effect_topology();
    if (!topology || topology == UINT64_MAX) return 0;
    texture_mapping_observe.topology = topology;
    texture_mapping_observe.count = texture_mapping_observe.next = 0;
    texture_mapping_observe.reuse = 1;
    texture_mapping_observe.invalid = 0;
    if (route_cadence_on) ++texture_mapping_cache_stats.visits;
    return 1;
}

void vk_texture_table_mapping_cache_end(void) {
    texture_mapping_observe.topology = 0;
    if (!route_cadence_on) return;
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (frame / 60 == texture_mapping_cache_stats.window) return;
    texture_mapping_cache_stats.window = frame / 60;
    rt_log("resource-core address mapping cache frame=%llu visits=%llu queries=%llu hits=%llu invalidated=%llu ready_misses=%llu",
           (unsigned long long)frame, (unsigned long long)texture_mapping_cache_stats.visits,
           (unsigned long long)texture_mapping_cache_stats.queries, (unsigned long long)texture_mapping_cache_stats.hits,
           (unsigned long long)texture_mapping_cache_stats.invalidated, (unsigned long long)texture_mapping_cache_stats.ready_misses);
}

static __attribute__((noinline)) int texture_mapping_capture_cached(const tex_t *texture, VkNativeMapping *result) {
    if (route_cadence_on) ++texture_mapping_cache_stats.queries;
    if (texture_mapping_observe.invalid) return vk_native_mapping_capture(texture, result);
    const uint64_t topology = texture_mapping_observe.topology;
    for (unsigned i = 0; i < texture_mapping_observe.count; ++i) {
        const VkNativeMapping *prior = &texture_mapping_observe.prior[i];
        if (!texture_mapping_same_input(prior, texture)) continue;
        // Take the same pool shared lock as the real query. Comparing the atomic stamp alone
        // could run in the middle of an exclusive writer's update, before it publishes the stamp.
        if (vk_native_effect_topology_current(topology)) {
            *result = *prior;
            if (route_cadence_on) ++texture_mapping_cache_stats.hits;
            return 1;
        }
        texture_mapping_observe.invalid = 1;
        break;
    }
    const int before = !texture_mapping_observe.invalid && topology == vk_native_effect_topology();
    const int ready = vk_native_mapping_capture(texture, result);
    if (route_cadence_on && ready) ++texture_mapping_cache_stats.ready_misses;
    if (!before || topology != vk_native_effect_topology()) {
        texture_mapping_observe.invalid = 1;
        if (route_cadence_on) ++texture_mapping_cache_stats.invalidated;
    } else if (ready) texture_mapping_remember(result);
    return ready;
}

static __attribute__((noinline)) int texture_mapping_capture_observed(const tex_t *texture, VkNativeMapping *result) {
    const uint64_t start = kern_now_ns();
    const int stable_before = texture_mapping_observe.topology == vk_native_effect_topology();
    const VkNativeMapping *prior = NULL;
    for (unsigned i = 0; stable_before && i < texture_mapping_observe.count; ++i) {
        const VkNativeMapping *entry = &texture_mapping_observe.prior[i];
        if (texture_mapping_same_input(entry, texture)) { prior = entry; break; }
    }
    const uint64_t query = kern_now_ns();
    const int ready = vk_native_mapping_capture(texture, result);
    const uint64_t end = kern_now_ns();
    ++texture_mapping_observe_stats.queries;
    texture_mapping_observe_stats.ready += ready != 0;
    texture_mapping_observe_stats.query_ns += end - query;
    if (!stable_before || texture_mapping_observe.topology != vk_native_effect_topology()) {
        ++texture_mapping_observe_stats.unstable;
        texture_mapping_observe.count = texture_mapping_observe.next = 0;
    } else if (prior) {
        if (ready && texture_mapping_same_result(prior, result)) {
            ++texture_mapping_observe_stats.matches;
            texture_mapping_observe_stats.repeat_ns += end - query;
        } else ++texture_mapping_observe_stats.changed;
    } else if (ready) texture_mapping_remember(result);
    texture_mapping_observe_stats.bookkeeping_ns += query - start + kern_now_ns() - end;
    return ready;
}

static inline int texture_mapping_capture(const tex_t *texture, VkNativeMapping *result) {
    if (!texture_mapping_observe.topology) return vk_native_mapping_capture(texture, result);
    if (texture_mapping_observe.reuse) return texture_mapping_capture_cached(texture, result);
    return texture_mapping_capture_observed(texture, result);
}
