#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>

#include "mem_mapping.h"
#include "resource_core_backing.h"

#define PAGE 4096ull
#define FRZ_SIZE (1ull << 21)
#define RT_ADDRESS_LIMIT (1ull << 24)
static RcBackingStore *host_backing_store;
static RcBackingMapId host_backing_map;
static SRWLOCK lock = SRWLOCK_INIT;
static uint64_t regions[RT_ADDRESS_LIMIT / FRZ_SIZE];
static MemMapping mapping = {regions, 2, sizeof regions / sizeof regions[0], 21, 0, NULL};
static int host_backing_hint_trace, host_backing_failure, host_backing_project_pages = 1;
static _Thread_local unsigned shared_locks;
static _Thread_local HANDLE announce_shared_lock;

static void plat_mutex_lock_shared(SRWLOCK *m) {
    ++shared_locks;
    if (announce_shared_lock) SetEvent(announce_shared_lock);
    AcquireSRWLockShared(m);
}
static void plat_mutex_unlock_shared(SRWLOCK *m) { ReleaseSRWLockShared(m); }
static uint64_t mem_mapping_serial(void) { return mem_mapping_clock(&mapping); }
static int mem_mapping_range_unchanged(uint64_t address, uint64_t size, uint64_t seen) {
    return mem_mapping_unchanged(&mapping, address, size, seen);
}
static RcBackingResult host_backing_status(void) { return (RcBackingResult)host_backing_failure; }

/* BASE */
/* CANDIDATE */

static int interval_equal(RcInterval a, RcInterval b) {
    return a.address == b.address && a.mapping == b.mapping && rc_range_equal(a.range, b.range);
}

static void mapped_change(uint64_t address, uint64_t size, int publish) {
    AcquireSRWLockExclusive(&lock);
    mem_mapping_publish(&mapping, address, size, 1);
    assert((publish ? rc_backing_storage_map_publish(host_backing_store, host_backing_map, address, size) :
        rc_backing_import_invalidate(host_backing_store, 1, address, size)) == RC_BACKING_OK);
    mem_mapping_publish(&mapping, address, size, 0);
    ReleaseSRWLockExclusive(&lock);
}

static RcBackingResult compare(uint64_t address, uint64_t size, uint32_t capacity) {
    RcInterval base[3] = {0}, candidate[3] = {0};
    uint32_t base_count = 0, candidate_count = 0;
    RcBackingResult old = base_mem_backing_project(address, size, base, capacity, &base_count);
    RcBackingResult result = mem_backing_project(address, size, candidate, capacity, &candidate_count);
    assert(old == result && base_count == candidate_count);
    for (unsigned i = 0; i < base_count; ++i) assert(interval_equal(base[i], candidate[i]));
    return result;
}

typedef struct { HANDLE warm, begin, waiter, done; RcInterval before, after; } Race;

static DWORD WINAPI check_in_progress_write(void *arg) {
    Race *race = arg;
    uint32_t count;
    assert(mem_backing_project(0x6020, 16, &race->before, 1, &count) == RC_BACKING_OK && count == 1);
    assert(SetEvent(race->warm));
    assert(WaitForSingleObject(race->begin, 5000) == WAIT_OBJECT_0);
    announce_shared_lock = race->waiter;
    assert(mem_backing_project(0x6030, 16, &race->after, 1, &count) == RC_BACKING_OK && count == 1);
    assert(SetEvent(race->done));
    return 0;
}

