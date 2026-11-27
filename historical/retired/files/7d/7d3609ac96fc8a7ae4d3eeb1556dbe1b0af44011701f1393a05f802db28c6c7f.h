#pragma once

#include "fresh_deps.h"
#include "route_cadence.h"
#include "texture_table_mapping.h"
#include "vk_texture_table.h"

typedef struct TextureNativeCohort TextureNativeCohort;
struct TextureNativeCohort {
    TextureNativeCohort *next, **previous;
    VkTextureTableNativeProof proof;
    VkTextureTableNativeMapping mapping;
    VkTextureTableViewHold *hold;
    uint64_t address, checked;
    uint32_t count;
    uint16_t head; // One-based logical cell.
    uint8_t invalid;
};
enum { TABLE_NATIVE_BUCKETS = 1024 };
typedef struct {
    TextureNativeCohort *cohort;
    uint16_t previous, next;
} TextureNativeMember;
typedef struct {
    TextureNativeCohort *by_address[TABLE_NATIVE_BUCKETS];
    TextureNativeMember member[VK_POOL_TEX];
    const VkTextureTableCut *cut; // Borrowed from the installed projection under its planner/texture locks.
    uint64_t observation;
} TextureNativeCohorts;

// Reverse dependencies belong to the desired named projection. Physical publications retain native views
// independently and never receive dirtiness for a later authored or source cut.
typedef struct {
    FreshDeps *ranges;
    uint32_t nodes[VK_POOL_TEX][2];
    uint64_t mapping, gpu_mapping, protection, bytes, images, content, schedule, byte_serial;
    unsigned observation;
    int capture, exact;
    TextureNativeCohorts *native;
} TextureTableWatch;

enum { TABLE_REGION_SHIFT = VK_TEXTURE_TABLE_REGION_SHIFT,
       TABLE_CPU_REGIONS = RT_ADDRESS_LIMIT >> TABLE_REGION_SHIFT,
       TABLE_REGION_COUNT = (RT_GPU_VA_BASE + RT_GPU_VA_SIZE) >> TABLE_REGION_SHIFT };

static struct { uint64_t checked, retained, rejected, released, window; } native_watch_stats;

static uint32_t texture_native_bucket(uint64_t address) {
    uint64_t hash = (address ^ (address >> 17)) * UINT64_C(0x9e3779b97f4a7c15);
    return (uint32_t)(hash >> (64 - 10));
}

static void texture_native_watch_unlink(TextureTableWatch *watch, uint32_t id) {
    if (!watch->native) return;
    TextureNativeMember *members = watch->native->member;
    TextureNativeMember *member = &members[id];
    TextureNativeCohort *group = member->cohort;
    if (!group) return;
    if (member->previous) members[member->previous - 1].next = member->next;
    else group->head = member->next;
    if (member->next) members[member->next - 1].previous = member->previous;
    *member = (TextureNativeMember){0};
    fresh_deps_watch_start(watch->ranges, watch->nodes[id][0], 1);
    if (--group->count) return;
    *group->previous = group->next;
    if (group->next) group->next->previous = group->previous;
    vk_texture_table_view_hold_release_locked(group->hold);
    free(group);
    native_watch_stats.released++;
}

static void texture_native_watch_set(TextureTableWatch *watch, const VkTextureTableCut *cut, uint32_t id,
                                     uint64_t address, VkImage image, uintptr_t winner, VkTextureTableViewHold *hold) {
    if (!watch->native) return;
    TextureNativeMember *member = &watch->native->member[id];
    TextureNativeCohort *group = member->cohort;
    VkTextureTableNativeMapping mapping;
    if (!winner || !image || !hold || !watch->nodes[id][0] || watch->nodes[id][1] ||
        !vk_texture_table_native_mapping_locked(cut, id, &mapping)) {
        texture_native_watch_unlink(watch, id);
        return;
    }
    // Equal resolver keys can have different authored pool/serial eligibility. At one topology,
    // successful queries of the same exact extent use the same window and run. Failed queries
    // supply no mapping to the resolver. Never share a winner across those classes or topologies.
    if (group && !group->invalid && group->address == address && group->proof.image.image == image &&
        group->proof.winner == winner && group->hold == hold &&
        group->mapping.topology == mapping.topology && group->mapping.mapped == mapping.mapped) {
        fresh_deps_watch_start(watch->ranges, watch->nodes[id][0], 0);
        return;
    }
    texture_native_watch_unlink(watch, id);
    TextureNativeCohort **head = &watch->native->by_address[texture_native_bucket(address)];
    for (group = *head; group; group = group->next)
        if (!group->invalid && group->address == address && group->proof.image.image == image &&
            group->proof.winner == winner && group->hold == hold &&
            group->mapping.topology == mapping.topology && group->mapping.mapped == mapping.mapped) break;
    if (!group) {
        VkTextureTableNativeProof proof;
        if (!vk_texture_table_native_capture_locked(cut, id, image, winner, &proof)) return;
        group = calloc(1, sizeof *group);
        if (!group) return;
        group->proof = proof;
        group->mapping = mapping;
        group->hold = hold;
        group->address = address;
        group->next = *head;
        group->previous = head;
        if (*head) (*head)->previous = &group->next;
        *head = group;
        vk_texture_table_view_hold_retain(hold);
    }
    *member = (TextureNativeMember){.cohort = group, .next = group->head};
    if (group->head) watch->native->member[group->head - 1].previous = (uint16_t)(id + 1);
    group->head = (uint16_t)(id + 1);
    group->count++;
    fresh_deps_watch_start(watch->ranges, watch->nodes[id][0], 0);
}

