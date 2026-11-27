#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include "resource_core_registry.c"
#include "fresh_deps.h"

void plat_mutex_init(PlatMutex *m) { InitializeSRWLock((PSRWLOCK)m); }
void plat_mutex_lock(PlatMutex *m) { AcquireSRWLockExclusive((PSRWLOCK)m); }
void plat_mutex_unlock(PlatMutex *m) { ReleaseSRWLockExclusive((PSRWLOCK)m); }
void plat_cond_init(PlatCond *c) { InitializeConditionVariable((PCONDITION_VARIABLE)c); }
void plat_cond_broadcast(PlatCond *c) { WakeAllConditionVariable((PCONDITION_VARIABLE)c); }
int plat_cond_wait_ns(PlatCond *c, PlatMutex *m, uint64_t ns) {
    return SleepConditionVariableSRW((PCONDITION_VARIABLE)c, (PSRWLOCK)m, (DWORD)(ns / 1000000), 0);
}
void plat_once(PlatOnce *o, void (*fn)(void *), void *arg) {
    if (InterlockedCompareExchange((volatile LONG *)&o->state, 1, 0) == 0) {
        fn(arg);
        InterlockedExchange((volatile LONG *)&o->state, 2);
    } else while (InterlockedCompareExchange((volatile LONG *)&o->state, 2, 2) != 2) Sleep(0);
}

typedef struct {
    FreshDeps *ranges;
    uint64_t mapping, gpu_mapping, protection, bytes, images, content, schedule;
    uint64_t address_ns, address_events;
    unsigned observation;
    int capture, exact;
} TextureTableWatch;
enum { TABLE_REGION_SHIFT = 12, RT_GPU_VA_BASE = 0x400000, RT_GPU_VA_SIZE = 0x400000, NODE_COUNT = 32503 };
enum { CAD_DIRTY_CPU_MAP, CAD_DIRTY_GPU_MAP, CAD_DIRTY_PROTECTION, CAD_DIRTY_BYTES, CAD_DIRTY_SCENE,
       CAD_DIRTY_ADDRESS, CAD_DIRTY_CONTENT, CAD_DIRTY_SCHEDULE, CAD_DIRTY_FALLBACK };
static struct { uint64_t frames; } gfx_counters = {13};
static int route_cadence_on = 1, route_cadence_work_capture;
static RcRegistry *registry;
static unsigned counters[9], repairs, fallback, coverage, hard_changes, soft_changes, loss_mutations;
static RcRegistry *registry_under_test(void) { return registry; }

typedef void (*Visit)(void);
static void texture_table_watch_regions(void) {}
static void texture_table_watch_address(void) {}
static int no_events(uint64_t *cursor, Visit visit, TextureTableWatch *watch) {
    (void)cursor; (void)visit; (void)watch; return 1;
}
static int mem_mapping_events(uint64_t *cursor, Visit visit, TextureTableWatch *watch) {
    return no_events(cursor, visit, watch) && !loss_mutations;
}
#define vk_texture_table_gpu_mapping_events no_events
#define mem_protection_events no_events
#define vk_mem_dependency_events_locked no_events
#define vk_texture_table_source_changes_locked no_events
static int texture_table_precise_epoch(void) { return 0; }
static int texture_table_epoch_refresh(TextureTableWatch *watch, uint32_t epoch, int new_epoch) {
    (void)watch; (void)epoch; (void)new_epoch; return 1;
}
static void route_cadence_event(unsigned cause, uint64_t a, uint64_t b, uint64_t c) {
    (void)cause; (void)a; (void)b; (void)c;
}
static void route_cadence_add(unsigned cause, uint64_t delta) { counters[cause] += (unsigned)delta; }
static uint64_t kern_now_ns(void) { return 0; }
static uint64_t vk_texture_table_source_serial_locked(void) { return 0; }
void rt_log(const char *format, ...) {
    va_list args;
    va_start(args, format);
    assert(va_arg(args, unsigned long long) == 13);
    if (strstr(format, "authority repair")) {
        (void)va_arg(args, unsigned);
        repairs += va_arg(args, unsigned);
        coverage += va_arg(args, unsigned);
        hard_changes += va_arg(args, unsigned);
        soft_changes += va_arg(args, unsigned);
    } else ++fallback;
    va_end(args);
}

