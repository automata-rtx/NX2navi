#pragma once

#include "fresh_deps.h"
#include "route_cadence.h"
#include "texture_table_mapping.h"
#include "texture_address_history.h"

// Reverse dependencies belong to the desired named projection. Physical publications retain native views
// independently and never receive dirtiness for a later authored or source cut.
typedef struct {
    FreshDeps *ranges;
    uint32_t nodes[VK_POOL_TEX][2];
    uint64_t mapping, gpu_mapping, protection, bytes, images, content, schedule, byte_serial;
    uint64_t address_events, address_visits, shared_choices, address_ns;
    uint64_t group_topology, group_authority;
    int (*address_affected)(uintptr_t, void *);
    int (*address_history)(uintptr_t, void *);
    int use_address_history;
    int use_mapping_cache;
    void (*address_grouped)(uint64_t, VkTextureTableAddressBatch *);
    unsigned observation;
    int capture, exact;
} TextureTableWatch;

enum { TABLE_REGION_SHIFT = VK_TEXTURE_TABLE_REGION_SHIFT,
       TABLE_CPU_REGIONS = RT_ADDRESS_LIMIT >> TABLE_REGION_SHIFT,
       TABLE_REGION_COUNT = (RT_GPU_VA_BASE + RT_GPU_VA_SIZE) >> TABLE_REGION_SHIFT };

uint64_t vk_mem_texture_dependency_snapshot_locked(const uint32_t *regions, uint32_t count, uint32_t epoch);
int vk_mem_texture_dependency_pages_locked(uint32_t region, uint32_t after, uint32_t epoch,
                                          void (*visit)(uint64_t, uint64_t, void *), void *user);

typedef struct {
    TextureTableWatch *watch;
    uint32_t epoch;
} TextureTableEpoch;

static struct {
    uint64_t batched_queries, clean_regions, exact_regions, broad_regions, page_ranges, bytes, broad_nodes, window;
} table_epoch_stats;

static int texture_table_precise_epoch(void) {
    static int mode;
    if (!mode) mode = rt_knob("TEXTURE_PRECISE_EPOCH", "1") == 1 ? 1 : -1;
    return mode > 0;
}

static void texture_table_epoch_range(uint64_t address, uint64_t size, void *opaque) {
    TextureTableEpoch *epoch = opaque;
    fresh_deps_mark_range(epoch->watch->ranges, address, size);
    table_epoch_stats.page_ranges++;
    table_epoch_stats.bytes += size;
}

static void texture_table_epoch_observe(TextureTableEpoch *epoch, uint32_t region) {
    uint32_t previous, version;
    const int certified = fresh_deps_region_snapshot(epoch->watch->ranges, region, &previous);
    if (certified < 0) return;
    const int tracked = vk_mem_dependency_region_locked(region, epoch->epoch, &version);
    if (certified && tracked && previous == version && vk_mem_dependency_serial()) {
        table_epoch_stats.clean_regions++;
        return;
    }
    if (certified && tracked &&
        vk_mem_texture_dependency_pages_locked(region, previous, epoch->epoch, texture_table_epoch_range, epoch)) {
        fresh_deps_accept_snapshot(epoch->watch->ranges, region, version);
        table_epoch_stats.exact_regions++;
    } else {
        table_epoch_stats.broad_nodes += fresh_deps_observe(epoch->watch->ranges, region, version,
                                                           tracked && vk_mem_dependency_serial());
        table_epoch_stats.broad_regions++;
    }
}

static void texture_table_epoch_event(uint32_t first, uint32_t last, void *opaque) {
    TextureTableEpoch *epoch = opaque;
    if (first > last || last >= TABLE_CPU_REGIONS) {
        fresh_deps_mark_all(epoch->watch->ranges);
        return;
    }
    for (uint32_t region = first; region <= last; ++region) texture_table_epoch_observe(epoch, region);
}

