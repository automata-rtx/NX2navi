#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { POOL_SETS = 32, NAMED_DIRECT_SPARES = 4, NAMED_DIRECT_RETRY = 60, NAMED_DIRECT_IDLE = 120 };
enum { RC_BUDGET_RAM, RC_BUDGET_COMMIT, RC_BUDGET_BUFFER };
enum { RC_ADMISSION_OK, RC_ADMISSION_OVER_BUDGET };
#define NAMED_DIRECT_HOST_BYTES (12ull * 1024 * 1024)
#define VK_NULL_HANDLE 0
typedef int RcAdmissionStatus;
typedef struct { uint64_t amount[2]; } RcAdmissionVector;
typedef struct { int live; } RcBudgetTicket;
static struct { struct { int users; } lease; } sampler_sets[POOL_SETS];
static struct { uint64_t frames; } gfx_counters;
static struct {
    int sets[POOL_SETS], overflow[POOL_SETS], nsets, regular_sets;
    RcBudgetTicket direct_charge[POOL_SETS];
    uint64_t set_fence[POOL_SETS], direct_idle[POOL_SETS], direct_retry, direct_admits, direct_refused;
    uint32_t direct_mask, direct_bank_limit;
} PL;
static int pool_indirect_spare, reservations, allocations, drops, refuse, fail_driver, pressure;

static int rt_knob(const char *name, const char *fallback) {
    assert(!strcmp(name, "NAMED_DESCRIPTOR_SPARES") && !strcmp(fallback, "0"));
    return 1;
}
static RcAdmissionStatus resource_core_budget_reserve(int producer, int required, const RcAdmissionVector *cost,
                                                      RcBudgetTicket *charge) {
    assert(producer == RC_BUDGET_BUFFER && !required && cost->amount[0] == NAMED_DIRECT_HOST_BYTES &&
           cost->amount[1] == NAMED_DIRECT_HOST_BYTES);
    reservations++;
    if (refuse) return RC_ADMISSION_OVER_BUDGET;
    charge->live = 1;
    return RC_ADMISSION_OK;
}
static RcAdmissionStatus resource_core_budget_materialize(RcBudgetTicket *charge, const RcAdmissionVector *cost) {
    assert(charge->live && cost->amount[0] == NAMED_DIRECT_HOST_BYTES);
    return pressure ? RC_ADMISSION_OVER_BUDGET : RC_ADMISSION_OK;
}
static void resource_core_budget_cancel(RcBudgetTicket *charge) {
    assert(charge->live);
    charge->live = 0;
}
static int rc_admission_accounted(RcAdmissionStatus status) {
    return status == RC_ADMISSION_OK || status == RC_ADMISSION_OVER_BUDGET;
}
static int sampler_overflow_admit(int required) {
    assert(!required);
    if (fail_driver) return -1;
    int i = PL.nsets++;
    PL.sets[i] = PL.overflow[i] = 1;
    allocations++;
    return i;
}
static struct VkCtx { int device; } context;
static struct VkCtx *vk_ctx(void) { return &context; }
static void vkDestroyDescriptorPool(int device, int pool, void *alloc) {
    assert(device == 0 && pool == 1 && !alloc);
    drops++;
}
static void sampler_direct_release(int i) {
    assert(PL.direct_charge[i].live);
    PL.direct_charge[i].live = 0;
    PL.direct_mask &= ~(1u << i);
}
#define rt_fatal(message) abort()
#define rt_log(...) ((void)0)

#include "under-test.inc"

static void reset(int physical_limit, int old_spare) {
    memset(&PL, 0, sizeof PL);
    memset(sampler_sets, 0, sizeof sampler_sets);
    PL.regular_sets = 4;
    PL.nsets = 4 + old_spare;
    pool_indirect_spare = old_spare ? PL.nsets : 0;
    PL.direct_bank_limit = (uint32_t)physical_limit;
    for (int i = 0; i < PL.nsets; i++) {
        PL.sets[i] = 1;
        PL.set_fence[i] = 42;
        sampler_sets[i].lease.users = 1;
    }
    reservations = allocations = drops = refuse = fail_driver = pressure = 0;
    gfx_counters.frames = 1;
}

int main(void) {
    reset(32, 0);
    assert(!sampler_sets_available(4));
    assert(sampler_direct_admit(42, 3, 0) && allocations == 3 && sampler_sets_available(4) == 3);
    for (int i = 4; i < 7; i++) {
        assert(sampler_set_allowed(i, 4));
        sampler_sets[i].lease.users = 1;
        PL.set_fence[i] = 42;
    }
    assert(sampler_direct_admit(42, 1, 0) && allocations == 4);
    sampler_sets[7].lease.users = 1;
    PL.set_fence[7] = 42;
    assert(!sampler_direct_admit(42, 1, 0) && reservations == 4);
    sampler_sets[4].lease.users = 0;
    assert(sampler_sets_available(4) == 1);

    reset(32, 1);
    assert(!sampler_set_allowed(4, POOL_SETS));
    PL.set_fence[0] = 41;
    assert(!sampler_direct_admit(42, 1, 0) && !reservations);
    PL.set_fence[0] = 42;
    assert(!sampler_direct_admit(42, 4, 0) && !reservations);
    assert(sampler_direct_admit(42, 3, 0) && allocations == 3);

    reset(5, 0);
    assert(!sampler_direct_admit(42, 3, 0) && !reservations);
    refuse = 1;
    assert(!sampler_direct_admit(42, 1, 0) && reservations == 1 && !allocations);
    refuse = 0;
    assert(!sampler_direct_admit(42, 1, 0) && reservations == 1);
    gfx_counters.frames += NAMED_DIRECT_RETRY;
    fail_driver = 1;
    assert(!sampler_direct_admit(42, 1, 0) && reservations == 2 && !allocations);
    gfx_counters.frames += NAMED_DIRECT_RETRY;
    fail_driver = 0;
    pressure = 1;
    assert(!sampler_direct_admit(42, 1, 0) && allocations == 1 && drops == 1 && !PL.direct_mask && PL.nsets == 4);
    return 0;
}
