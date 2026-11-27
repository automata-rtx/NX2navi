#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "texture_source.h"

enum { SNAP_SHIFT = 14, REG_SHIFT = SNAP_SHIFT, GEN_PAGE_SHIFT = 12,
       SNAP_REGIONS = 4, RT_ADDRESS_LIMIT = SNAP_REGIONS << SNAP_SHIFT };
static uint32_t snap_at[SNAP_REGIONS], reg_max[SNAP_REGIONS], gen_now = 10;
static unsigned char snap_untracked[SNAP_REGIONS];
static uint64_t snap_mapping[SNAP_REGIONS], snap_protection[SNAP_REGIONS];
static uint64_t map_serial = 2, protection_serial = 2, source_generation_lineage = 1;
static uint64_t maps[SNAP_REGIONS], protections[SNAP_REGIONS];
static uint32_t page_gen[RT_ADDRESS_LIMIT >> GEN_PAGE_SHIFT];
static int gen_lock, n_snap_calls, n_snap_checks, n_snap_untracked;

static uint64_t mem_mapping_serial(void) { return map_serial; }
static uint64_t mem_protection_serial(void) { return protection_serial; }
static uint64_t mem_mapping_region(uint32_t region) { return maps[region]; }
static uint64_t mem_protection_region(uint32_t region) { return protections[region]; }
static int snap_current(uint32_t region, uint32_t epoch) { return snap_at[region] == epoch; }
static int snap_lease_valid(uint32_t region) {
    return maps[region] && protections[region] && maps[region] <= snap_mapping[region] &&
           protections[region] <= snap_protection[region];
}
static int range_unchanged(const uint64_t *versions, uint64_t addr, uint64_t size, uint64_t observed) {
    for (unsigned r = addr >> SNAP_SHIFT; r <= (addr + size - 1) >> SNAP_SHIFT; ++r)
        if (!versions[r] || versions[r] > observed) return 0;
    return 1;
}
static int mem_mapping_range_unchanged(uint64_t addr, uint64_t size, uint64_t observed) {
    return range_unchanged(maps, addr, size, observed);
}
static int mem_protection_range_unchanged(uint64_t addr, uint64_t size, uint64_t observed) {
    return range_unchanged(protections, addr, size, observed);
}
static int source_protection_compatible(uint64_t addr, uint64_t size, const TextureSourceStamp *s) {
    return mem_protection_range_unchanged(addr, size, s->protection);
}
static void plat_mutex_lock_shared(int *lock) { assert(!*lock); *lock = 1; }
static void plat_mutex_unlock_shared(int *lock) { assert(*lock == 1); *lock = 0; }
static void plat_mutex_lock(int *lock) { assert(!*lock); *lock = 2; }
static void plat_mutex_unlock(int *lock) { assert(*lock == 2); *lock = 0; }
static uint32_t *gen_slot(uint64_t addr, int create) {
    assert(!create && gen_lock);
    return &page_gen[addr >> GEN_PAGE_SHIFT];
}
static unsigned snap_regions(uint64_t first, uint64_t last, uint32_t epoch) {
    assert(gen_lock == 2);
    for (uint64_t r = first; r <= last; ++r) {
        snap_at[r] = epoch;
        snap_mapping[r] = map_serial;
        snap_protection[r] = protection_serial;
    }
    return 1;
}

#include "cpu-snapshot-memory.h"

static void compare(unsigned test) {
    const uint32_t epoch = 3;
    const uint64_t address = (1u << SNAP_SHIFT) - 64, size = 128;
    const TextureSourceSpan spans[] = {{0, 64}, {64, 64}};
    TextureSourceStamp prior = {.mapping = map_serial, .protection = protection_serial,
        .lineage = source_generation_lineage, .generation = gen_now};
    TextureSourceObservation first;
    assert(vk_mem_observe_subresources(address, size, &prior, epoch, spans, 2, &first) == TEX_SOURCE_CLEAN);
    uint32_t read_epoch = epoch;
    switch (test) {
        case 1: reg_max[3] = ++gen_now; break;  // Outside the tracked range.
        case 2: reg_max[0] = page_gen[address >> GEN_PAGE_SHIFT] = ++gen_now; break;
        case 3: maps[1] = ++map_serial; break;
        case 4: protections[1] = ++protection_serial; break;
        case 5: read_epoch++; break;
        case 6: ++source_generation_lineage; gen_now = 1; break;
        case 7: snap_untracked[1] = 1; break;
        case 8: reg_max[0] = page_gen[0] = ++gen_now; break;  // Same region, outside the exact bytes.
        case 9: maps[3] = ++map_serial; protections[3] = ++protection_serial; break;
    }
    TextureSourceStamp renewed = {0};
    const int hit = vk_mem_reuse_clean_texture_snapshot(address, size, read_epoch, &first.stamp, &renewed);
    assert(hit == (test == 0 || test == 1 || test == 9));
    TextureSourceObservation expected;
    const int result = vk_mem_observe_subresources(address, size, &prior, read_epoch, spans, 2, &expected);
    if (hit) {
        assert(result == TEX_SOURCE_CLEAN);
        assert(renewed.mapping == expected.stamp.mapping && renewed.protection == expected.stamp.protection &&
               renewed.lineage == expected.stamp.lineage && renewed.generation == expected.stamp.generation);
    }
    if (test == 2) assert(result == TEX_SOURCE_DIRTY && texture_source_span_dirty(&expected, 0));
    if (test == 8) assert(result == TEX_SOURCE_CLEAN);
}

int main(void) {
    for (unsigned t = 0; t < 10; ++t) {
        memset(snap_at, 0, sizeof snap_at);
        memset(snap_untracked, 0, sizeof snap_untracked);
        memset(reg_max, 0, sizeof reg_max);
        memset(page_gen, 0, sizeof page_gen);
        for (unsigned r = 0; r < SNAP_REGIONS; ++r) maps[r] = protections[r] = 1;
        map_serial = protection_serial = 2;
        source_generation_lineage = 1;
        gen_now = 10;
        compare(t);
    }
    puts("Same-epoch clean snapshot agrees with the full observer and rejects stale evidence.");
    return 0;
}