static void texture_native_watch_address(TextureTableWatch *watch, uint64_t address) {
    TextureNativeCohorts *native = watch->native;
    if (!native) return;
    for (TextureNativeCohort *group = native->by_address[texture_native_bucket(address)]; group; group = group->next) {
        if (group->address != address || group->checked == native->observation) continue;
        group->checked = native->observation;
        native_watch_stats.checked++;
        if (!group->invalid && native->cut && group->mapping.topology == vk_native_effect_topology() &&
            vk_texture_table_native_current_locked(native->cut, group->head - 1, &group->proof, group->hold) &&
            group->mapping.topology == vk_native_effect_topology()) {
            native_watch_stats.retained += group->count;
            continue;
        }
        group->invalid = 1;
        native_watch_stats.rejected += group->count;
        for (uint32_t id = group->head; id; id = native->member[id - 1].next)
            fresh_deps_mark(watch->ranges, watch->nodes[id - 1][0]);
    }
}

static void texture_native_watch_reset(TextureTableWatch *watch) {
    if (!watch->native) return;
    for (uint32_t bucket = 0; bucket < TABLE_NATIVE_BUCKETS; ++bucket) {
        TextureNativeCohort *group = watch->native->by_address[bucket];
        while (group) {
            TextureNativeCohort *next = group->next;
            vk_texture_table_view_hold_release_locked(group->hold);
            free(group);
            group = next;
        }
    }
    free(watch->native);
    watch->native = NULL;
}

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
        fresh_deps_mark_start(watch->ranges, address);
        texture_native_watch_address(watch, address);
    }
    else if (address < RT_GPU_VA_BASE + RT_GPU_VA_SIZE) {
        uint32_t region = (uint32_t)(address >> TABLE_REGION_SHIFT);
        // Work sample is already recorded with its source address above.
        fresh_deps_observe_mapping(watch->ranges, region, 0);
    }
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

static void texture_table_watch_changes(TextureTableWatch *watch, uint32_t epoch, int new_epoch) {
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
    if (texture_table_precise_epoch()) complete &= texture_table_epoch_refresh(watch, epoch, new_epoch);
    else complete &= vk_mem_dependency_events_locked(&watch->bytes, texture_table_watch_regions, watch);
    texture_table_watch_census(watch, texture_table_precise_epoch() && new_epoch ? CAD_DIRTY_SCENE : CAD_DIRTY_BYTES, &before);
    if (watch->capture) watch->observation = CAD_DIRTY_ADDRESS;
    if (watch->native && !++watch->native->observation) rt_fatal("vk: native texture dependency observations exhausted");
    complete &= vk_texture_table_source_changes_locked(&watch->images, texture_table_watch_address, watch);
    texture_table_watch_census(watch, CAD_DIRTY_ADDRESS, &before);
    if (watch->native) {
        const uint64_t window = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) / 60;
        if (window != native_watch_stats.window) {
            native_watch_stats.window = window;
            rt_log("resource-core native texture cohorts frame=%llu proofs=%llu retained_rows=%llu rejected_rows=%llu "
                   "released=%llu", (unsigned long long)(window * 60), (unsigned long long)native_watch_stats.checked,
                (unsigned long long)native_watch_stats.retained, (unsigned long long)native_watch_stats.rejected,
                (unsigned long long)native_watch_stats.released);
        }
    }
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
