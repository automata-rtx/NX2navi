
#include <assert.h>
#include <stdio.h>
#define RC_REGISTRY_SINGLE_THREADED 1
#define rc_registry_runtime unrelated_registry_runtime
#include "resource_core_registry.c"
#undef rc_registry_runtime
static RcRegistry *registry;
static RcRegistry *rc_registry_runtime(void) { return registry; }
#define RT_ADDRESS_LIMIT (UINT64_C(1) << 39)
#define RT_GPU_VA_BASE RT_ADDRESS_LIMIT
#define RT_GPU_VA_SIZE (UINT64_C(1) << 33)
#define VK_POOL_TEX 8
static int events_unchanged(uint64_t *cursor, void (*visit)(uint32_t, uint32_t, void *), void *data) {
    (void)cursor; (void)visit; (void)data;
    return 1;
}
#define mem_mapping_events events_unchanged
#define mem_protection_events events_unchanged
#define vk_mem_dependency_events_locked events_unchanged
#define vk_texture_table_gpu_mapping_events events_unchanged
static int vk_texture_table_source_changes_locked(uint64_t *cursor, void (*visit)(uint64_t, void *), void *data) {
    (void)cursor; (void)visit; (void)data;
    return 1;
}
static int vk_mem_dependency_region_locked(uint32_t region, uint32_t epoch, uint32_t *observed) {
    (void)region; (void)epoch; *observed = 1; return 1;
}
#include "fresh_deps.c"
#include "texture_table_watch.h"
#define OK(x) assert((x) == RC_REGISTRY_OK)
static RcRegistryPosition cut(uint64_t ordinal) { return (RcRegistryPosition){7, ordinal}; }
static unsigned visit(TextureTableWatch *watch) {
    texture_table_watch_changes(watch);
    unsigned selected = 0;
    for (uint32_t node = fresh_deps_first(watch->ranges); node;) {
        uint32_t next = fresh_deps_next(watch->ranges, node);
        selected |= 1u << (fresh_deps_owner(watch->ranges, node) - 1);
        fresh_deps_clean(watch->ranges, node);
        node = next;
    }
    return selected;
}
int main(void) {
    registry = rc_registry_create((RcRegistryConfig){8, 8, 4});
    assert(registry);
    const RcSourceRange a = {1, UINT64_C(0x100080), 64}, b = {1, UINT64_C(0x300080), 64};
    RcRegistryHandle a_handle, b_handle;
    OK(rc_registry_source(registry, 1, a, &a_handle));
    OK(rc_registry_source(registry, 2, b, &b_handle));
    TextureTableWatch watch = {.ranges = fresh_deps_create(TABLE_REGION_COUNT, TABLE_REGION_SHIFT)};
    assert(watch.ranges && texture_table_watch_set(&watch, 0, a, a) && texture_table_watch_set(&watch, 1, b, b));
    OK(rc_registry_declare_through(registry, cut(4)));
    RcRegistryReadObservation read;
    RcRegistryReadSchedule installed;
    OK(rc_registry_observe_at(registry, a_handle, 1, cut(4), &read));
    OK(rc_registry_read_schedule(registry, &read, 1, cut(4), &installed));
    assert(!installed.next_read.scene && !visit(&watch));
    RcRegistryWrite other, future, earlier;
    OK(rc_registry_write_begin_at(registry, b, RC_REGISTRY_BUFFER, cut(21), &other));
    assert(visit(&watch) == 2);
    OK(rc_registry_read_schedule(registry, &read, 1, cut(4), &installed));
    assert(!installed.next_read.scene);
    OK(rc_registry_write_begin_at(registry, a, RC_REGISTRY_BUFFER, cut(17), &future));
    assert(visit(&watch) == 1);
    OK(rc_registry_read_schedule(registry, &read, 1, cut(4), &installed));
    assert(installed.next_read.ordinal == 16);
    OK(rc_registry_write_begin_at(registry, a, RC_REGISTRY_BUFFER, cut(7), &earlier));
    assert(visit(&watch) == 1);
    OK(rc_registry_read_schedule(registry, &read, 1, cut(4), &installed));
    assert(installed.next_read.ordinal == 6);
    OK(rc_registry_declare_through(registry, cut(8)));
    assert(rc_registry_read_schedule(registry, &read, 1, cut(8), &installed) != RC_REGISTRY_OK);
    OK(rc_registry_write_cancel(registry, earlier));
    OK(rc_registry_write_cancel(registry, future));
    OK(rc_registry_write_cancel(registry, other));
    for (unsigned i = 0; i < 12; ++i) {
        OK(rc_registry_write_begin_at(registry, a, RC_REGISTRY_BUFFER, cut(23 + 2 * i), &future));
        OK(rc_registry_write_cancel(registry, future));
    }
    assert(visit(&watch) == 3); // Lost history invalidates both retained source members.
    assert(!visit(&watch));
    fresh_deps_destroy(watch.ranges);
    rc_registry_destroy(registry);
    puts("named typed watcher: disjoint, future, earlier, passed cutoff and lost history passed");
}
