// Observe the existing authorization and normal arena adoption. The recorded descriptor
// always comes from the real resolver. Same capture and region name immutable arena bytes.
typedef struct {
    VkUsnapLease lease;
    VkDescriptorBufferInfo descriptor;
    RcRegistryPosition at;
    uint64_t owner, authority, ordered, mapping, protection, observed_bytes, scope;
} UboCaptureWitness;

typedef struct {
    uint64_t frame, checks, allowed, adopted, collisions, same_cut, forward, previous_owner;
    uint64_t stable_authority, stable_ordered, stable_watermarks, stable_both, stable_same_cut, raced, unknown_bytes;
    uint64_t checked_ns, same_cut_ns, forward_ns, stable_both_ns;
} UboCaptureTotals;

static _Thread_local UboCaptureWitness ubo_capture_last[128];
static _Thread_local UboCaptureTotals ubo_capture_totals;

static unsigned ubo_capture_bucket(const VkUsnapLease *lease, RcRegistryPosition at) {
    uint64_t hash = lease->addr ^ lease->size * UINT64_C(0xbf58476d1ce4e5b9) ^
        lease->capture * UINT64_C(0x94d049bb133111eb) ^ at.scene;
    hash ^= hash >> 30;
    hash *= UINT64_C(0xbf58476d1ce4e5b9);
    hash ^= hash >> 27;
    // Select a cohort of extents, so later reads of the same captured bytes stay in the sample.
    return hash >> 57 ? 128 : (unsigned)(hash & 127);
}

static int ubo_capture_same_extent(const UboCaptureWitness *a, const UboCaptureWitness *b) {
    return a->at.scene == b->at.scene && a->lease.capture == b->lease.capture && a->lease.region == b->lease.region &&
        a->lease.addr == b->lease.addr && a->lease.size == b->lease.size && a->lease.align == b->lease.align &&
        a->descriptor.buffer == b->descriptor.buffer && a->descriptor.offset == b->descriptor.offset &&
        a->descriptor.range == b->descriptor.range;
}

static void ubo_capture_report(uint64_t frame) {
    UboCaptureTotals *totals = &ubo_capture_totals;
    if (totals->frame / 60 == frame / 60) return;
    if (totals->checks) {
        rt_log("resource-core UBO capture shadow frame=%llu checks=%llu allowed=%llu adopted=%llu collisions=%llu "
               "same_cut=%llu forward=%llu previous_owner=%llu stable_authority=%llu stable_ordered=%llu "
               "stable_watermarks=%llu stable_both=%llu stable_same_cut=%llu raced=%llu unknown_bytes=%llu "
               "checked_ns=%llu same_cut_ns=%llu forward_ns=%llu stable_both_ns=%llu",
            (unsigned long long)frame, (unsigned long long)totals->checks,
            (unsigned long long)totals->allowed, (unsigned long long)totals->adopted,
            (unsigned long long)totals->collisions, (unsigned long long)totals->same_cut,
            (unsigned long long)totals->forward, (unsigned long long)totals->previous_owner,
            (unsigned long long)totals->stable_authority, (unsigned long long)totals->stable_ordered,
            (unsigned long long)totals->stable_watermarks, (unsigned long long)totals->stable_both,
            (unsigned long long)totals->stable_same_cut, (unsigned long long)totals->raced,
            (unsigned long long)totals->unknown_bytes, (unsigned long long)totals->checked_ns,
            (unsigned long long)totals->same_cut_ns, (unsigned long long)totals->forward_ns,
            (unsigned long long)totals->stable_both_ns);
    }
    *totals = (UboCaptureTotals){.frame = frame};
}

static void ubo_capture_observe(unsigned bucket, const UboCaptureWitness *read, uint64_t elapsed) {
    UboCaptureTotals *totals = &ubo_capture_totals;
    ++totals->adopted;
    UboCaptureWitness *last = &ubo_capture_last[bucket];
    if (last->owner && ubo_capture_same_extent(last, read)) {
        const int authority_equal = last->authority && last->authority == read->authority;
        if (last->owner != read->owner) ++totals->previous_owner;
        else if (last->at.ordinal == read->at.ordinal) {
            ++totals->same_cut;
            totals->same_cut_ns += elapsed;
            totals->stable_same_cut += authority_equal;
        } else if (last->at.ordinal < read->at.ordinal) {
            ++totals->forward;
            totals->forward_ns += elapsed;
            totals->stable_authority += authority_equal;
            totals->stable_ordered += last->ordered && last->ordered == read->ordered;
            totals->unknown_bytes += !last->observed_bytes || !read->observed_bytes;
            // These are live guest tracker watermarks, independent of the immutable capture.
            const int watermarks_equal = last->mapping && last->mapping == read->mapping &&
                last->protection && last->protection == read->protection && last->observed_bytes &&
                last->observed_bytes == read->observed_bytes && last->scope == read->scope;
            totals->stable_watermarks += watermarks_equal;
            if (authority_equal && watermarks_equal) {
                ++totals->stable_both;
                totals->stable_both_ns += elapsed;
            }
        }
    } else if (last->owner && last->at.scene == read->at.scene) ++totals->collisions;
    *last = *read;
}
