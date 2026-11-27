#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#define RC_REGISTRY_SINGLE_THREADED 1
#include "registry_variant.c"

static uint64_t now(void) {
    LARGE_INTEGER time;
    QueryPerformanceCounter(&time);
    return (uint64_t)time.QuadPart;
}

static uint32_t next(uint32_t *seed) {
    *seed = *seed * 1664525u + 1013904223u;
    return *seed;
}

static RcSourceRange range(uint64_t backing, uint64_t start, uint64_t size) {
    return (RcSourceRange){backing, start, size};
}
static RcRegistryPosition pos(uint64_t ordinal) { return (RcRegistryPosition){3, ordinal}; }

typedef struct { uint32_t seen[512], count, stop; } Seen;
static int collect_writer(RcRegistry *r, uint32_t index, void *opaque) {
    (void)r;
    Seen *s = opaque;
    assert(s->count < 512);
    s->seen[s->count++] = index;
    return s->stop && s->count == s->stop;
}

static void compare_visit_order(RcRegistry *r, const uint32_t *sorted, uint32_t count, RcSourceRange query,
                                uint32_t stop) {
    Seen ref = {.stop = stop}, got = {.stop = stop};
    int stopped = 0;
    if (query.backing != RC_GUEST_COMPATIBILITY_BACKING)
        for (uint32_t i = r->guards; i && !stopped; i = r->writers[i].guard_next)
            stopped = collect_writer(r, i, &ref);
    for (uint32_t i = 0; i < count && !stopped; ++i)
        if (writer_overlaps(&r->writers[sorted[i]], query)) stopped = collect_writer(r, sorted[i], &ref);
    assert(authority_overlaps(r, query, collect_writer, &got) == stopped);
    assert(ref.count == got.count && !memcmp(ref.seen, got.seen, ref.count * sizeof ref.seen[0]));
}

static void differentials(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){512, 512, 8});
    assert(r);
    RcRegistryWrite earlier, future, guard;
    assert(rc_registry_write_begin_at(r, range(1, 100, 20), RC_REGISTRY_BUFFER, pos(3), &earlier) == RC_REGISTRY_OK);
    assert(rc_registry_write_begin_at(r, range(1, 200, 20), RC_REGISTRY_BUFFER, pos(5), &future) == RC_REGISTRY_OK);
    assert(rc_registry_write_guard_begin_at(r, RC_REGISTRY_BUFFER, pos(9), &guard) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(r, pos(60)) == RC_REGISTRY_OK);
    assert(rc_registry_read_range_at(r, range(1, 100, 20), pos(4)) == RC_REGISTRY_BLOCKED);
    assert(rc_registry_read_range_at(r, range(1, 200, 20), pos(4)) == RC_REGISTRY_OK);
    assert(rc_registry_read_range_at(r, range(1, 200, 20), pos(6)) == RC_REGISTRY_BLOCKED);
    assert(rc_registry_read_range_at(r, range(7, 200, 20), pos(6)) == RC_REGISTRY_OK);
    assert(rc_registry_read_range_at(r, range(7, 200, 20), pos(10)) == RC_REGISTRY_BLOCKED);
    assert(rc_registry_read_range_at(r, range(1, 220, 20), pos(10)) == RC_REGISTRY_OK);
    rc_registry_destroy(r);

    r = rc_registry_create((RcRegistryConfig){512, 512, 8});
    assert(r);
    uint32_t sorted[257], count = 0, rng = 0xba3e965u;
    for (unsigned i = 1; i <= 256; ++i) {
        Writer *w = &r->writers[i];
        RcSourceRange x = range(1 + (next(&rng) >> 29), (next(&rng) >> 12) % 4096, 1 + (next(&rng) >> 26));
        w->interval = (Interval){.range = x, .order = i, .priority = mixed(i)};
        r->authority.root = insert_node(&r->authority, r->authority.root, i);
        uint32_t j = count++;
        while (j && before(&w->interval, &r->writers[sorted[j-1]].interval)) {
            sorted[j] = sorted[j - 1];
            --j;
        }
        sorted[j] = i;
    }
    // A foreign writer carries a wider hull around two exact spans.
    Writer *w = &r->writers[257];
    w->interval = (Interval){.range = range(19, 5000, 100), .order = 257, .priority = mixed(257)};
    w->foreign_coverage = calloc(1, sizeof(ForeignCoverage) + 2 * sizeof(ForeignSpan));
    assert(w->foreign_coverage);
    w->foreign_coverage->count = 2;
    w->foreign_coverage->spans[0] = (ForeignSpan){5500, 5510, 1};
    w->foreign_coverage->spans[1] = (ForeignSpan){5560, 5570, 1};
    w->foreign_address = 5500;
    r->authority.root = insert_node(&r->authority, r->authority.root, 257);
    sorted[count++] = 257;
    compare_visit_order(r, sorted, count, range(19, 5010, 50), 0);
    compare_visit_order(r, sorted, count, range(19, 5069, 2), 1);
    for (unsigned n = 0; n < 32000; ++n) {
        RcSourceRange q = range(1 + (next(&rng) >> 28), (next(&rng) >> 12) % 4600, 1 + (next(&rng) >> 25));
        compare_visit_order(r, sorted, count, q, n % 5);
        if (count > 12 && n % 257 == 0) {
            const uint32_t j = (next(&rng) >> 4) % count;
            r->authority.root = erase_node(&r->authority, r->authority.root, sorted[j]);
            memmove(sorted + j, sorted + j + 1, (--count - j) * sizeof sorted[0]);
        }
    }
    free(w->foreign_coverage);
    w->foreign_coverage = NULL;
    rc_registry_destroy(r);
}

