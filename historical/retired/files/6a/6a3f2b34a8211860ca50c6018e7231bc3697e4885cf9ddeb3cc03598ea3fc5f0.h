#pragma once

#include "fresh_deps.h"
#include "route_cadence.h"
#include "texture_table_mapping.h"

// Reverse dependencies belong to the desired named projection. Physical publications retain native views
// independently and never receive dirtiness for a later authored or source cut.
typedef struct {
    FreshDeps *ranges;
    uint32_t nodes[VK_POOL_TEX][2];
    uint64_t mapping, gpu_mapping, protection, bytes, images, content, schedule;
    unsigned observation;
    int capture;
} TextureTableWatch;

enum { TABLE_REGION_SHIFT = VK_TEXTURE_TABLE_REGION_SHIFT,
       TABLE_CPU_REGIONS = RT_ADDRESS_LIMIT >> TABLE_REGION_SHIFT,
       TABLE_REGION_COUNT = (RT_GPU_VA_BASE + RT_GPU_VA_SIZE) >> TABLE_REGION_SHIFT };

static void texture_table_watch_regions(uint32_t first, uint32_t last, void *opaque) {
    TextureTableWatch *watch = opaque;
    if (watch->capture) route_cadence_event(watch->observation, first, last, 0);
    if (first >= TABLE_REGION_COUNT || last >= TABLE_REGION_COUNT || last < first) {
        fresh_deps_mark_all(watch->ranges);
        return;
    }
    for (uint32_t region = first; region <= last; region++)
        fresh_deps_observe_mapping(watch->ranges, region, 0);
}

static void texture_table_watch_address(uint64_t address, void *opaque) {
    TextureTableWatch *watch = opaque;
    // The source journal reports residency changes to the candidate chain at this address.
    // Both the authored address and the selected source are registered below.
    if (watch->capture) route_cadence_event(watch->observation, address, 0, 0);
    fresh_deps_mark_start(watch->ranges, address);
}

static void texture_table_watch_range(TextureTableWatch *watch, RcSourceRange range) {
    if (watch->capture) route_cadence_event(watch->observation, range.offset, range.size, range.backing);
    if (range.backing != 1) return;
    if (!range.size || range.offset >= RT_GPU_VA_BASE + RT_GPU_VA_SIZE ||
        range.size > RT_GPU_VA_BASE + RT_GPU_VA_SIZE - range.offset) {
        fresh_deps_mark_all(watch->ranges);
        return;
    }
    fresh_deps_mark_range(watch->ranges, range.offset, range.size);
}

// Each source gets newly queued dependency nodes. The renderer independently counts unique dirty rows.
static void texture_table_watch_census(TextureTableWatch *watch, unsigned source, uint32_t *before) {
    if (!route_cadence_on) return;
    const uint32_t now = fresh_deps_dirty_count(watch->ranges);
    if (now != *before) route_cadence_add(source, now - *before);
    *before = now;
}

