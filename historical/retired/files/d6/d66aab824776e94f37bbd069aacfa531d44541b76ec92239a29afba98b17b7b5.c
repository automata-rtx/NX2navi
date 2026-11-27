#include "fresh_deps.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

enum { SNAP_REGIONS = 4, REG_SHIFT = 21, GEN_PAGE_SHIFT = 12, TABLE_CPU_REGIONS = SNAP_REGIONS };
static uint32_t generations[SNAP_REGIONS][1 << (REG_SHIFT - GEN_PAGE_SHIFT)];
static uint32_t region_version[SNAP_REGIONS], observed_epoch[SNAP_REGIONS];
static int valid[SNAP_REGIONS] = {1, 1, 1, 1}, continuity = 1;
static uint64_t n_snap_calls;

static uint32_t *gen_slot(uint64_t page, int create) {
    assert(!create);
    return &generations[page >> REG_SHIFT][(page & ((1u << REG_SHIFT) - 1)) >> GEN_PAGE_SHIFT];
}

static uint64_t vk_mem_dependency_serial(void) { return continuity; }

static int vk_mem_dependency_region_locked(uint32_t region, uint32_t epoch, uint32_t *version) {
    if (region >= SNAP_REGIONS) { *version = 0; return 0; }
    *version = region_version[region];
    return valid[region] && observed_epoch[region] == epoch;
}

static uint64_t snap_regions(uint32_t first, uint32_t last, uint32_t epoch) {
    for (uint32_t i = first; i <= last; ++i) observed_epoch[i] = epoch;
    return 1;
}

#include "production_memory.inc"

typedef struct { FreshDeps *ranges; } TextureTableWatch;
typedef struct { TextureTableWatch *watch; uint32_t epoch; } TextureTableEpoch;
static struct { uint64_t clean_regions, exact_regions, broad_regions, page_ranges, bytes, broad_nodes; } table_epoch_stats;

#include "production_table.inc"

int main(void) {
    static const uint32_t active[] = {0, 1, 3, 14};
    TextureTableWatch watch = {.ranges = fresh_deps_create(SNAP_REGIONS, REG_SHIFT)};
    assert(watch.ranges);
    uint32_t hit = fresh_deps_add(watch.ranges, 1, 4096 + 100, 150);
    uint32_t miss = fresh_deps_add(watch.ranges, 2, 8192, 256);
    uint32_t crossing = fresh_deps_add(watch.ranges, 3, (1u << REG_SHIFT) - 4, 8);
    assert(hit && miss && crossing);
    TextureTableEpoch cutoff = {&watch, 1};
    assert(vk_mem_texture_dependency_snapshot_locked(active, 4, 1) == 2);
    assert(n_snap_calls == 2 && observed_epoch[0] == 1 && observed_epoch[1] == 1 && observed_epoch[3] == 1);
    texture_table_epoch_observe(&cutoff, 0);
    texture_table_epoch_observe(&cutoff, 1);
    fresh_deps_clean(watch.ranges, hit);
    fresh_deps_clean(watch.ranges, miss);
    fresh_deps_clean(watch.ranges, crossing);

    cutoff.epoch = 2;
    assert(vk_mem_texture_dependency_snapshot_locked(active, 4, 2) == 2);
    texture_table_epoch_observe(&cutoff, 0);
    texture_table_epoch_observe(&cutoff, 1);
    assert(!fresh_deps_first(watch.ranges));

    region_version[0] = generations[0][1] = 4;
    texture_table_epoch_event(0, 0, &cutoff);
    assert(fresh_deps_dirty(watch.ranges, hit) && !fresh_deps_dirty(watch.ranges, miss) &&
           !fresh_deps_dirty(watch.ranges, crossing));
    fresh_deps_clean(watch.ranges, hit);
    texture_table_epoch_event(0, 0, &cutoff);
    assert(!fresh_deps_first(watch.ranges));

    region_version[1] = generations[1][0] = 5;
    texture_table_epoch_event(1, 1, &cutoff);
    assert(fresh_deps_dirty(watch.ranges, crossing) && !fresh_deps_dirty(watch.ranges, miss));
    fresh_deps_clean(watch.ranges, crossing);
    assert(table_epoch_stats.exact_regions == 2 && table_epoch_stats.page_ranges == 2);

    valid[0] = 0;
    texture_table_epoch_event(0, 0, &cutoff);
    assert(fresh_deps_dirty(watch.ranges, hit) && fresh_deps_dirty(watch.ranges, miss));
    fresh_deps_clean(watch.ranges, hit);
    fresh_deps_clean(watch.ranges, miss);
    fresh_deps_clean(watch.ranges, crossing);
    valid[0] = 1;
    texture_table_epoch_observe(&cutoff, 0);
    assert(fresh_deps_dirty(watch.ranges, hit) && fresh_deps_dirty(watch.ranges, miss));
    fresh_deps_clean(watch.ranges, hit);
    fresh_deps_clean(watch.ranges, miss);
    fresh_deps_clean(watch.ranges, crossing);
    continuity = 0;
    texture_table_epoch_observe(&cutoff, 0);
    assert(fresh_deps_dirty(watch.ranges, hit) && fresh_deps_dirty(watch.ranges, miss));
    fresh_deps_destroy(watch.ranges);
    puts("PASS: production epoch helpers batch snapshots, suppress clean fanout, propagate exact dirty pages, "
         "and preserve uncovered/untracked/lost-history fallback");
}