enum { QUERIES = 32768, PASSES = 12, MUTATIONS = 65536 };
static RcSourceRange queries[QUERIES];
static RcRegistryPosition positions[QUERIES];

static uint64_t space_base(uint64_t backing, int split) {
    const uint64_t guest = UINT64_C(0x1200000000);
    return backing == 1 || !split ? guest : split < 0 ? 0 : 2 * guest;
}

static void benchmark(const char *shape, uint32_t writers, unsigned backing_classes, int split, int high_tail) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){writers + 128, writers + 128, 8});
    assert(r);
    uint32_t seed = 0x72ce8e71u;
    for (uint32_t i = 1; i <= writers; ++i) {
        unsigned band = next(&seed) >> 28;
        uint64_t backing = backing_classes > 1 && band >= 10 ? 3 + (next(&seed) >> 25) % backing_classes : 1;
        uint64_t start = space_base(backing, split) + ((uint64_t)(next(&seed) >> 7) << 10);
        uint64_t size = band == 0 ? 16 << 20 : band < 5 ? 128 << 10 : 4 << 10;
        Writer *w = &r->writers[i];
        w->interval = (Interval){.range = range(backing, start, size), .order = i, .priority = mixed(i)};
        w->state = WRITE_PENDING;
        w->position = pos(7 + i % 1000);
        r->authority.root = insert_node(&r->authority, r->authority.root, i);
    }
    for (uint32_t k = 0; k < QUERIES; ++k) {
        uint64_t off = (uint64_t)(next(&seed) >> 7) << 10;
        const int toward_high_end = high_tail && k % 16 == 0;
        if (toward_high_end) off += UINT64_C(41) << 30;
        uint64_t backing = backing_classes > 1 && k % 8 == 0 ? 3 + (next(&seed) >> 25) % backing_classes : 1;
        queries[k] = range(backing, space_base(backing, split) + off, 64 + (next(&seed) >> 25));
        positions[k] = pos(5 + (next(&seed) >> 12) % 950);
    }
    r->declared = pos(2000);
    r->stats.overlap_visits = 0;
    uint64_t blocked = 0, q0 = now();
    for (unsigned pass = 0; pass < PASSES; ++pass)
        for (unsigned i = 0; i < QUERIES; ++i)
            blocked += rc_registry_read_range_at(r, queries[i], positions[i]) == RC_REGISTRY_BLOCKED;
    const uint64_t query_ticks = now() - q0, visits = r->stats.overlap_visits;
    q0 = now();
    for (unsigned n = 0; n < MUTATIONS; ++n) {
        const uint32_t i = 1 + (next(&seed) >> 9) % writers;
        r->authority.root = erase_node(&r->authority, r->authority.root, i);
        Interval *v = &r->writers[i].interval;
        v->left = v->right = 0;
        v->range.offset = space_base(v->range.backing, split) + ((uint64_t)(next(&seed) >> 7) << 10);
        r->authority.root = insert_node(&r->authority, r->authority.root, i);
    }
    const uint64_t mutate_ticks = now() - q0;
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    printf("%s %" PRIu64 " %" PRIu64 " %.4f %.4f\n", shape, blocked, visits,
        query_ticks * 1000.0 / freq.QuadPart, mutate_ticks * 1000.0 / freq.QuadPart);
    rc_registry_destroy(r);
}
int main(void) {
    differentials();
    benchmark("field_writers", 3434, 48, 0, 1);
    benchmark("kokiri_writers", 3106, 32, 0, 1);
    benchmark("guest_only", 3434, 1, 0, 1);
    benchmark("field_records_scale", 12624, 48, 0, 1);
    benchmark("relative_backing_no_far_queries", 3434, 48, -1, 0);
    benchmark("unrelated_high_backing", 3434, 48, 1, 0);
    return 0;
}
