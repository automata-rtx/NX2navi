#include <assert.h>
#include <stdint.h>
#include <stdio.h>

typedef struct { uint64_t base, size; } RtRange;
typedef struct { uint64_t src, dst, size; } StackMap;
typedef struct { uint64_t address, mapping; struct { uint64_t backing, offset, size; } range; } RcInterval;
static struct { RtRange heap, alias; } L = {{0x1000, 0x1000}, {0x4000, 0x1000}};
enum { RT_ADDRESS_LIMIT = 0x7000 };
static uint64_t heap_size = 0x1000, stamp = 1;
static StackMap stack_maps[1];
static unsigned nstack_maps;
static int lock, mapped = 1;

static int inside(uint64_t a, uint64_t n, RtRange r) {
    return a >= r.base && a - r.base < r.size && n <= r.size - (a - r.base);
}
static int overlaps(uint64_t a, uint64_t n, uint64_t b, uint64_t m) {
    return a < b + m && b < a + n;
}
static int alias_all_mapped(uint64_t a, uint64_t n) { return mapped && inside(a, n, L.alias); }
static int mem_mapping_range_unchanged(uint64_t a, uint64_t n, uint64_t observed) {
    assert(lock == 1 && n && a + n <= RT_ADDRESS_LIMIT);
    return observed == stamp;
}
static void plat_mutex_lock_shared(int *count) { assert(!(*count)++); }
static void plat_mutex_unlock_shared(int *count) { assert((*count)-- == 1); }

// hold
// part
// type
// gate

static int handed(const void *part) { return *(const int *)part == 2; }
static int current(void *provider, uint64_t a, uint64_t n, uint64_t observed) {
    return *(const int *)provider && mem_raw_readback_hold(a, n, observed);
}
static void drop(void) { plat_mutex_unlock_shared(&lock); }

int main(void) {
    int live = 1, fate = 2;
    const EffectPartDisposition part = {.part = &fate, .known_handed = handed};
    const ResourceRawReadback old = {.owner = &live, .mapping = 1, .current = current, .drop = drop};
    RcInterval output = {.address = 0x40f0, .range.size = 12};

    assert(raw_readback_visible(&old, output, &part, 1, 1) && lock == 1);
    old.drop();
    assert(!raw_readback_visible(&old, output, &part, 1, 0) && !lock);
    assert(!raw_readback_visible(&old, output, NULL, 1, 1) && !lock);
    assert(!raw_readback_visible(&old, output, &part, 0, 1) && !lock);
    fate = 1; // sealed and unhanded
    assert(!raw_readback_visible(&old, output, &part, 1, 1) && !lock);
    fate = 3; // abandoned
    assert(!raw_readback_visible(&old, output, &part, 1, 1) && !lock);
    fate = 2;
    live = 0; // original import withdrawn
    assert(!raw_readback_visible(&old, output, &part, 1, 1) && !lock);
    live = 1;
    stamp = 2; // same address recommitted
    assert(!raw_readback_visible(&old, output, &part, 1, 1) && !lock);
    mapped = 0;
    assert(!mem_raw_readback_hold(output.address, 12, stamp) && !lock);
    mapped = 1;
    nstack_maps = 1;
    stack_maps[0] = (StackMap){output.address + 8, 0x1210, 4};
    assert(!mem_raw_readback_hold(output.address, 12, stamp) && !lock);
    assert(!mem_raw_readback_hold(0x1208, 16, stamp) && !lock);
    assert(mem_raw_readback_hold(0x1208, 8, stamp) && lock == 1);
    old.drop();
    assert(!mem_raw_readback_hold(0x4ff8, 12, stamp) && !lock);
    assert(!mem_raw_readback_hold(0x5000, 1, stamp) && !lock);
    puts("Raw readback guards passed for the original part, extent, provider, mapped ABA, and unresolved aliases.");
    return 0;
}