static int texture_table_epoch_refresh(TextureTableWatch *watch, uint32_t epoch, int new_epoch) {
    const uint64_t serial = vk_mem_dependency_serial();
    if (!new_epoch && serial && watch->byte_serial == serial) return 1;
    TextureTableEpoch cutoff = {watch, epoch};
    vk_mem_gen_lock();
    if (new_epoch) {
        uint32_t count;
        const uint32_t *regions = fresh_deps_regions(watch->ranges, &count);
        table_epoch_stats.batched_queries += vk_mem_texture_dependency_snapshot_locked(regions, count, epoch);
        for (uint32_t i = 0; i < count && regions[i] < TABLE_CPU_REGIONS; ++i)
            texture_table_epoch_observe(&cutoff, regions[i]);
    }
    const int complete = vk_mem_dependency_events_locked(&watch->bytes, texture_table_epoch_event, &cutoff);
    watch->byte_serial = complete ? vk_mem_dependency_serial() : 0;
    vk_mem_gen_unlock();
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (frame / 60 != table_epoch_stats.window) {
        table_epoch_stats.window = frame / 60;
        rt_log("resource-core texture-precise-epoch frame=%llu cumulative_queries=%llu clean_regions=%llu "
               "exact_regions=%llu broad_regions=%llu changed_page_ranges=%llu changed_page_bytes=%llu broad_nodes=%llu",
            (unsigned long long)frame, (unsigned long long)table_epoch_stats.batched_queries,
            (unsigned long long)table_epoch_stats.clean_regions, (unsigned long long)table_epoch_stats.exact_regions,
            (unsigned long long)table_epoch_stats.broad_regions, (unsigned long long)table_epoch_stats.page_ranges,
            (unsigned long long)table_epoch_stats.bytes, (unsigned long long)table_epoch_stats.broad_nodes);
    }
    return complete;
}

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
    if (watch->exact) {
        VkTextureTableAddressBatch batch = {0};
        const int observe = watch->address_history && !watch->address_grouped &&
            vk_texture_table_address_history_begin(&batch, watch->use_address_history);
        const int cache = watch->use_mapping_cache && !watch->address_history && !watch->address_grouped &&
            vk_texture_table_mapping_cache_begin();
        if (watch->address_grouped) watch->address_grouped(address, &batch);
        fresh_deps_mark_start_if(watch->ranges, address, observe ? watch->address_history : watch->address_affected, &batch);
        if (observe) vk_texture_table_address_history_end(&batch);
        if (cache) vk_texture_table_mapping_cache_end();
        if (route_cadence_on) watch->shared_choices += batch.shared;
    }
    else if (address < RT_GPU_VA_BASE + RT_GPU_VA_SIZE) {
        uint32_t region = (uint32_t)(address >> TABLE_REGION_SHIFT);
        // Work sample is already recorded with its source address above.
        fresh_deps_observe_mapping(watch->ranges, region, 0);
    }
    if (route_cadence_on) ++watch->address_visits;
}

static void texture_table_watch_range(TextureTableWatch *watch, RcSourceRange range) {
    if (watch->capture) route_cadence_event(watch->observation, range.offset, range.size, range.backing);
    if (range.backing != 1) return;
    if (!range.size || range.offset >= RT_GPU_VA_BASE + RT_GPU_VA_SIZE ||
        range.size > RT_GPU_VA_BASE + RT_GPU_VA_SIZE - range.offset) {
        fresh_deps_mark_all(watch->ranges);
        return;
    }
    if (watch->exact) fresh_deps_mark_range(watch->ranges, range.offset, range.size);
    else for (uint32_t region = range.offset >> TABLE_REGION_SHIFT,
             last = (range.offset + range.size - 1) >> TABLE_REGION_SHIFT; region <= last; ++region)
        fresh_deps_observe_mapping(watch->ranges, region, 0);
}

// Each source gets newly queued dependency nodes. The renderer independently counts unique dirty rows.
static void texture_table_watch_census(TextureTableWatch *watch, unsigned source, uint32_t *before) {
    if (!route_cadence_on) return;
    const uint32_t now = fresh_deps_dirty_count(watch->ranges);
    if (now != *before) route_cadence_add(source, now - *before);
    *before = now;
}

enum {
    TABLE_WATCH_CPU_MAP_LOSS = 1u << 0,
    TABLE_WATCH_GPU_MAP_LOSS = 1u << 1,
    TABLE_WATCH_PROTECTION_LOSS = 1u << 2,
    TABLE_WATCH_BYTE_LOSS = 1u << 3,
    TABLE_WATCH_ADDRESS_LOSS = 1u << 4,
    TABLE_WATCH_CONTENT_BACKWARD = 1u << 5,
    TABLE_WATCH_SCHEDULE_BACKWARD = 1u << 6,
    TABLE_WATCH_CONTENT_OVERRUN = 1u << 7,
    TABLE_WATCH_SCHEDULE_OVERRUN = 1u << 8,
    TABLE_WATCH_CONTENT_EMPTY = 1u << 9,
    TABLE_WATCH_SCHEDULE_EMPTY = 1u << 10,
    TABLE_WATCH_SCHEDULE_FAIL_CLOSED = 1u << 11,
    TABLE_WATCH_AUTHORITY_MISSING = 1u << 12,
    TABLE_WATCH_AUTHORITY_CHANGED = 1u << 13,
};

