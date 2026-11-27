#include <assert.h>
#include <stdio.h>
#define RC_REGISTRY_SINGLE_THREADED 1
#include "registry_variant.c"

static RcRegistryPosition cut(uint64_t ordinal) {
    return (RcRegistryPosition){3, ordinal};
}

static RcSourceRange guest(uint64_t offset, uint64_t size) {
    return (RcSourceRange){RC_GUEST_COMPATIBILITY_BACKING, offset, size};
}

static void check(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){128, 128, 8});
    assert(r);
    const RcSourceRange range = guest(0x27000, 64);
    RcRegistryWrite future, active, guard;
    assert(rc_registry_write_begin_at(r, guest(0x28000, 64), RC_REGISTRY_BUFFER, cut(7), &future) == RC_REGISTRY_OK);
    assert(rc_registry_write_guard_begin_at(r, RC_REGISTRY_BUFFER, cut(3), &guard) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(r, cut(12)) == RC_REGISTRY_OK);
    assert(rc_registry_read_range_at(r, range, cut(4)) == RC_REGISTRY_OK);
    assert(rc_registry_read_range_at(r, range, cut(4)) == RC_REGISTRY_OK);
    const RcSourceRange future_range = guest(0x28000, 64);
    assert(rc_registry_read_range_at(r, future_range, cut(4)) == RC_REGISTRY_OK);
    assert(rc_registry_read_range_at(r, future_range, cut(8)) == RC_REGISTRY_BLOCKED);
    assert(rc_registry_read_range_at(r, (RcSourceRange){2, range.offset, range.size}, cut(4)) == RC_REGISTRY_BLOCKED);
    RcSourceRange watched[2] = {0};
    RcRegistryReadCohort cohort = {.ranges = watched, .capacity = 2};
    assert(rc_registry_read_cohort_begin(r, cut(4), &cohort));
    assert(rc_registry_read_range_at(r, range, cut(4)) == RC_REGISTRY_OK);
    assert(cohort.count == 1 && rc_range_equal(watched[0], range));
    assert(rc_registry_write_begin(r, range, RC_REGISTRY_BUFFER, &active) == RC_REGISTRY_OK);
    assert(rc_registry_read_range_at(r, range, cut(4)) == RC_REGISTRY_BLOCKED);
    assert(rc_registry_write_cancel(r, active) == RC_REGISTRY_OK);
    assert(rc_registry_read_range_at(r, range, cut(4)) == RC_REGISTRY_OK);
    assert(!rc_registry_read_cohort_end(&cohort, NULL));
    assert(rc_registry_write_begin(r, guest(0x26000, 64), RC_REGISTRY_BUFFER, &active) == RC_REGISTRY_OK);
    assert(rc_registry_read_range_at(r, range, cut(4)) == RC_REGISTRY_OK);
    assert(rc_registry_write_expand(r, active, range) == RC_REGISTRY_OK);
    assert(rc_registry_read_range_at(r, range, cut(4)) == RC_REGISTRY_BLOCKED);
    assert(rc_registry_write_submit(r, active, 2) == RC_REGISTRY_OK);
    assert(rc_registry_write_complete(r, active, 0) == RC_REGISTRY_OK);
    assert(rc_registry_read_range_at(r, range, cut(4)) == RC_REGISTRY_BLOCKED);
    assert(rc_registry_reconcile_cpu(r, range) == RC_REGISTRY_OK);
    assert(rc_registry_read_range_at(r, range, cut(4)) == RC_REGISTRY_OK);
    assert(rc_registry_read_range_at(r, range, cut(13)) == RC_REGISTRY_BLOCKED);
    assert(rc_registry_handoff_through(r, cut(4)) == RC_REGISTRY_OK);
    assert(rc_registry_read_range_at(r, range, cut(4)) == RC_REGISTRY_BLOCKED);
    rc_registry_fail_closed(r);
    assert(rc_registry_read_range_at(r, range, cut(4)) == RC_REGISTRY_BLOCKED);
    rc_registry_destroy(r);
}

static uint64_t ticks(void) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (uint64_t)now.QuadPart;
}

