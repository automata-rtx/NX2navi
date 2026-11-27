#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct { unsigned dirty, resets; } FreshDeps;
typedef struct { uint64_t id; } RcSourceRange;
typedef struct { RcSourceRange range; } RcRegistryChange, RcRegistryScheduleChange;
typedef struct {
    uint64_t schedule_sequence;
    struct { uint32_t records; } capacity;
    struct { int fail_closed; } stats;
    RcRegistryScheduleChange schedule_changes[4];
} RcRegistry;
typedef struct {
    FreshDeps *ranges;
    uint64_t mapping, gpu_mapping, protection, bytes, images, content, schedule;
    uint64_t address_ns, address_events;
    int capture;
    unsigned observation;
} TextureTableWatch;

enum { CAD_DIRTY_CPU_MAP, CAD_DIRTY_GPU_MAP, CAD_DIRTY_PROTECTION, CAD_DIRTY_BYTES, CAD_DIRTY_SCENE,
       CAD_DIRTY_ADDRESS, CAD_DIRTY_CONTENT, CAD_DIRTY_SCHEDULE, CAD_DIRTY_FALLBACK };
static struct { uint64_t frames; } gfx_counters = {13};
static int route_cadence_on = 1, route_cadence_work_capture = 1;
static RcRegistry registry;
static unsigned failed_channels, authority_reads, reported, report_count, cadence[9], visits;
static int empty_content, content_overrun, precise_epoch;
static uint64_t first_authority, next_authority, content_end, schedule_end;

typedef void (*Visit)(void);
static void texture_table_watch_regions(void) {}
static void texture_table_watch_address(void) {}
static int walk(unsigned channel, uint64_t *cursor) {
    visits = visits * 10 + channel + 1;
    ++*cursor;
    return !(failed_channels & (1u << channel));
}
#define HISTORY(name, channel) \
    static int name(uint64_t *cursor, Visit visit, TextureTableWatch *watch) { \
        (void)visit; (void)watch; return walk(channel, cursor); \
    }
HISTORY(mem_mapping_events, 0)
HISTORY(vk_texture_table_gpu_mapping_events, 1)
HISTORY(mem_protection_events, 2)
HISTORY(vk_mem_dependency_events_locked, 3)
HISTORY(vk_texture_table_source_changes_locked, 4)
#undef HISTORY

static int texture_table_precise_epoch(void) { return precise_epoch; }
static int texture_table_epoch_refresh(TextureTableWatch *watch, uint32_t epoch, int new_epoch) {
    (void)epoch; (void)new_epoch; return walk(3, &watch->bytes);
}
static void texture_table_watch_range(TextureTableWatch *watch, RcSourceRange range) {
    watch->ranges->dirty += !!range.id;
}
static void texture_table_watch_census(TextureTableWatch *watch, unsigned source, uint32_t *before) {
    if (route_cadence_on) cadence[source] += watch->ranges->dirty - *before, *before = watch->ranges->dirty;
}
static unsigned fresh_deps_dirty_count(FreshDeps *ranges) { return ranges->dirty; }
static void fresh_deps_mark_all(FreshDeps *ranges) { ranges->dirty = 100, ++ranges->resets; }
static uint64_t kern_now_ns(void) { return 100; }
static uint64_t vk_texture_table_source_serial_locked(void) { return 1; }
static RcRegistry *rc_registry_runtime(void) { return &registry; }
static uint64_t rc_registry_authority_epoch(RcRegistry *r) { (void)r; return authority_reads++ ? next_authority : first_authority; }
static uint64_t rc_registry_change_position(RcRegistry *r) { (void)r; return content_end; }
static uint64_t rc_registry_schedule_change_position(RcRegistry *r) { (void)r; return schedule_end; }
static uint32_t rc_registry_changes(RcRegistry *r, uint64_t *cursor, RcRegistryChange *out,
                                   uint32_t capacity, int *overflow) {
    (void)r;
    *overflow = content_overrun;
    if (empty_content) return 0;
    for (uint32_t i = 0; i < capacity; ++i) out[i].range.id = ++*cursor;
    return capacity;
}
static void lock_registry(RcRegistry *r) { (void)r; }
static void unlock_registry(RcRegistry *r) { (void)r; }
static void rt_log(const char *format, ...) {
    va_list args;
    va_start(args, format);
    assert(va_arg(args, unsigned long long) == 13);
    reported = va_arg(args, unsigned);
    ++report_count;
    va_end(args);
}

