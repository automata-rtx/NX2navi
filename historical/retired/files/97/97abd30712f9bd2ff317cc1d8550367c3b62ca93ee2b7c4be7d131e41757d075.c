#include <assert.h>
#include <stdio.h>
#include <time.h>
#define RC_BACKING_SINGLE_THREADED 1
#include "runtime/resource_core_backing.c"
#define OK(call) assert((call) == RC_BACKING_OK)

static unsigned snapshot(RcBackingStore *store, RcBackingMapId map, uint64_t addr, uint64_t bytes,
                         RcInterval *old, RcBackingIntervalHint *hints, unsigned cap) {
    unsigned count;
    OK(rc_backing_map_intervals_hinted(store, map, addr, bytes, old, hints, cap, &count));
    return count;
}

static void compare(RcBackingStore *store, RcBackingMapId map, const RcInterval *old,
                    const RcBackingIntervalHint *hint, unsigned count, uint64_t addr, uint64_t bytes, int expected) {
    assert(rc_backing_map_intervals_current(store, map, old, count, addr, bytes) == expected);
    assert(rc_backing_map_intervals_current_hinted(store, map, old, hint, count, addr, bytes, 1) == expected);
}

int main(void) {
    RcBackingStore *store = rc_backing_store_create((RcBackingConfig){32, 4, 8192, 8, 32});
    RcBackingId backing, different;
    RcBackingMapId map, alias, reused, imported;
    RcInterval old[8], other[8], current[8];
    RcBackingIntervalHint hints[8], other_hints[8], current_hints[8];
    OK(rc_backing_create(store, 16384, 1, &backing));
    OK(rc_backing_create(store, 512, 2, &different));
    OK(rc_backing_map_create(store, 100, 16384, &map));
    OK(rc_backing_map_create(store, 100, 16384, &alias));
    OK(rc_backing_map_replace(store, map, 100, 512, backing, 0));
    OK(rc_backing_map_replace(store, alias, 100, 512, backing, 0));
    unsigned count = snapshot(store, map, 100, 600, old, hints, 8);
    unsigned other_count = snapshot(store, alias, 100, 600, other, other_hints, 8);
    assert(count == 2 && other_count == count && hints[0].slot != other_hints[0].slot);
    compare(store, map, old, hints, count, 120, 20, 1);
    compare(store, map, other, other_hints, other_count, 120, 20, 0);  // same backing, offset and slots in another map
    compare(store, map, old, other_hints, count, 120, 20, 1);         // mismatched hints must fall back
    compare(store, map, old, hints, count, 620, 20, 1);               // hole validation remains exact
    OK(rc_backing_map_replace(store, map, 200, 100, different, 0));
    compare(store, map, old, hints, count, 120, 20, 1);               // unchanged left fragment
    compare(store, map, old, hints, count, 400, 20, 1);               // unchanged right fragment, index moved
    compare(store, map, old, hints, count, 200, 20, 0);               // replacement in middle
    compare(store, map, old, hints, count, 190, 20, 0);               // crossed new boundary
    OK(rc_backing_map_replace(store, map, 200, 100, backing, 100));   // same bytes/offset, new mapping
    compare(store, map, old, hints, count, 200, 20, 0);
    RcBackingRun runs[3];
    unsigned n;
    OK(rc_backing_map_runs(store, map, 100, runs, 3, &n));
    assert(n == 2 && runs[0].range.size == 512);                     // coalesced physical run
    n = snapshot(store, map, 100, 512, current, current_hints, 8);
    assert(n == 3);                                                 // mapping identities remain distinct
    compare(store, map, current, current_hints, n, 100, 512, 1);
    RcBackingReplace changes[] = {{100, 25, different, 0}, {450, 25, different, 0}};
    OK(rc_backing_map_replace_many(store, map, changes, 2));         // rewrite links and reuse slots
    compare(store, map, current, current_hints, n, 310, 25, 1);
    compare(store, map, current, current_hints, n, 450, 25, 0);
    OK(rc_backing_map_close(store, map));
    OK(rc_backing_map_create(store, 100, 16384, &reused));
    assert(reused.slot == map.slot && reused.id != map.id);
    OK(rc_backing_map_replace(store, reused, 100, 512, backing, 0));
    compare(store, map, old, hints, count, 120, 20, 0);               // stale incarnation, same map slab slot
    compare(store, reused, old, hints, count, 120, 20, 0);
    OK(rc_backing_storage_map_create(store, 1, 65536, 0, 8192, &imported));
    OK(rc_backing_storage_map_publish(store, imported, 65536, 8192));
    n = snapshot(store, imported, 65536, 8192, current, current_hints, 8);
    assert(n == 1);
    compare(store, imported, current, current_hints, n, 67536, 50, 1);
    OK(rc_backing_import_invalidate(store, 1, 1024, 1024));
    compare(store, imported, current, current_hints, n, 67536, 50, 0);
    compare(store, imported, current, current_hints, n, 69000, 50, 1);
    OK(rc_backing_storage_map_publish(store, imported, 65536 + 1024, 1024));
    compare(store, imported, current, current_hints, n, 67536, 50, 0);

    // Dense-prefix scenario uses late, stable segments and alternating short subranges.
    for (unsigned i = 0; i < 3500; i++)
        OK(rc_backing_map_replace(store, reused, 700 + i*4, 4, backing, i*4));
    const uint64_t query = 700 + 3400*4;
    n = snapshot(store, reused, query, 32, current, current_hints, 8);
    assert(n == 8 && current_hints[0].captured_prefix_hops > 3400);
    compare(store, reused, current, current_hints, n, query + 20, 4, 1);
    RcBackingIntervalStats measurements = rc_backing_interval_stats(store);
    assert(measurements.hits && measurements.misses && measurements.first_hit_captured_hops > 3400);
    const unsigned iterations = 40000;
    volatile uint64_t successes = 0;
    clock_t t0 = clock();
    for (unsigned i = 0; i < iterations; i++)
        successes += rc_backing_map_intervals_current(store, reused, current, n, query + (i % 30), 1);
    clock_t t1 = clock();
    for (unsigned i = 0; i < iterations; i++)
        successes += rc_backing_map_intervals_current_hinted(store, reused, current, current_hints,
            n, query + (i % 30), 1, 0);
    clock_t t2 = clock();
    assert(successes == 2u * iterations);
    printf("Dense case captured position %u. Equal success counts. Scan %.3f s, hinted %.3f s.\n",
           current_hints[0].captured_prefix_hops, (double)(t1-t0)/CLOCKS_PER_SEC, (double)(t2-t1)/CLOCKS_PER_SEC);
    OK(rc_backing_map_close(store, imported));
    OK(rc_backing_map_close(store, reused));
    OK(rc_backing_map_close(store, alias));
    OK(rc_backing_finalize(store, backing));
    OK(rc_backing_finalize(store, different));
    uintptr_t provider;
    OK(rc_backing_reclaim(store, backing, &provider));
    OK(rc_backing_reclaim(store, different, &provider));
    OK(rc_backing_store_destroy(store));
    return 0;
}
