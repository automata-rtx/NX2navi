#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include "resource_core_registry.h"

enum { FRZ_SHIFT = 8, RT_ADDRESS_LIMIT = 65536 };
static uint8_t prb[RT_ADDRESS_LIMIT >> FRZ_SHIFT], lzr[RT_ADDRESS_LIMIT >> FRZ_SHIFT];
static struct { uint64_t lo, hi; } lzs[4];
static int lz_n;
static SRWLOCK frz_lock = SRWLOCK_INIT;
static int mapped, busy;
static int plat_mutex_trylock(SRWLOCK *s) { return !busy && TryAcquireSRWLockExclusive(s); }
static void plat_mutex_unlock(SRWLOCK *s) { ReleaseSRWLockExclusive(s); }
static int mem_read_hold(uint64_t address, uint64_t size) {
    assert(!mapped && address && size);
    return (mapped = 1);
}
static void mem_read_release(void) { assert(mapped); mapped = 0; }
#include "host_mapping_hold.inc"

typedef struct {} VkMemSpan;
enum { REGULAR_CPU_MIRRORED_IMPORT = 2 };
typedef struct {
    uint64_t address, bytes, mapping, protection, authority, topology;
    RcRegistryPosition position;
    int origin;
} VkRegularBufferRead;

static uint64_t topology = 5, mapping = 7;
static RcRegistry *test_registry;
#define rc_registry_runtime() test_registry
static uint64_t vk_mem_gen(void) { return topology; }
static uint64_t mem_mapping_serial(void) { return mapping; }
static uint64_t mem_protection_serial(void) { return 1; }
static int regular_raw_extent(uint64_t addr, uint64_t bytes) { return addr && bytes; }
static int vk_regular_cpu_origin(uint64_t address, uint64_t bytes, const VkMemSpan *span) {
    return address && bytes && span ? REGULAR_CPU_MIRRORED_IMPORT : 0;
}
static int mem_mapping_range_unchanged(uint64_t address, uint64_t bytes, uint64_t observed) {
    return address && bytes && mapping == observed;
}
static int regular_permissions(uint64_t address, uint64_t bytes, RcRegistryPosition at, int operation) {
    return operation && rc_registry_read_range_at(rc_registry_runtime(), (RcSourceRange){1, address, bytes}, at) ==
           RC_REGISTRY_OK;
}
#include "host_input.inc"

int main(void) {
    const uint64_t address = 0x1234;
    RcRegistry *registry = test_registry = rc_registry_create((RcRegistryConfig){8, 8, 2});
    assert(registry);
    RcRegistryWrite adjacent, overlapping;
    VkMemSpan span = {};
    VkRegularBufferRead read = {.address=address, .bytes=36, .position={1, 6}};
    const char *reason;
    assert(rc_registry_write_begin_at(registry, (RcSourceRange){1, address + 36, 64}, RC_REGISTRY_BUFFER,
                                      (RcRegistryPosition){1, 3}, &adjacent) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(registry, read.position) == RC_REGISTRY_OK);
    assert(regular_cpu_read_select(&read, &span, &reason));
    assert(regular_cpu_read_hold(&read, &reason) == (const uint8_t *)(uintptr_t)address && mapped);
    mem_regular_read_release();

    busy = 1;
    assert(!regular_cpu_read_hold(&read, &reason) && !mapped && !strcmp(reason, "cpu-exposure-unavailable"));
    busy = 0;
    prb[address >> FRZ_SHIFT] = 1;
    assert(!regular_cpu_read_hold(&read, &reason) && !mapped);
    prb[address >> FRZ_SHIFT] = 0;
    lzr[address >> FRZ_SHIFT] = 1;
    lz_n = 1;
    lzs[0].lo = address + 35;
    lzs[0].hi = address + 48;
    assert(!regular_cpu_read_hold(&read, &reason) && !mapped);
    lzs[0].lo++;
    assert(regular_cpu_read_hold(&read, &reason) && mapped);
    mem_regular_read_release();

    ++mapping;
    assert(!regular_cpu_read_hold(&read, &reason) && !mapped && !strcmp(reason, "original-mapping-or-cut-changed"));
    assert(rc_registry_write_begin_at(registry, (RcSourceRange){1, address + 12, 4}, RC_REGISTRY_BUFFER,
                                      (RcRegistryPosition){1, 9}, &overlapping) == RC_REGISTRY_OK);
    read.position.ordinal = 10;
    assert(rc_registry_declare_through(registry, read.position) == RC_REGISTRY_OK);
    assert(!regular_cpu_read_select(&read, &span, &reason) && !mapped && !strcmp(reason, "earlier-or-overlapping-authority"));
    assert(rc_registry_write_abandon(registry, overlapping, 0) == RC_REGISTRY_OK);
    assert(regular_cpu_read_select(&read, &span, &reason));
    assert(regular_cpu_read_hold(&read, &reason) && mapped);
    mem_regular_read_release();
    assert(rc_registry_write_abandon(registry, adjacent, 0) == RC_REGISTRY_OK);
    rc_registry_destroy(registry);
    puts("regular CPU exposure: adjacent writer allowed, actual overlap blocked, cancellation recovers, lazy/probed/remapped source refused");
    return 0;
}
