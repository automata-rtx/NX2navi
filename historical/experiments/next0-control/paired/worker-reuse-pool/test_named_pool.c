#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <assert.h>
#include <stdio.h>
#include "fresh_deps.h"
#include "named_pool_worker_reuse_key.h"

static NamedPoolReuseKey make_key(void) {
    return (NamedPoolReuseKey){
        .epoch = {2, 3, 4, 5, 6, 7, 8, 9}, .fence = 11, .scene = 11, .ordinal = 23,
        .next_scene = 11, .next_ordinal = 45, .projection = 1, .observation = 2,
        .pool = 31, .authored = 32, .generation = 33, .image_cursor = 38, .image_lineage = 36,
        .sampler_pool = 80, .sampler_version = 81, .sampler_policy = 82,
        .root = 37, .kinds = 12, .texture_epoch = 43
    };
}

static void certificates(void) {
    const NamedPoolReuseKey sealed = make_key();
    NamedPoolReuseKey live = sealed;
    live.ordinal += 3;
    assert(named_pool_key_matches(&sealed, &live));
    live.epoch.authority++;
    live.epoch.schedule++;
    assert(named_pool_key_matches(&sealed, &live));
    assert(!named_pool_epoch_equal(sealed.epoch, live.epoch));
    live = sealed;
#define REFUSE(field) do { live.field++; assert(!named_pool_key_matches(&sealed, &live)); live = sealed; } while (0)
    REFUSE(root);
    REFUSE(kinds);
    REFUSE(generation);
    REFUSE(image_cursor);
    REFUSE(image_lineage);
    REFUSE(sampler_pool);
    REFUSE(sampler_version);
    REFUSE(sampler_policy);
    REFUSE(texture_epoch);
    REFUSE(observation);
    REFUSE(fence);
    REFUSE(scene);
    REFUSE(authored);
    REFUSE(pool);
    REFUSE(projection);
    REFUSE(epoch.bytes);
    REFUSE(epoch.images);
    REFUSE(epoch.mapping);
    REFUSE(epoch.protection);
    REFUSE(epoch.topology);
#undef REFUSE
    live.ordinal = sealed.ordinal - 1;
    assert(!named_pool_key_matches(&sealed, &live));
    live.ordinal = sealed.next_ordinal;
    assert(!named_pool_key_matches(&sealed, &live));

    live = sealed;
    live.epoch.authority = 0;
    assert(!named_pool_epoch_equal(sealed.epoch, live.epoch));
}

static void actual_range_index(void) {
    FreshDeps *watch = fresh_deps_create_start_indexed(32, 12);
    assert(watch);
    const uint32_t a = fresh_deps_add(watch, 1, 0x4000, 30);
    const uint32_t b = fresh_deps_add(watch, 2, 0x6ff0, 34);
    assert(a && b);
    fresh_deps_clean(watch, a);
    fresh_deps_clean(watch, b);
    assert(!fresh_deps_any_overlap(watch, 0x401e, 0x100));
    assert(fresh_deps_any_overlap(watch, 0x401d, 1));
    assert(fresh_deps_any_overlap(watch, 0x700c, 2));
    assert(!fresh_deps_any_overlap(watch, 0x7012, 1));
    assert(fresh_deps_any_overlap(watch, UINT64_MAX - 7, 8));
    assert(!fresh_deps_dirty_count(watch)); // read-only query does not consume or manufacture freshness events.
    fresh_deps_mark_range(watch, 0x2100, 0x200);
    assert(!fresh_deps_dirty_count(watch)); // Canonical watch reconciliation of a disjoint writer.
    fresh_deps_mark_range(watch, 0x700c, 1);
    assert(fresh_deps_dirty_count(watch) == 1 && fresh_deps_dirty(watch, b));
    fresh_deps_remove(watch, b);
    assert(!fresh_deps_any_overlap(watch, 0x700c, 2));
    fresh_deps_destroy(watch);
}

static volatile unsigned result;

static __attribute__((noinline)) int match_once(const NamedPoolReuseKey *sealed, const NamedPoolReuseKey *live) {
    return named_pool_key_matches(sealed, live);
}

static __attribute__((noinline)) unsigned watch_and_plan(const FreshDeps *watch, const uint64_t *dirty, unsigned words,
                                                         uint64_t address) {
    unsigned count = fresh_deps_any_overlap(watch, address, 64);
    for (unsigned i = 0; i < words; ++i)
        count += __builtin_popcountll(dirty[i]);
    for (unsigned i = 0; i < words; ++i)
        if (dirty[i]) count += 1;
    return count;
}

static uint64_t clock_now(void) {
    LARGE_INTEGER ticks;
    QueryPerformanceCounter(&ticks);
    return (uint64_t)ticks.QuadPart;
}

static void guard_cost(void) {
    LARGE_INTEGER frequency;
    assert(QueryPerformanceFrequency(&frequency));
    FreshDeps *watch = fresh_deps_create_start_indexed(128, 12);
    assert(watch);
    for (unsigned i = 0; i < 32768; ++i) {
        const uint32_t row = fresh_deps_add(watch, i + 1, 4096 + i * 8, 4);
        assert(row);
        fresh_deps_clean(watch, row);
    }
    const NamedPoolReuseKey sealed = make_key();
    NamedPoolReuseKey live = sealed;
    uint64_t bitmap[512] = {0};
    uint64_t begin = clock_now();
    enum { trials = 200000 };
    for (uint32_t i = 0; i < trials; ++i) {
        live.ordinal = sealed.ordinal + (i & 7);
        result += match_once(&sealed, &live);
    }
    uint64_t end = clock_now();
    const double scale = 1e9 / frequency.QuadPart / trials;
    const double hit = (end - begin) * scale;
    live.generation++;
    begin = clock_now();
    for (uint32_t i = 0; i < trials; ++i) {
        live.ordinal = sealed.ordinal + (i & 7);
        result += match_once(&sealed, &live);
    }
    end = clock_now();
    const double miss = (end - begin) * scale;
    begin = clock_now();
    for (uint32_t i = 0; i < trials; ++i)
        result += fresh_deps_any_overlap(watch, 400000 + (i & 511), 64);
    end = clock_now();
    const double disjoint = (end - begin) * scale;
    begin = clock_now();
    for (uint32_t i = 0; i < trials; ++i)
        result += watch_and_plan(watch, bitmap, 512, 400000 + (i & 511));
    end = clock_now();
    printf("Headless ns/iteration, exact-key hit %.2f, identity miss %.2f, disjoint range %.2f, representative empty 512-word planning loops plus disjoint range %.2f\n",
           hit, miss, disjoint, (end - begin) * scale);
    fresh_deps_destroy(watch);
}

int main(void) {
    certificates();
    actual_range_index();
    guard_cost();
    puts("Root, sampler, range reconciliation, publication invalidation and deadline checks passed");
}