static uint32_t random_bits(uint32_t *seed) {
    *seed = *seed * 1664525u + 1013904223u;
    return *seed;
}

static void benchmark(const char *topology, unsigned occupancy, unsigned repeat, unsigned reads_per_edit,
                      const RcSourceRange extents[4]) {
    static const unsigned writes = 35000;
    RcRegistry *r = rc_registry_create((RcRegistryConfig){occupancy + 128, occupancy + 128, 8});
    assert(r);
    const int dense = !strcmp(topology, "dense");
    const int foreign = !strcmp(topology, "foreign");
    const uint64_t base = extents[0].offset & ~UINT64_C(0x3fffffff);
    uint32_t seed = 0xba3e965u;
    for (uint32_t i = 1; i <= occupancy; ++i) {
        uint64_t backing = i % 5 < 3 ? 1 : 2 + i % 49;
        uint64_t start = base + ((uint64_t)(random_bits(&seed) >> 12) << 12);
        uint64_t size = i % 16 == 0 ? 128 * 1024 : 4096;
        if (dense && backing == 1 && i % 41 == 0)
            start = extents[i % 4].offset - (random_bits(&seed) % 1024);
        Writer *writer = &r->writers[i];
        writer->interval = (Interval){.range = {backing, start, size}, .order = i, .priority = mixed(i)};
        writer->state = i % 6 ? WRITE_PENDING : WRITE_FOREIGN;
        writer->position = cut(i % 8 ? 3 : 800);
        if (foreign && backing == 1 && i % 19 == 0) {
            writer->state = WRITE_FOREIGN;
            writer->interval.range = guest(extents[i % 4].offset - 4096, 8192);
            writer->foreign_coverage = calloc(1, sizeof(ForeignCoverage) + 2 * sizeof(ForeignSpan));
            assert(writer->foreign_coverage);
            writer->foreign_coverage->count = 2;
            writer->foreign_coverage->spans[0] = (ForeignSpan){10, 16, 1};
            writer->foreign_coverage->spans[1] = (ForeignSpan){8180, 8188, 1};
        }
        r->authority.root = insert_node(&r->authority, r->authority.root, i);
    }
    r->declared = cut(1000);
    uint64_t blocked = 0;
    uint32_t request = 0;
    const uint64_t start = ticks();
    for (unsigned op = 0; op < writes; ++op) {
        const uint32_t i = 1 + (random_bits(&seed) >> 5) % occupancy;
        Writer *writer = &r->writers[i];
        if (!writer->foreign_coverage) {
            r->authority.root = erase_node(&r->authority, r->authority.root, i);
            Interval *interval = &writer->interval;
            interval->range.offset = base + ((uint64_t)(random_bits(&seed) >> 12) << 12);
            interval->left = interval->right = 0;
            r->authority.root = insert_node(&r->authority, r->authority.root, i);
        }
        authority_changed(r, writer->interval.range);
        for (unsigned j = 0; j < reads_per_edit; ++j) {
            if (!j || (random_bits(&seed) >> 16) % 100 >= repeat)
                request = (request + 1) % 4;
            blocked += rc_registry_read_range_at(r, extents[request], cut(4 + 2 * (op % 100))) == RC_REGISTRY_BLOCKED;
        }
    }
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    printf("%llu %llu %.6f\n", (unsigned long long)blocked, (unsigned long long)r->stats.overlap_visits,
           1000.0 * (ticks() - start) / frequency.QuadPart);
    for (unsigned i = 1; i <= occupancy; ++i) {
        free(r->writers[i].foreign_coverage);
        r->writers[i].foreign_coverage = NULL;
    }
    rc_registry_destroy(r);
}

int main(int argc, char **argv) {
    if (argc == 1) {
        check();
        return 0;
    }
    assert(argc == 13);
    RcSourceRange extents[4];
    for (unsigned i = 0; i < 4; ++i)
        extents[i] = guest(strtoull(argv[5 + i * 2], NULL, 10), strtoull(argv[6 + i * 2], NULL, 10));
    benchmark(argv[1], strtoul(argv[2], NULL, 10), strtoul(argv[3], NULL, 10),
              strtoul(argv[4], NULL, 10), extents);
    return 0;
}