typedef enum { NO_MUTATION, HARD, SOFT, CANONICAL, GUARD, OUTSIDE, POISON, OVERFLOW, HOLE, ROLLOVER, HARD_PAIR } Mutation;
typedef struct { Mutation kind; uint32_t node; } Event;
static Event before_mismatch, after_mismatch, after_snapshot;
static uint64_t captured_content;

static RcSourceRange node_range(uint32_t i) {
    return (RcSourceRange){RC_GUEST_COMPATIBILITY_BACKING, 0x4000 + (uint64_t)i * 32, 24};
}

static DWORD WINAPI mutate(void *opaque) {
    const Event event = *(const Event *)opaque;
    RcSourceRange range = node_range(event.node);
    range.offset += 8;
    range.size = 4;
    RcRegistryWrite ticket;
    switch (event.kind) {
    case HARD:
        assert(rc_registry_cpu_changed(registry, range) == RC_REGISTRY_OK);
        break;
    case HARD_PAIR:
        assert(rc_registry_cpu_changed(registry, range) == RC_REGISTRY_OK);
        assert(rc_registry_cpu_changed(registry, node_range(event.node + 1)) == RC_REGISTRY_OK);
        break;
    case SOFT:
        assert(rc_registry_write_begin_at(registry, range, RC_REGISTRY_BUFFER,
                                           (RcRegistryPosition){1, 1}, &ticket) == RC_REGISTRY_OK);
        break;
    case CANONICAL:
        range.backing = 2;
        assert(rc_registry_cpu_changed(registry, range) == RC_REGISTRY_OK);
        break;
    case GUARD:
        assert(rc_registry_write_guard_begin_at(registry, RC_REGISTRY_UNKNOWN,
                                                 (RcRegistryPosition){1, 1}, &ticket) == RC_REGISTRY_OK);
        break;
    case OUTSIDE:
        range.offset = RT_GPU_VA_BASE + RT_GPU_VA_SIZE;
        assert(rc_registry_cpu_changed(registry, range) == RC_REGISTRY_OK);
        break;
    case POISON:
        rc_registry_fail_closed(registry);
        break;
    case OVERFLOW:
        for (unsigned i = 0; i <= RC_REGISTRY_RECENT_AUTHORITY_CHANGES; ++i)
            assert(rc_registry_cpu_changed(registry, range) == RC_REGISTRY_OK);
        break;
    case HOLE: {
        assert(rc_registry_cpu_changed(registry, range) == RC_REGISTRY_OK);
        lock_registry(registry);
        const uint64_t epoch = rc_registry_authority_epoch(registry);
        registry->recent_authority_epochs[epoch % RC_REGISTRY_RECENT_AUTHORITY_CHANGES] = 0;
        unlock_registry(registry);
        break;
    }
    case ROLLOVER:
        assert(rc_registry_cpu_changed(registry, range) == RC_REGISTRY_OK);
        assert(!rc_registry_authority_epoch(registry));
        break;
    case NO_MUTATION:
        break;
    }
    return 0;
}

static void trigger(Event *event) {
    if (event->kind == NO_MUTATION) return;
    const HANDLE thread = CreateThread(NULL, 0, mutate, event, 0, NULL);
    assert(thread && WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0);
    assert(CloseHandle(thread));
    *event = (Event){0};
}

static uint64_t observe_content_position(RcRegistry *r) {
    captured_content = rc_registry_change_position(r);
    trigger(&before_mismatch);
    return captured_content;
}

static uint64_t observe_authority_history(RcRegistry *r, uint64_t before, uint64_t observed,
        RcRegistryAuthorityChange changes[RC_REGISTRY_RECENT_AUTHORITY_CHANGES], uint32_t *count) {
    trigger(&after_mismatch);
    const uint64_t snapshot = rc_registry_recent_authority_changes(r, before, observed, changes, count);
    trigger(&after_snapshot);
    return snapshot;
}

#include "authority_watch_impl.h"

