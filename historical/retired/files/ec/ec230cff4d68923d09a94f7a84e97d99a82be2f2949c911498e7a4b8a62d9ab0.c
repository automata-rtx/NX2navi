// Sample the existing ordered registry primitives on independent immutable sources. The fixture
// measures their lookup cost only and supplies no claim about how often a renderer can renew.
#include "resource_core_registry.h"
#include <windows.h>
#include <assert.h>
#include <stdio.h>

enum { INPUTS = 64, OPERATIONS = 1200000, RECORDS = 4096 };
static RcRegistryReadObservation proof[INPUTS];
static RcSourceRange inputs[INPUTS];
static RcRegistryHandle sources[INPUTS];

static uint64_t tick(void) {
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return (uint64_t)counter.QuadPart;
}

static double measure(unsigned writers, unsigned mode) {
    RcRegistry *registry = rc_registry_create((RcRegistryConfig){RECORDS, RECORDS, 8});
    assert(registry);
    // Insert active earlier writers on addresses which interleave with consumer ranges; touching a
    // different resource must not affect the observed immutable buffer or its original position.
    for (unsigned i = 0; i < writers; ++i) {
        uint64_t address = UINT64_C(0x40000) + i * 256 + 128;
        RcRegistryWrite write;
        assert(rc_registry_write_begin_at(registry, (RcSourceRange){1, address, 64}, RC_REGISTRY_BUFFER,
            (RcRegistryPosition){1, 1}, &write) == RC_REGISTRY_OK);
    }
    const RcRegistryPosition start = {1, 2};
    assert(rc_registry_declare_through(registry, start) == RC_REGISTRY_OK);
    for (unsigned i = 0; i < INPUTS; ++i) {
        inputs[i] = (RcSourceRange){1, UINT64_C(0x40000) + i * 256, 64};
        assert(rc_registry_register(registry, i + 1, i + 1, inputs[i], 0, &sources[i]) == RC_REGISTRY_OK);
        assert(rc_registry_observe_at(registry, sources[i], 1, start, &proof[i]) == RC_REGISTRY_OK);
    }
    const RcRegistryPosition end = {1, 2 * OPERATIONS + 2};
    assert(rc_registry_declare_through(registry, end) == RC_REGISTRY_OK);
    uint64_t begin = tick();
    for (unsigned i = 0; i < OPERATIONS; ++i) {
        unsigned slot = (i * 43 + (i >> 6)) % INPUTS;
        RcRegistryPosition at = {1, 2 * i + 4};
        RcRegistryReadObservation selected;
        RcRegistryResult result;
        if (mode == 0) result = rc_registry_read_range_at(registry, inputs[slot], at);
        else if (mode == 1) result = rc_registry_observe_at(registry, sources[slot], 1, at, &selected);
        else result = rc_registry_read_renew(registry, &proof[slot], 1, at, &selected);
        assert(result == RC_REGISTRY_OK);
        if (mode) assert(selected.handle.id == sources[slot].id &&
            rc_registry_position_compare(selected.position, at) == 0);
    }
    uint64_t elapsed = tick() - begin;
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    rc_registry_destroy(registry);
    return (double)elapsed * 1e9 / (double)frequency.QuadPart / OPERATIONS;
}

int main(void) {
    const unsigned counts[] = {0, 128, 512, 2048};
    for (unsigned i = 0; i < sizeof counts / sizeof counts[0]; ++i) {
        double range = measure(counts[i], 0), observe = measure(counts[i], 1), renew = measure(counts[i], 2);
        printf("%4u active unrelated writers: raw range %.1f ns, observe %.1f ns, renew %.1f ns\n",
            counts[i], range, observe, renew);
    }
}
