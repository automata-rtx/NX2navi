#pragma once

#include "fresh_deps.h"
#include "texture_table_mapping.h"

// Reverse dependencies belong to the desired named projection. Physical publications retain native views
// independently and never receive dirtiness for a later authored or source cut.
typedef struct {
    FreshDeps *ranges;
    uint32_t nodes[VK_POOL_TEX][2];
    uint64_t mapping, gpu_mapping, protection, bytes, images, content, schedule;
} TextureTableWatch;

enum { TABLE_REGION_SHIFT = VK_TEXTURE_TABLE_REGION_SHIFT,
       TABLE_CPU_REGIONS = RT_ADDRESS_LIMIT >> TABLE_REGION_SHIFT,
       TABLE_REGION_COUNT = (RT_GPU_VA_BASE + RT_GPU_VA_SIZE) >> TABLE_REGION_SHIFT };

static void texture_table_watch_regions(uint32_t first, uint32_t last, void *opaque) {
    TextureTableWatch *watch = opaque;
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
    fresh_deps_mark_start(watch->ranges, address);
}

static void texture_table_watch_range(TextureTableWatch *watch, RcSourceRange range) {
    if (range.backing != 1) return;
    if (!range.size || range.offset >= RT_GPU_VA_BASE + RT_GPU_VA_SIZE ||
        range.size > RT_GPU_VA_BASE + RT_GPU_VA_SIZE - range.offset) {
        fresh_deps_mark_all(watch->ranges);
        return;
    }
    fresh_deps_mark_range(watch->ranges, range.offset, range.size);
}

static void texture_table_watch_changes(TextureTableWatch *watch) {
    int complete = mem_mapping_events(&watch->mapping, texture_table_watch_regions, watch);
    complete &= vk_texture_table_gpu_mapping_events(&watch->gpu_mapping, texture_table_watch_regions, watch);
    complete &= mem_protection_events(&watch->protection, texture_table_watch_regions, watch);
    complete &= vk_mem_dependency_events_locked(&watch->bytes, texture_table_watch_regions, watch);
    complete &= vk_texture_table_source_changes_locked(&watch->images, texture_table_watch_address, watch);
    RcRegistry *registry = rc_registry_runtime();
    const uint64_t authority = rc_registry_authority_epoch(registry);
    const uint64_t content_end = rc_registry_change_position(registry);
    const uint64_t schedule_end = rc_registry_schedule_change_position(registry);
    if (watch->content > content_end || watch->schedule > schedule_end) complete = 0;
    while (complete && watch->content < content_end) {
        RcRegistryChange events[64];
        int overrun = 0;
        uint32_t n = rc_registry_changes(registry, &watch->content, events,
            content_end - watch->content < 64 ? (uint32_t)(content_end - watch->content) : 64, &overrun);
        if (overrun || !n) { complete = 0; break; }
        for (uint32_t i = 0; i < n; i++) texture_table_watch_range(watch, events[i].range);
    }
    while (complete && watch->schedule < schedule_end) {
        RcRegistryScheduleChange events[64];
        int overrun = 0;
        uint32_t n = rc_registry_schedule_changes(registry, &watch->schedule, events,
            schedule_end - watch->schedule < 64 ? (uint32_t)(schedule_end - watch->schedule) : 64, &overrun);
        if (overrun || !n) { complete = 0; break; }
        for (uint32_t i = 0; i < n; i++) texture_table_watch_range(watch, events[i].range);
    }
    // Both event histories must describe one observed epoch. A racing or lost write publication
    // means every retained dependency needs a new finite read at this cut before sealing a table.
    if (!complete || !authority || authority != rc_registry_authority_epoch(registry)) {
        watch->content = content_end;
        watch->schedule = schedule_end;
        fresh_deps_mark_all(watch->ranges);
    }
}

static void texture_table_watch_scene(TextureTableWatch *watch, uint32_t epoch) {
    uint32_t count;
    const uint32_t *regions = fresh_deps_regions(watch->ranges, &count);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t observed;
        const uint32_t region = regions[i];
        if (region >= TABLE_CPU_REGIONS) continue;
        int tracked = vk_mem_dependency_region_locked(region, epoch, &observed);
        fresh_deps_observe(watch->ranges, region, observed, tracked);
    }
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