static unsigned run_watch(int original, int exact, Mutation mutation, Mutation concurrent, Mutation later,
                          unsigned expect, unsigned epoch_count) {
    registry = rc_registry_create((RcRegistryConfig){32, 32, 4});
    assert(registry && !registry->read_cohorts);
    TextureTableWatch watch = {.ranges = fresh_deps_create_start_indexed(2048, TABLE_REGION_SHIFT), .exact = exact};
    assert(watch.ranges);
    uint32_t nodes[NODE_COUNT];
    for (size_t i = 0; i < NODE_COUNT; ++i) {
        const RcSourceRange range = node_range((uint32_t)i);
        // The first and tenth nodes model distinct authored and resolved ranges for one cell.
        nodes[i] = fresh_deps_add(watch.ranges, i == 9 ? 1 : i + 1, range.offset, range.size);
        assert(nodes[i]);
        fresh_deps_clean(watch.ranges, nodes[i]);
    }
    assert(!fresh_deps_dirty_count(watch.ranges));
    for (unsigned i = 0; i < 16; ++i) {
        RcRegistrySource source = {0};
        assert(rc_registry_source_acquire(registry, 100 + i, node_range(i), &source) == RC_REGISTRY_OK);
    }
    watch.content = rc_registry_change_position(registry);
    watch.schedule = rc_registry_schedule_change_position(registry);
    repairs = fallback = coverage = hard_changes = soft_changes = 0;
    memset(counters, 0, sizeof counters);
    before_mismatch = (Event){mutation, 0};
    after_mismatch = (Event){concurrent, 9};
    after_snapshot = (Event){later, 11};
    if (mutation == ROLLOVER) __atomic_store_n(&registry->authority_epoch, UINT64_MAX, __ATOMIC_RELEASE);
    if (original) base_watch(&watch, 1, 0);
    else texture_table_watch_changes(&watch, 1, 0);
    assert(watch.content == captured_content);
    const unsigned dirty = fresh_deps_dirty_count(watch.ranges);
    if (dirty != expect || coverage != epoch_count)
        fprintf(stderr, "watch original=%d mutation=%d concurrent=%d dirty=%u/%u coverage=%u/%u\n",
                original, mutation, concurrent, dirty, expect, coverage, epoch_count);
    assert(dirty == expect && coverage == epoch_count);
    assert(repairs == (expect && expect < NODE_COUNT));
    assert(fallback == (expect == NODE_COUNT));
    assert(counters[CAD_DIRTY_FALLBACK] == (fallback ? NODE_COUNT : 0));
    if (repairs) {
        assert(fresh_deps_dirty(watch.ranges, nodes[0]));
        assert(fresh_deps_dirty(watch.ranges, nodes[9]) == (concurrent != NO_MUTATION));
        assert(!fresh_deps_dirty(watch.ranges, nodes[11]));
        assert(hard_changes + soft_changes == epoch_count);
        if (later != NO_MUTATION) {
            assert(rc_registry_change_position(registry) > watch.content);
            texture_table_watch_changes(&watch, 1, 0);
            assert(fresh_deps_dirty(watch.ranges, nodes[11]));
            assert(watch.content == rc_registry_change_position(registry));
        }
    }
    fresh_deps_destroy(watch.ranges);
    rc_registry_destroy(registry);
    return dirty;
}

int main(void) {
    const unsigned broad = run_watch(1, 1, HARD, NO_MUTATION, NO_MUTATION, NODE_COUNT, 0);
    const unsigned one = run_watch(0, 1, HARD, NO_MUTATION, NO_MUTATION, 1, 1);
    const unsigned concurrent = run_watch(0, 1, HARD_PAIR, SOFT, HARD, 3, 3);
    run_watch(0, 1, NO_MUTATION, NO_MUTATION, NO_MUTATION, 0, 0);
    for (Mutation m = CANONICAL; m <= ROLLOVER; ++m) {
        if (m == POISON || m == ROLLOVER)
            run_watch(0, 1, m, NO_MUTATION, NO_MUTATION, NODE_COUNT, 0);
        else
            run_watch(0, 1, m, NO_MUTATION, NO_MUTATION, NODE_COUNT, m <= OUTSIDE ? 1 : 0);
    }
    run_watch(0, 0, HARD, NO_MUTATION, NO_MUTATION, NODE_COUNT, 1);
    loss_mutations = 1;
    run_watch(0, 1, HARD, NO_MUTATION, NO_MUTATION, NODE_COUNT, 0);
    loss_mutations = 0;
    printf("Real registry + freshness index dirty counts: old %u, +1 %u, +3 moving snapshot %u.\n",
           broad, one, concurrent);
    printf("Recent authority journal: %zu backing/offset/size bytes, 1 hard byte, %zu epoch tag bytes written "
           "per advance with no live cohort. Storage: %zu new bytes.\n", sizeof(RcSourceRange), sizeof(uint64_t),
           sizeof registry->recent_authority_epochs);
}
