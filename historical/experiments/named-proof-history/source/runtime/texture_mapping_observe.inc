// Scope is one sampled exact-address journal visit under the texture lock. Always run the real
// mapping query, including its pool lock. The four entries only measure repeated positive inputs.
enum { MAPPING_OBSERVE_ENTRIES = 4 };
static struct {
    VkNativeMapping prior[MAPPING_OBSERVE_ENTRIES];
    uint64_t topology;
    unsigned count, next;
} texture_mapping_observe;

static struct {
    uint64_t visits, queries, ready, matches, changed, unstable, query_ns, repeat_ns, bookkeeping_ns, window;
} texture_mapping_observe_stats;

static void texture_mapping_observe_begin(uint64_t topology) {
    texture_mapping_observe.topology = topology;
    texture_mapping_observe.count = texture_mapping_observe.next = 0;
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
    } else if (ready) {
        texture_mapping_observe.prior[texture_mapping_observe.next] = *result;
        texture_mapping_observe.next = (texture_mapping_observe.next + 1) % MAPPING_OBSERVE_ENTRIES;
        if (texture_mapping_observe.count < MAPPING_OBSERVE_ENTRIES) ++texture_mapping_observe.count;
    }
    texture_mapping_observe_stats.bookkeeping_ns += query - start + kern_now_ns() - end;
    return ready;
}

static inline int texture_mapping_capture(const tex_t *texture, VkNativeMapping *result) {
    return texture_mapping_observe.topology ? texture_mapping_capture_observed(texture, result) :
        vk_native_mapping_capture(texture, result);
}
