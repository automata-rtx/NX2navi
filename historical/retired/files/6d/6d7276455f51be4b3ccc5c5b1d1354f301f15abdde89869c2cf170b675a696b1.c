#include <assert.h>
#include <stdint.h>
#include "resource_core_registry.h"
#include "texture_table_mapping.h"
#define RT_ADDRESS_LIMIT (1ull << 39)
#define RT_GPU_VA_BASE RT_ADDRESS_LIMIT
#define RT_GPU_VA_SIZE (64ull << 30)
#define VK_POOL_TEX 32768
static int nvn_gpu_only(uint64_t address) { return address - RT_GPU_VA_BASE < RT_GPU_VA_SIZE; }
static ResourceEvents texture_table_gpu_mapping;

// The pool topology writer holds pool_lock. Announce only successfully published address ranges,
// including each affected virtual alias when its physical backing is finalized.
static void texture_table_gpu_mapping_note(uint64_t address, uint64_t size) {
    if (!size || !nvn_gpu_only(address) || size > RT_GPU_VA_BASE + RT_GPU_VA_SIZE - address) return;
    resource_events_publish(&texture_table_gpu_mapping, (uint32_t)(address >> VK_TEXTURE_TABLE_REGION_SHIFT),
        (uint32_t)((address + size - 1) >> VK_TEXTURE_TABLE_REGION_SHIFT));
}

int vk_texture_table_gpu_mapping_events(uint64_t *cursor, ResourceEventVisit visit, void *context) {
    return resource_events_read(&texture_table_gpu_mapping, cursor, visit, context);
}


#define quiet_event(name) static int name(uint64_t *cursor, ResourceEventVisit visit, void *context) { \
    (void)cursor; (void)visit; (void)context; return 1; \
}
quiet_event(mem_mapping_events)
quiet_event(mem_protection_events)
quiet_event(vk_mem_dependency_events_locked)
static uint64_t changed_image;
static int vk_texture_table_source_changes_locked(uint64_t *cursor, void (*visit)(uint64_t, void *), void *context) {
    if (!*cursor && changed_image) { ++*cursor; visit(changed_image, context); }
    return 1;
}
static int vk_mem_dependency_region_locked(uint32_t region, uint32_t epoch, uint32_t *version) {
    assert(region < RT_ADDRESS_LIMIT >> VK_TEXTURE_TABLE_REGION_SHIFT);
    *version = epoch;
    return 1;
}
RcRegistry *rc_registry_runtime(void) { return 0; }
uint64_t rc_registry_change_position(RcRegistry *registry) { (void)registry; return 0; }
uint64_t rc_registry_schedule_change_position(RcRegistry *registry) { (void)registry; return 0; }
uint32_t rc_registry_changes(RcRegistry *r, uint64_t *cursor, RcRegistryChange *out, uint32_t cap, int *overflow) {
    (void)r; (void)cursor; (void)out; (void)cap; (void)overflow; return 0;
}
uint32_t rc_registry_schedule_changes(RcRegistry *r, uint64_t *cursor, RcRegistryScheduleChange *out,
                                    uint32_t cap, int *overflow) {
    (void)r; (void)cursor; (void)out; (void)cap; (void)overflow; return 0;
}
#include "texture_table_watch.h"

int main(void) {
    const uint64_t a = RT_GPU_VA_BASE + 0x300000, b = RT_GPU_VA_BASE + 0x900000;
    TextureTableWatch watch = {0};
    watch.ranges = fresh_deps_create(TABLE_REGION_COUNT, TABLE_REGION_SHIFT);
    assert(watch.ranges);
    assert(texture_table_watch_set(&watch, 1, (RcSourceRange){1, a, 65536}, (RcSourceRange){0}));
    assert(texture_table_watch_set(&watch, 2, (RcSourceRange){1, b, 65536}, (RcSourceRange){0}));
    assert(texture_table_watch_set(&watch, 3, (RcSourceRange){1, 0x10000, 65536}, (RcSourceRange){0}));
    texture_table_watch_scene(&watch, 1);
    assert(!fresh_deps_dirty(watch.ranges, watch.nodes[1][0]));
    assert(!fresh_deps_dirty(watch.ranges, watch.nodes[2][0]));
    fresh_deps_clean(watch.ranges, watch.nodes[3][0]);
    texture_table_gpu_mapping_note(a, 65536);
    texture_table_watch_changes(&watch);
    assert(fresh_deps_dirty(watch.ranges, watch.nodes[1][0]));
    assert(!fresh_deps_dirty(watch.ranges, watch.nodes[2][0]) && !fresh_deps_dirty(watch.ranges, watch.nodes[3][0]));
    fresh_deps_clean(watch.ranges, watch.nodes[1][0]);
    changed_image = b;
    texture_table_watch_changes(&watch);
    assert(fresh_deps_dirty(watch.ranges, watch.nodes[2][0]) && !fresh_deps_dirty(watch.ranges, watch.nodes[1][0]));
    fresh_deps_clean(watch.ranges, watch.nodes[2][0]);
    for (uint32_t n = 0; n <= RESOURCE_EVENTS_CAPACITY; ++n) texture_table_gpu_mapping_note(a, 65536);
    texture_table_watch_changes(&watch);
    assert(fresh_deps_dirty(watch.ranges, watch.nodes[1][0]) && fresh_deps_dirty(watch.ranges, watch.nodes[2][0]));
    fresh_deps_destroy(watch.ranges);
}