static void texture_table_watch_report_loss(const TextureTableWatch *watch, unsigned loss,
        uint64_t content_first, uint64_t content_end, uint64_t schedule_first, uint64_t schedule_end,
        uint64_t authority, uint64_t observed_authority) {
    // The texture lock serializes these calls. Report only the original blanket fallback.
    static unsigned reports;
    if (reports >= 128) return;
    ++reports;
    rt_log("texture table watch fallback frame=%llu loss=%#x content=%llu/%llu/%llu schedule=%llu/%llu/%llu "
           "authority=%llu/%llu log_capped=%u",
        (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), loss,
        (unsigned long long)content_first, (unsigned long long)watch->content, (unsigned long long)content_end,
        (unsigned long long)schedule_first, (unsigned long long)watch->schedule, (unsigned long long)schedule_end,
        (unsigned long long)authority, (unsigned long long)observed_authority, reports == 128);
}

static void texture_table_watch_changes(TextureTableWatch *watch, uint32_t epoch, int new_epoch) {
    uint32_t before = route_cadence_on ? fresh_deps_dirty_count(watch->ranges) : 0;
    watch->capture = route_cadence_work_capture &&
        __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) % 32 == 13;
    if (watch->capture) watch->observation = CAD_DIRTY_CPU_MAP;
    unsigned loss = mem_mapping_events(&watch->mapping, texture_table_watch_regions, watch) ?
        0 : TABLE_WATCH_CPU_MAP_LOSS;
    texture_table_watch_census(watch, CAD_DIRTY_CPU_MAP, &before);
    if (watch->capture) watch->observation = CAD_DIRTY_GPU_MAP;
    if (!vk_texture_table_gpu_mapping_events(&watch->gpu_mapping, texture_table_watch_regions, watch))
        loss |= TABLE_WATCH_GPU_MAP_LOSS;
    texture_table_watch_census(watch, CAD_DIRTY_GPU_MAP, &before);
    if (watch->capture) watch->observation = CAD_DIRTY_PROTECTION;
    if (!mem_protection_events(&watch->protection, texture_table_watch_regions, watch))
        loss |= TABLE_WATCH_PROTECTION_LOSS;
    texture_table_watch_census(watch, CAD_DIRTY_PROTECTION, &before);
    if (watch->capture) watch->observation = CAD_DIRTY_BYTES;
    const int bytes_complete = texture_table_precise_epoch() ? texture_table_epoch_refresh(watch, epoch, new_epoch) :
        vk_mem_dependency_events_locked(&watch->bytes, texture_table_watch_regions, watch);
    if (!bytes_complete) loss |= TABLE_WATCH_BYTE_LOSS;
    texture_table_watch_census(watch, texture_table_precise_epoch() && new_epoch ? CAD_DIRTY_SCENE : CAD_DIRTY_BYTES, &before);
    if (loss) watch->group_topology = 0;
    if (watch->capture) watch->observation = CAD_DIRTY_ADDRESS;
    uint64_t prior_images = watch->images;
    uint64_t address_start = route_cadence_on && prior_images != vk_texture_table_source_serial_locked() ? kern_now_ns() : 0;
    int address_history = vk_texture_table_source_changes_locked(&watch->images, texture_table_watch_address, watch);
    if (address_start) watch->address_ns += kern_now_ns() - address_start;
    if (!address_history) loss |= TABLE_WATCH_ADDRESS_LOSS;
    if (route_cadence_on && address_history) watch->address_events += watch->images - prior_images;
    texture_table_watch_census(watch, CAD_DIRTY_ADDRESS, &before);
    RcRegistry *registry = rc_registry_runtime();
    const uint64_t content_first = watch->content, schedule_first = watch->schedule;
    RcRegistryJournalWindow window;
    rc_registry_journal_window_begin(registry, content_first, schedule_first, !loss, &window);
    const uint64_t authority = window.authority;
    const uint64_t content_end = window.content_end, schedule_end = window.schedule_end;
    if (content_first > content_end) loss |= TABLE_WATCH_CONTENT_BACKWARD;
    if (schedule_first > schedule_end) loss |= TABLE_WATCH_SCHEDULE_BACKWARD;
    if (watch->capture) watch->observation = CAD_DIRTY_CONTENT;
    if (!loss && window.content_count) {
        for (uint32_t i = 0; i < window.content_count; ++i)
            texture_table_watch_range(watch, window.content[i]);
        watch->content = content_end;
    }
    while (!loss && watch->content < content_end) {
        RcRegistryChange events[64];
        int overrun = 0;
        uint32_t n = rc_registry_changes(registry, &watch->content, events,
            content_end - watch->content < 64 ? (uint32_t)(content_end - watch->content) : 64, &overrun);
        if (overrun || !n) {
            if (overrun) loss |= TABLE_WATCH_CONTENT_OVERRUN;
            if (!n) loss |= TABLE_WATCH_CONTENT_EMPTY;
            break;
        }
        for (uint32_t i = 0; i < n; i++) texture_table_watch_range(watch, events[i].range);
    }
    texture_table_watch_census(watch, CAD_DIRTY_CONTENT, &before);
    if (watch->capture) watch->observation = CAD_DIRTY_SCHEDULE;
    if (!loss && window.schedule_count) {
        for (uint32_t i = 0; i < window.schedule_count; ++i)
            texture_table_watch_range(watch, window.schedule[i]);
        watch->schedule = schedule_end;
    }
    while (!loss && watch->schedule < schedule_end) {
        RcRegistryScheduleChange events[64];
        unsigned schedule_loss;
        uint32_t n = rc_registry_schedule_changes_with_loss(registry, &watch->schedule, events,
            schedule_end - watch->schedule < 64 ? (uint32_t)(schedule_end - watch->schedule) : 64, &schedule_loss);
        if (schedule_loss || !n) {
            if (schedule_loss & RC_REGISTRY_SCHEDULE_LOST_HISTORY) loss |= TABLE_WATCH_SCHEDULE_OVERRUN;
            if (schedule_loss & RC_REGISTRY_SCHEDULE_CURSOR_BACKWARD) loss |= TABLE_WATCH_SCHEDULE_BACKWARD;
            if (schedule_loss & RC_REGISTRY_SCHEDULE_FAIL_CLOSED) loss |= TABLE_WATCH_SCHEDULE_FAIL_CLOSED;
            if (!n) loss |= TABLE_WATCH_SCHEDULE_EMPTY;
            break;
        }
        for (uint32_t i = 0; i < n; i++) texture_table_watch_range(watch, events[i].range);
    }
    texture_table_watch_census(watch, CAD_DIRTY_SCHEDULE, &before);
    // Both event histories must describe one observed epoch. A racing or lost write publication
    // means every retained dependency needs a new finite read at this cut before sealing a table.
    uint64_t observed_authority;
    uint32_t count;
    RcSourceRange changes[RC_WATCH_INLINE_RANGES];
    int complete = rc_registry_journal_window_finish(registry, &window, changes, RC_WATCH_INLINE_RANGES,
                                                     &count, &observed_authority);
    if (!authority) loss |= TABLE_WATCH_AUTHORITY_MISSING;
    else if (authority != observed_authority && !loss) {
        const uint64_t limit = RT_GPU_VA_BASE + RT_GPU_VA_SIZE;
        int exact = complete && count && watch->exact;
        for (uint32_t i = 0; exact && i < count; ++i) {
            const RcSourceRange range = changes[i];
            exact = rc_range_valid(range) && range.backing == RC_GUEST_COMPATIBILITY_BACKING &&
                    range.offset < limit && range.size <= limit - range.offset;
        }
        if (exact) {
            if (watch->capture) watch->observation = CAD_DIRTY_CONTENT;
            for (uint32_t i = 0; i < count; ++i) texture_table_watch_range(watch, changes[i]);
            texture_table_watch_census(watch, CAD_DIRTY_CONTENT, &before);
        } else loss |= TABLE_WATCH_AUTHORITY_CHANGED;
        if (route_cadence_on) {
            static unsigned reports;
            if (reports < 128) {
                ++reports;
                rt_log("texture table journal reconciliation frame=%llu exact=%u changes=%u",
                    (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED),
                    (unsigned)exact, count);
            }
        }
    }
    if (loss) {
        if (route_cadence_on)
            texture_table_watch_report_loss(watch, loss, content_first, content_end,
                                            schedule_first, schedule_end, authority, observed_authority);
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
        if (watch->exact && fresh_deps_matches(watch->ranges, *node, ranges[i].offset, ranges[i].size)) {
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
