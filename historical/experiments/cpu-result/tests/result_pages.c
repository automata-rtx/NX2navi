#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define PAGE UINT64_C(4096)
#define FRZ_SHIFT 21
#define FRZ_SIZE (UINT64_C(1) << FRZ_SHIFT)
#define RT_TRACE_PERF 1
#define PLAT_PROT_RW 2
enum { REGIONS = 130, PER_REGION = FRZ_SIZE / PAGE };
static int rt_trace = 1, frz_lock, calls;
static uint64_t mapping[REGIONS], protection[REGIONS];
static uint8_t segment[REGIONS * PER_REGION];
static uint64_t mem_mapping_region(unsigned i) { return mapping[i]; }
static uint64_t mem_protection_region(unsigned i) { return protection[i]; }
#define plat_mutex_lock(x) ((void)(x))
#define plat_mutex_unlock(x) ((void)(x))
#define rt_log(...) ((void)printf(__VA_ARGS__))
static int plat_mem_state(uint64_t addr, uint64_t limit, uint64_t *end) {
    unsigned page = addr / PAGE;
    uint8_t id = segment[page];
    ++calls;
    while ((page + 1) * PAGE < limit && segment[page+1] == id) ++page;
    *end = (page + 1) * PAGE < limit ? (page + 1) * PAGE : limit;
    return id ? PLAT_PROT_RW : 0;
}
#include "observer.h"

static int compare(uint64_t addr, uint64_t size, uint64_t limit, int ordinary) {
    int before = calls;
    int expected = reference_cpu_result_native_writable(addr, addr + size, limit, ordinary);
    int after = calls;
    assert(cpu_result_native_writable(addr, addr + size, limit, ordinary) == expected);
    return (after - before) - (calls - after);
}

int main(void) {
    for (unsigned r = 0; r < REGIONS; ++r) mapping[r] = protection[r] = 2;
    for (unsigned i = 0; i < sizeof segment; ++i) segment[i] = i % 3 + 1;
    int saved = 0;
    for (int i = 0; i < 1000; ++i)
        saved += compare(PAGE * (i % 4) + 8, 16, FRZ_SIZE, 1);
    assert(saved == 996);
    compare(PAGE - 4, 16, FRZ_SIZE, 1);
    compare(FRZ_SIZE - 4, 16, FRZ_SIZE * 2, 1);
    compare(16, 16, FRZ_SIZE, 0);
    // Regions 1, 65 and 129 compete for the two candidates in one bucket.
    for (int i = 0; i < 12; ++i) {
        uint64_t region = 1 + (i % 3) * 64;
        compare(region * FRZ_SIZE + 64, 16, (region + 1) * FRZ_SIZE, 1);
    }
    uint32_t rng = 7;
    for (int i = 0; i < 20000; ++i) {
        rng = rng * 1664525u + 1013904223u;
        unsigned page = (rng >> 13) & 511;
        if ((rng & 15) == 0) {
            segment[page] = (rng >> 10) & 3;
            if (rng & 16) protection[0] += 2;
            else mapping[0] += 2;
        }
        uint64_t address = page * PAGE + (rng & 4095);
        uint64_t length = (rng & 31) + 1;
        compare(address, length, 2 * FRZ_SIZE, 1);
    }
    // A queried partial page cannot authorize the rest of it.
    ++mapping[0];
    compare(16, 16, 64, 1);
    compare(80, 16, FRZ_SIZE, 1);
    protection[0] = 0;
    compare(16, 16, FRZ_SIZE, 1);
    cpu_result_report(1);
    puts("Parent/candidate decisions match in 20,000 varied queries; 996 fewer native queries in the alternating fixture.");
}