#include "watch_loss_impl.h"

static void compare(uint64_t content, uint64_t schedule, unsigned expected) {
    FreshDeps a = {0}, b = {0};
    TextureTableWatch baseline = {.ranges = &a, .content = content, .schedule = schedule};
    TextureTableWatch candidate = {.ranges = &b, .content = content, .schedule = schedule};
    authority_reads = visits = reported = report_count = 0;
    memset(cadence, 0, sizeof cadence);
    base_watch(&baseline, 1, precise_epoch);
    assert(!reported && !report_count);
    const unsigned baseline_reads = authority_reads, baseline_visits = visits;
    unsigned baseline_cadence[9];
    memcpy(baseline_cadence, cadence, sizeof cadence);
    authority_reads = visits = 0;
    memset(cadence, 0, sizeof cadence);
    texture_table_watch_changes(&candidate, 1, precise_epoch);
    assert(reported == (route_cadence_on ? expected : 0));
    assert(report_count == (route_cadence_on && expected ? 1u : 0u));
    assert(a.dirty == b.dirty && a.resets == b.resets && b.resets == (expected != 0));
    assert(baseline_reads == authority_reads && baseline_visits == visits && visits == 12345);
    assert(!memcmp(baseline_cadence, cadence, sizeof cadence));
    assert(baseline.mapping == candidate.mapping && baseline.gpu_mapping == candidate.gpu_mapping &&
           baseline.protection == candidate.protection && baseline.bytes == candidate.bytes &&
           baseline.images == candidate.images && baseline.content == candidate.content &&
           baseline.schedule == candidate.schedule && baseline.observation == candidate.observation &&
           baseline.capture == candidate.capture);
}

int main(void) {
    first_authority = next_authority = 1;
    content_end = schedule_end = registry.schedule_sequence = 1;
    registry.capacity.records = 4;
    registry.schedule_changes[0].range.id = 1;
    compare(0, 0, 0);
    for (unsigned i = 0; i < 5; ++i) {
        failed_channels = 1u << i;
        compare(0, 0, failed_channels);
    }
    precise_epoch = 1;
    failed_channels = TABLE_WATCH_BYTE_LOSS | TABLE_WATCH_ADDRESS_LOSS;
    compare(0, 0, failed_channels);
    failed_channels = 0;
    compare(2, 2, TABLE_WATCH_CONTENT_BACKWARD | TABLE_WATCH_SCHEDULE_BACKWARD);
    content_overrun = 1;
    compare(0, 0, TABLE_WATCH_CONTENT_OVERRUN);
    content_overrun = 0;
    empty_content = 1;
    compare(0, 0, TABLE_WATCH_CONTENT_EMPTY);
    empty_content = 0;
    registry.schedule_sequence = 8;
    compare(0, 0, TABLE_WATCH_SCHEDULE_OVERRUN);
    registry.stats.fail_closed = 1;
    compare(0, 0, TABLE_WATCH_SCHEDULE_OVERRUN | TABLE_WATCH_SCHEDULE_FAIL_CLOSED);
    registry.stats.fail_closed = 0;
    registry.schedule_sequence = 0;
    compare(0, 0, TABLE_WATCH_SCHEDULE_EMPTY);
    schedule_end = 2;
    compare(0, 1, TABLE_WATCH_SCHEDULE_BACKWARD | TABLE_WATCH_SCHEDULE_EMPTY);
    schedule_end = registry.schedule_sequence = 1;
    first_authority = 0;
    compare(0, 0, TABLE_WATCH_AUTHORITY_MISSING);
    first_authority = 2;
    compare(0, 0, TABLE_WATCH_AUTHORITY_CHANGED);
    route_cadence_on = 0;
    compare(0, 0, TABLE_WATCH_AUTHORITY_CHANGED);
    puts("Watch fallback preserves original policy and reports exact branch causes.");
}
