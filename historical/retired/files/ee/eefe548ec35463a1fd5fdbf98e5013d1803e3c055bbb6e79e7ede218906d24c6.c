
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

enum { RC_BUDGET_COMMIT = 1, RC_BUDGET_GPU_FIRST = 3, RC_BUDGET_GPU_HEAPS = 4,
       RC_ADMISSION_MAX_DOMAINS = RC_BUDGET_GPU_FIRST+RC_BUDGET_GPU_HEAPS,
       VK_MEMORY_HEAP_DEVICE_LOCAL_BIT = 1 };
typedef struct { uint64_t amount[RC_ADMISSION_MAX_DOMAINS]; } RcAdmissionVector;
typedef struct { RcAdmissionVector free, total; unsigned known_mask; } Sample;
typedef struct { Sample sample; RcAdmissionVector available; } RcBudgetSnapshot;
typedef struct { unsigned reclaim, blocked_mask; } RcBudgetProgress;
typedef struct { struct { unsigned memoryHeapCount; struct { unsigned flags; } memoryHeaps[4]; } mem_props; } VkCtx;
typedef struct { uint64_t over, commit, used, budget; } TexturePressure;
static _Thread_local const TexturePressure *texture_pressure_cut;
static VkCtx ctx;
static RcBudgetSnapshot observation;
static RcAdmissionVector submitted;
static unsigned calls;
static VkCtx *vk_ctx(void) { return &ctx; }
static void resource_core_budget_snapshot(RcBudgetSnapshot *out) { *out = observation; }
static int rt_knob(const char *k, const char *fallback) { (void)k; (void)fallback; return 0; }
static void rt_log(const char *f, ...) { (void)f; }
static void resource_core_budget_service(int required, const RcAdmissionVector *wanted, RcBudgetProgress *progress) {
    assert(required && texture_pressure_cut);
    submitted = *wanted;
    ++calls;
    *progress = (RcBudgetProgress){0};
}
static uint64_t texture_pressure_peak(uint64_t available, uint64_t shortage) {
    return shortage <= UINT64_MAX - available ? available + shortage : UINT64_MAX;
}

static void texture_pressure_service(const TexturePressure *cut) {
    if (!cut->over && !cut->commit) return;
    VkCtx *c = vk_ctx();
    if (!c) return;
    RcBudgetSnapshot observed;
    resource_core_budget_snapshot(&observed);
    RcAdmissionVector peak = {{0}};
    if (cut->commit && (observed.sample.known_mask & (1u << RC_BUDGET_COMMIT)))
        peak.amount[RC_BUDGET_COMMIT] = texture_pressure_peak(observed.available.amount[RC_BUDGET_COMMIT], cut->commit);
    // The texture policy measures device-local pressure in aggregate. Send the request to the fullest
    // observed local heap; the budget still treats unrelated heaps and pending releases independently.
    unsigned selected = RC_ADMISSION_MAX_DOMAINS;
    long double fullest = -1;
    if (cut->over) for (unsigned heap = 0; heap < c->mem_props.memoryHeapCount && heap < RC_BUDGET_GPU_HEAPS; ++heap) {
        const unsigned d = RC_BUDGET_GPU_FIRST + heap;
        const uint64_t total = observed.sample.total.amount[d];
        if (!(c->mem_props.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ||
            !(observed.sample.known_mask & (1u << d)) || !total) continue;
        const long double fraction = (long double)observed.sample.free.amount[d] / total;
        if (selected == RC_ADMISSION_MAX_DOMAINS || fraction < fullest) selected = d, fullest = fraction;
    }
    if (selected != RC_ADMISSION_MAX_DOMAINS)
        peak.amount[selected] = texture_pressure_peak(observed.available.amount[selected], cut->over);
    if (!peak.amount[RC_BUDGET_COMMIT] && selected == RC_ADMISSION_MAX_DOMAINS) return;
    RcBudgetProgress progress;
    texture_pressure_cut = cut;
    resource_core_budget_service(1, &peak, &progress);
    texture_pressure_cut = NULL;
    if (rt_knob("TEXTURE_PRESSURE_TRACE", "0")) {
        static unsigned reports;
        if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) < 12)
            rt_log("resource-core texture pressure domain=%u gpu=%llu commit=%llu result=%#x remaining=%#x",
                   selected, (unsigned long long)cut->over, (unsigned long long)cut->commit,
                   progress.reclaim, progress.blocked_mask);
    }
}


int main(void) {
    enum { GPU0 = RC_BUDGET_GPU_FIRST, GPU1, UNKNOWN };
    ctx.mem_props.memoryHeapCount = 3;
    for (int i = 0; i < 3; ++i) ctx.mem_props.memoryHeaps[i].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    observation.sample.known_mask = (1u << RC_BUDGET_COMMIT) | (1u << GPU0) | (1u << GPU1);
    observation.sample.total.amount[GPU0] = observation.sample.total.amount[GPU1] = 1000;
    observation.sample.free.amount[GPU0] = 300;
    observation.sample.free.amount[GPU1] = 200;
    observation.available.amount[RC_BUDGET_COMMIT] = 99;
    observation.available.amount[GPU1] = 55;
    texture_pressure_service(&(TexturePressure){100, 5, 0, 0});
    assert(calls == 1 && !texture_pressure_cut && submitted.amount[RC_BUDGET_COMMIT] == 104);
    assert(submitted.amount[GPU0] == 0 && submitted.amount[GPU1] == 155 && submitted.amount[UNKNOWN] == 0);
    texture_pressure_service(&(TexturePressure){0});
    assert(calls == 1);
    observation.sample.known_mask = 0;
    texture_pressure_service(&(TexturePressure){100, 5, 0, 0});
    assert(calls == 1);
    assert(texture_pressure_peak(UINT64_MAX-2, 9) == UINT64_MAX);
    puts("texture pressure: selected one known local heap and system commit; skipped zero and unknown; disjoint heaps preserved");
}