static void texture_table_watch_changes(TextureTableWatch *watch) {
    uint32_t before = route_cadence_on ? fresh_deps_dirty_count(watch->ranges) : 0;
    watch->capture = route_cadence_work_capture &&
        __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) % 32 == 13;
    if (watch->capture) watch->observation = CAD_DIRTY_CPU_MAP;
    int complete = mem_mapping_events(&watch->mapping, texture_table_watch_regions, watch);
    texture_table_watch_census(watch, CAD_DIRTY_CPU_MAP, &before);
    if (watch->capture) watch->observation = CAD_DIRTY_GPU_MAP;
    complete &= vk_texture_table_gpu_mapping_events(&watch->gpu_mapping, texture_table_watch_regions, watch);
    texture_table_watch_census(watch, CAD_DIRTY_GPU_MAP, &before);
    if (watch->capture) watch->observation = CAD_DIRTY_PROTECTION;
    complete &= mem_protection_events(&watch->protection, texture_table_watch_regions, watch);
    texture_table_watch_census(watch, CAD_DIRTY_PROTECTION, &before);
    if (watch->capture) watch->observation = CAD_DIRTY_BYTES;
    complete &= vk_mem_dependency_events_locked(&watch->bytes, texture_table_watch_regions, watch);
    texture_table_watch_census(watch, CAD_DIRTY_BYTES, &before);
    if (watch->capture) watch->observation = CAD_DIRTY_ADDRESS;
    complete &= vk_texture_table_source_changes_locked(&watch->images, texture_table_watch_address, watch);
    texture_table_watch_census(watch, CAD_DIRTY_ADDRESS, &before);
    RcRegistry *registry = rc_registry_runtime();
    const uint64_t authority = rc_registry_authority_epoch(registry);
    const uint64_t content_end = rc_registry_change_position(registry);
    const uint64_t schedule_end = rc_registry_schedule_change_position(registry);
    if (watch->content > content_end || watch->schedule > schedule_end) complete = 0;
    if (watch->capture) watch->observation = CAD_DIRTY_CONTENT;
    while (complete && watch->content < content_end) {
        RcRegistryChange events[64];
        int overrun = 0;
        uint32_t n = rc_registry_changes(registry, &watch->content, events,
            content_end - watch->content < 64 ? (uint32_t)(content_end - watch->content) : 64, &overrun);
        if (overrun || !n) { complete = 0; break; }
        for (uint32_t i = 0; i < n; i++) texture_table_watch_range(watch, events[i].range);
    }
    texture_table_watch_census(watch, CAD_DIRTY_CONTENT, &before);
    if (watch->capture) watch->observation = CAD_DIRTY_SCHEDULE;
    while (complete && watch->schedule < schedule_end) {
        RcRegistryScheduleChange events[64];
        int overrun = 0;
        uint32_t n = rc_registry_schedule_changes(registry, &watch->schedule, events,
            schedule_end - watch->schedule < 64 ? (uint32_t)(schedule_end - watch->schedule) : 64, &overrun);
        if (overrun || !n) { complete = 0; break; }
        for (uint32_t i = 0; i < n; i++) texture_table_watch_range(watch, events[i].range);
    }
    texture_table_watch_census(watch, CAD_DIRTY_SCHEDULE, &before);
    // Both event histories must describe one observed epoch. A racing or lost write publication
    // means every retained dependency needs a new finite read at this cut before sealing a table.
    if (!complete || !authority || authority != rc_registry_authority_epoch(registry)) {
        watch->content = content_end;
        watch->schedule = schedule_end;
        fresh_deps_mark_all(watch->ranges);
        texture_table_watch_census(watch, CAD_DIRTY_FALLBACK, &before);
    }
}

static void texture_table_watch_scene(TextureTableWatch *watch, uint32_t epoch) {
    uint32_t count;
    uint32_t before = route_cadence_on ? fresh_deps_dirty_count(watch->ranges) : 0;
    const uint32_t *regions = fresh_deps_regions(watch->ranges, &count);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t observed;
        const uint32_t region = regions[i];
        if (region >= TABLE_CPU_REGIONS) continue;
        int tracked = vk_mem_dependency_region_locked(region, epoch, &observed);
        fresh_deps_observe(watch->ranges, region, observed, tracked);
    }
    texture_table_watch_census(watch, CAD_DIRTY_SCENE, &before);
}

static int texture_table_watch_set(TextureTableWatch *watch, uint32_t id, RcSourceRange authored, RcSourceRange resolved) {
    RcSourceRange ranges[] = {authored, resolved};
    if (rc_range_equal(authored, resolved)) ranges[1] = (RcSourceRange){0};
    for (uint32_t i = 0; i < 2; i++) {
        uint32_t *node = &watch->nodes[id][i];
        if (fresh_deps_matches(watch->ranges, *node, ranges[i].offset, ranges[i].size)) {
            fresh_deps_clean(watch->ranges, *node);
            continue;
        }
        fresh_deps_remove(watch->ranges, *node);
        *node = 0;
        if (!rc_range_valid(ranges[i])) continue;
        *node = fresh_deps_add(watch->ranges, (uintptr_t)id + 1, ranges[i].offset, ranges[i].size);
        if (!*node) return 0;
        fresh_deps_clean(watch->ranges, *node);
    }
    return 1;
}
