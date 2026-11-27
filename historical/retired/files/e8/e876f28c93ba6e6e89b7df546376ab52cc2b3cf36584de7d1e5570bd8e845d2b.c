#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "mem_mapping.h"
#include "resource_core_backing.h"

#define FRZ_SIZE 0x1000ull
#define RT_ADDRESS_LIMIT 0x100000ull
typedef struct { uint64_t base, size; } RtRange;
static const struct { RtRange heap, alias; } L = {{0x4000, 0x9000}, {0x10000, 0x8000}};
static uint64_t mapping_regions[256], protection_regions[256];
static MemMapping mapping = {mapping_regions, 2, 256, 12, 0, NULL};
static MemMapping protection = {protection_regions, 2, 256, 12, 0, NULL};
static RcBackingStore *host_backing_store;
static RcBackingMapId host_backing_map;
static RcBackingResult backing_status;
static int lock, locks, actual_readable = 1;

static RcBackingResult host_backing_status(void) { return backing_status; }
static uint64_t mem_mapping_serial(void) { return mem_mapping_clock(&mapping); }
static uint64_t mem_protection_serial(void) { return mem_mapping_clock(&protection); }
static int mem_mapping_range_unchanged(uint64_t addr, uint64_t size, uint64_t stamp) {
    return mem_mapping_unchanged(&mapping, addr, size, stamp);
}
static int mem_protection_range_unchanged(uint64_t addr, uint64_t size, uint64_t stamp) {
    return mem_mapping_unchanged(&protection, addr, size, stamp);
}
static void plat_mutex_lock_shared(int *held) { assert(!*held); ++*held; ++locks; }
static void plat_mutex_unlock_shared(int *held) { assert(*held == 1); --*held; }
static int readable_locked(uint64_t addr, uint64_t size) {
    assert(lock && addr && size);
    return actual_readable;
}
static int inside(uint64_t a, uint64_t n, RtRange r) {
    return a >= r.base && n <= r.size && a - r.base <= r.size - n;
}

#include "under-test.inc"

int main(void) {
    const uint64_t first = 0x4000, second = 0x5000, address = second - 8, bytes = 24;
    uint32_t count;
    RcInterval spans[2], held[2];
    host_backing_store = rc_backing_store_create((RcBackingConfig){12, 1, 24, 8, 24});
    assert(host_backing_store);
    assert(rc_backing_storage_map_create(host_backing_store, 1, 0, 0, RT_ADDRESS_LIMIT, &host_backing_map) == RC_BACKING_OK);
    assert(rc_backing_storage_map_publish(host_backing_store, host_backing_map, first, FRZ_SIZE) == RC_BACKING_OK);
    assert(rc_backing_storage_map_publish(host_backing_store, host_backing_map, second, FRZ_SIZE) == RC_BACKING_OK);

    assert(mem_backing_project(address, bytes, spans, 2, &count) == RC_BACKING_OK && count == 2 && locks == 1);
    assert(mem_backing_project(address, bytes, held, 2, &count) == RC_BACKING_OK && count == 2 && locks == 1);
    assert(memcmp(spans, held, sizeof spans) == 0);
    assert(mem_backing_project(address, bytes, spans, 1, &count) == RC_BACKING_CAPACITY && count == 1 && locks == 2);
    mem_mapping_publish(&mapping, 0x10000, FRZ_SIZE, 1);
    assert(mem_backing_project(address, bytes, spans, 2, &count) == RC_BACKING_OK && count == 2 && locks == 2);
    mem_mapping_publish(&mapping, 0x10000, FRZ_SIZE, 0);

    mem_mapping_publish(&mapping, second, FRZ_SIZE, 1);
    assert(rc_backing_import_invalidate(host_backing_store, 1, second, FRZ_SIZE) == RC_BACKING_OK);
    mem_mapping_publish(&mapping, second, FRZ_SIZE, 0);
    assert(mem_backing_project(address, bytes, spans, 2, &count) == RC_BACKING_OK && count == 2 && locks == 3);
    assert(spans[0].mapping == held[0].mapping && !spans[1].mapping && !spans[1].range.backing);
    mem_mapping_publish(&mapping, second, FRZ_SIZE, 1);
    assert(rc_backing_storage_map_publish(host_backing_store, host_backing_map, second, FRZ_SIZE) == RC_BACKING_OK);
    mem_mapping_publish(&mapping, second, FRZ_SIZE, 0);
    assert(mem_backing_project(address, bytes, spans, 2, &count) == RC_BACKING_OK && count == 2 && locks == 4);
    assert(spans[0].mapping == held[0].mapping && spans[1].mapping != held[1].mapping);
    backing_status = RC_BACKING_STALE;
    assert(mem_backing_project(address, bytes, spans, 2, &count) == RC_BACKING_STALE && !count && locks == 5);

    assert(mem_readable(address, bytes) && locks == 6);
    assert(mem_readable(address, bytes) && locks == 6);
    mem_mapping_publish(&protection, first, FRZ_SIZE, 1);
    actual_readable = 0;
    assert(!mem_readable(address, bytes) && locks == 7);
    mem_mapping_publish(&protection, first, FRZ_SIZE, 0);
    assert(!mem_readable(address, bytes) && locks == 8);
    assert(!mem_readable(address, bytes) && locks == 8);

    mem_mapping_publish(&mapping, second, FRZ_SIZE, 1);
    actual_readable = 1;
    mem_mapping_publish(&mapping, second, FRZ_SIZE, 0);
    assert(mem_readable(address, bytes) && locks == 9);
    assert(mem_read_hold(address, bytes) && locks == 10 && lock);
    mem_read_release();
    assert(!lock);
    assert(mem_readable(0x30000, 16) && locks == 11);
    assert(mem_readable(0x30000, 16) && locks == 12);
    assert(mem_readable(0, 0) && !mem_readable(RT_ADDRESS_LIMIT, 1) && locks == 12);

    assert(rc_backing_map_close(host_backing_store, host_backing_map) == RC_BACKING_OK);
    assert(rc_backing_store_destroy(host_backing_store) == RC_BACKING_OK);
    return 0;
}