static void race_case(void) {
    Race race = {CreateEventW(NULL, FALSE, FALSE, NULL), CreateEventW(NULL, FALSE, FALSE, NULL),
                 CreateEventW(NULL, FALSE, FALSE, NULL), CreateEventW(NULL, FALSE, FALSE, NULL), {0}, {0}};
    HANDLE thread = CreateThread(NULL, 0, check_in_progress_write, &race, 0, NULL);
    assert(thread && WaitForSingleObject(race.warm, 5000) == WAIT_OBJECT_0);
    AcquireSRWLockExclusive(&lock);
    mem_mapping_publish(&mapping, 0x6000, PAGE, 1);
    assert(SetEvent(race.begin));
    assert(WaitForSingleObject(race.waiter, 5000) == WAIT_OBJECT_0);
    assert(WaitForSingleObject(race.done, 0) == WAIT_TIMEOUT);
    assert(rc_backing_import_invalidate(host_backing_store, 1, 0x6000, PAGE) == RC_BACKING_OK);
    assert(rc_backing_storage_map_publish(host_backing_store, host_backing_map, 0x6000, PAGE) == RC_BACKING_OK);
    mem_mapping_publish(&mapping, 0x6000, PAGE, 0);
    ReleaseSRWLockExclusive(&lock);
    assert(WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0);
    RcInterval expected;
    uint32_t count;
    assert(base_mem_backing_project(0x6030, 16, &expected, 1, &count) == RC_BACKING_OK && count == 1);
    assert(interval_equal(race.after, expected));
    assert(race.before.mapping != race.after.mapping && race.before.range.backing != race.after.range.backing);
    CloseHandle(thread);
    CloseHandle(race.warm);
    CloseHandle(race.begin);
    CloseHandle(race.waiter);
    CloseHandle(race.done);
}

int main(void) {
    host_backing_store = rc_backing_store_create((RcBackingConfig){128, 1, 256, 4, 32});
    assert(host_backing_store);
    assert(rc_backing_storage_map_create(host_backing_store, 1, 0, 0, RT_ADDRESS_LIMIT, &host_backing_map) == RC_BACKING_OK);
    mapped_change(0x4000, 4 * PAGE, 1);
    shared_locks = 0;
    for (unsigned i = 0; i < PAGE; i += 16) {
        RcInterval base, candidate;
        uint32_t count;
        const uint64_t address = 0x5000 + (PAGE - 16 - i);  // Seed from the last report, then move backward.
        assert(base_mem_backing_project(address, 16, &base, 1, &count) == RC_BACKING_OK && count == 1);
        assert(mem_backing_project(address, 16, &candidate, 1, &count) == RC_BACKING_OK && count == 1);
        assert(interval_equal(base, candidate) && candidate.mapping && candidate.range.size == 16);
    }
    assert(shared_locks == 257);
    for (unsigned i = 0; i < 256; i += 4) assert(compare(0x5040 + i, 4, 1) == RC_BACKING_OK);
    assert(compare(0x5ff8, 16, 3) == RC_BACKING_OK);
    assert(compare(0x4020, 8, 1) == RC_BACKING_OK);
    assert(compare(0x5030, 4, 0) == RC_BACKING_INVALID);
    assert(compare(UINT64_MAX - 5, 16, 3) == RC_BACKING_ABSENT);
    assert(compare(0x30, 16, 1) == RC_BACKING_OK);
    assert(compare(0x3000, 4, 1) == RC_BACKING_OK);
    mapped_change(0x5800, 8, 0);
    assert(compare(0x57f8, 16, 1) == RC_BACKING_CAPACITY);
    assert(compare(0x57f8, 16, 3) == RC_BACKING_OK);
    assert(compare(0x5800, 4, 1) == RC_BACKING_OK);
    assert(compare(0x5810, 16, 1) == RC_BACKING_OK);
    mapped_change(0x5800, 8, 1);
    assert(compare(0x57f8, 16, 1) == RC_BACKING_CAPACITY);
    assert(compare(0x57f8, 16, 3) == RC_BACKING_OK);
    assert(compare(0x5800, 4, 1) == RC_BACKING_OK);
    mapped_change(0x85000, PAGE, 1);
    assert(compare(0x85020, 16, 1) == RC_BACKING_OK);
    assert(compare(0x5010, 4, 1) == RC_BACKING_OK);  // Identical page-cache hash, different literal page.
    host_backing_failure = RC_BACKING_EXHAUSTED;
    assert(compare(0x5010, 4, 1) == RC_BACKING_EXHAUSTED);
    host_backing_failure = RC_BACKING_OK;
    race_case();
    assert(rc_backing_map_close(host_backing_store, host_backing_map) == RC_BACKING_OK);
    assert(rc_backing_store_destroy(host_backing_store) == RC_BACKING_OK);
    puts("Exact projection differential passed: 256 adjacent reports used one host lock instead of 256.");
}
