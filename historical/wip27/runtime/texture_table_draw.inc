// A named table projects its retained authored cut into the same typed Vulkan image arrays used by
// compatibility. The desired projection and sealed descriptor sets own separate references to views.
#include "texture_table_watch.h"
#include "texture_table_frontier.h"
#include "texture_table_direct.h"

typedef struct {
    VkImage image;
    VkImageView view;
    VkTextureTableViewHold *hold;
} TextureTableView;

typedef struct {
    uint32_t id;
    uint64_t registration;
    RcSourceRange authored, resolved;
    RcRegistryPosition refresh_by;
    TextureTableView views[VK_POOL_KINDS];
    uint8_t resolved_view, retry, cold, reusable, compatibility_window;
    VkTableSelection selection;
    uint32_t history_standins, history_format;
} TextureTableCell;

typedef struct {
    RcSourceRange authored, resolved;
    RcRegistryPosition refresh_by;
    uint64_t registration;
    uint32_t id, first_view, view_count;
    uint8_t retry, reusable, compatibility_window;
} NamedTableBaseCell;

typedef struct {
    TextureTableView selected;
    uint32_t kind;
} NamedTableBaseView;

struct NamedTableBase {
    NamedTableBaseCell *cells;
    NamedTableBaseView *views;
    uint16_t *by_cell;
    uint64_t epoch, capture_ns;
    uint32_t refs, ncells, nviews, kinds;
    uint8_t trace_prefix, measure_prefix, proof_mode;
};

struct TextureTableRefresh {
    VkTextureTableCut *cut;
    TextureTableCell *cells;
    NamedTableBase *base;
    RcRegistryPosition position;
    uint32_t count, kinds, cold, failed_cell, prefix_kept;
    uint64_t frame, plan_ns;
    uint32_t material_lookups;
    uint64_t creation_deadline;
    uint64_t prefix_sample_ns, resolve_sample_ns;
    uint32_t prefix_all, prefix_partial, prefix_miss, prefix_samples, prefix_views, native_hold_calls;
    uint64_t prefix_capture_ns;
    uint8_t full, changed, wait_turn, failure, replay, prefix_delta;
};

static struct {
    VkTextureTableCut *cut;
    TextureTableWatch watch;
    TextureTableFrontier frontier;
    RcRegistryPosition position;
    NamedTableBase *frozen;
    uint64_t projection_epoch;
    uint64_t sequence, set_sequence[POOL_SETS], physical_generation, set_generation[POOL_SETS];
    uint32_t kinds, epoch, live, backlog, retries;
    uint32_t native_by_kind[VK_POOL_KINDS];
    uint64_t sampled_retry_frame;
    uint8_t retry[VK_POOL_TEX];
    uint8_t reusable[VK_POOL_TEX];
    VkTableSelection selection[VK_POOL_TEX];
    uint8_t compatibility_window[VK_POOL_TEX];
    uint64_t pending[(VK_POOL_TEX + 63) / 64];
    uint64_t dirty[(VK_POOL_TEX + 63) / 64];
    uint64_t registrations[VK_POOL_TEX];
    RcSourceRange authored[VK_POOL_TEX], resolved[VK_POOL_TEX];
    TextureTableDirectViews direct_views[VK_POOL_TEX];  // borrowed from the views of this installed row
    VkTextureTableViewHold *holds[VK_POOL_TEX * VK_POOL_KINDS];
    int installed;
} named_table;

#include "texture_table_groups.inc"
#include "texture_table_cost.inc"

static PlatMutex named_table_planning = PLAT_MUTEX_INIT;

enum { TABLE_DEADLINE_DUE, TABLE_DEADLINE_SCENE, TABLE_DEADLINE_BACKWARDS };
typedef struct {
    uint64_t frame, rows, resolve_ns;
    uint64_t frontier[3], address_valid, windows, operation_only, broad_plans, broad_rows;
} TextureTableWork;
static TextureTableWork named_table_rechecks, named_table_work_peak;
static unsigned named_table_frontier_reason;
static uint64_t named_table_work_reported;
static uint64_t named_table_address_checks, named_table_address_reuses;
static uint64_t named_table_serial_refreshed, named_table_serial_without_repair;
static uint64_t named_table_native_attempts, named_table_native_outcomes[VK_TABLE_NATIVE_RESULTS];
static uint32_t named_table_serial_rows;
static uint16_t named_table_serial_cells[VK_POOL_TEX];
_Static_assert(VK_POOL_TEX <= UINT16_MAX + 1, "named table cell index must fit");

static void named_table_recheck_report(const TextureTableWork *work) {
    rt_log("resource-core texture table work frame=%llu rows=%llu resolve_ns=%llu due=%llu "
           "scene_reset=%llu backwards=%llu address_valid=%llu compatibility_windows=%llu "
           "operation_only=%llu broad_plans=%llu broad_rows=%llu",
        (unsigned long long)work->frame, (unsigned long long)work->rows, (unsigned long long)work->resolve_ns,
        (unsigned long long)work->frontier[TABLE_DEADLINE_DUE],
        (unsigned long long)work->frontier[TABLE_DEADLINE_SCENE],
        (unsigned long long)work->frontier[TABLE_DEADLINE_BACKWARDS],
        (unsigned long long)work->address_valid, (unsigned long long)work->windows,
        (unsigned long long)work->operation_only, (unsigned long long)work->broad_plans,
        (unsigned long long)work->broad_rows);
}

static void named_table_recheck_frame(uint64_t frame) {
    if (!route_cadence_on || frame == named_table_rechecks.frame) return;
    if (named_table_rechecks.resolve_ns > named_table_work_peak.resolve_ns)
        named_table_work_peak = named_table_rechecks;
    // Record a severe frame while it is still possible to stop the run in this bucket.
    if (named_table_rechecks.resolve_ns >= UINT64_C(250000000) && !named_table_work_reported) {
        named_table_recheck_report(&named_table_rechecks);
        named_table_work_reported = named_table_rechecks.frame;
    }
    if (frame / 60 != named_table_rechecks.frame / 60) {
        uint64_t reads, reused;
        vk_texture_source_read_counts_locked(&reads, &reused);
        rt_log("resource-core reuse totals frame=%llu address_callbacks=%llu address_reused=%llu "
               "source_reads=%llu source_leases_reused=%llu address_events=%llu address_visits=%llu "
               "shared_choices=%llu address_ns=%llu serial_refreshed=%llu serial_without_repair=%llu",
               (unsigned long long)frame,
               (unsigned long long)named_table_address_checks, (unsigned long long)named_table_address_reuses,
               (unsigned long long)reads, (unsigned long long)reused,
               (unsigned long long)named_table.watch.address_events, (unsigned long long)named_table.watch.address_visits,
               (unsigned long long)named_table.watch.shared_choices, (unsigned long long)named_table.watch.address_ns,
               (unsigned long long)named_table_serial_refreshed, (unsigned long long)named_table_serial_without_repair);
        rt_log("resource-core address groups frame=%llu accepted=%llu avoided_rows=%llu missed=%llu paid_ns=%llu "
               "joins=%llu detaches=%llu",
               (unsigned long long)frame, (unsigned long long)named_address_group_work.accepted,
               (unsigned long long)named_address_group_work.avoided, (unsigned long long)named_address_group_work.missed,
               (unsigned long long)named_address_group_work.ns, (unsigned long long)named_address_group_work.joins,
               (unsigned long long)named_address_group_work.detaches);
        const uint64_t *n = named_table_native_outcomes;
        rt_log("resource-core native proof sample frame=%llu rows=%llu accepted=%llu dirty=%llu registration=%llu "
               "view=%llu backing=%llu winner_mapping=%llu range=%llu state_retry=%llu custody=%llu resident=%llu "
               "order=%llu feedback=%llu",
               (unsigned long long)frame, (unsigned long long)named_table_native_attempts,
               (unsigned long long)n[VK_TABLE_NATIVE_ACCEPTED], (unsigned long long)n[VK_TABLE_NATIVE_DIRTY],
               (unsigned long long)n[VK_TABLE_NATIVE_REGISTRATION], (unsigned long long)n[VK_TABLE_NATIVE_VIEW],
               (unsigned long long)n[VK_TABLE_NATIVE_BACKING], (unsigned long long)n[VK_TABLE_NATIVE_WINNER],
               (unsigned long long)n[VK_TABLE_NATIVE_RANGE], (unsigned long long)n[VK_TABLE_NATIVE_STATE],
               (unsigned long long)n[VK_TABLE_NATIVE_CUSTODY], (unsigned long long)n[VK_TABLE_NATIVE_RESIDENT],
               (unsigned long long)n[VK_TABLE_NATIVE_ORDER], (unsigned long long)n[VK_TABLE_NATIVE_FEEDBACK]);
        if (named_table_work_peak.resolve_ns && named_table_work_peak.frame != named_table_work_reported)
            named_table_recheck_report(&named_table_work_peak);
        named_table_work_peak = (TextureTableWork){0};
        named_table_work_reported = 0;
    }
    named_table_rechecks = (TextureTableWork){.frame = frame};
}

#include "texture_table_marks.inc"
#include "texture_table_reuse_census.inc"

static void named_table_dirty(uint32_t cell, void *unused) {
    (void)unused;
    named_table.dirty[cell / 64] |= UINT64_C(1) << (cell % 64);
}

static void named_table_dirty_observed(uint32_t cell, unsigned reason) {
    if (route_cadence_on && !((named_table.dirty[cell / 64] >> (cell % 64)) & 1))
        route_cadence_add(reason, 1);
    named_table_dirty(cell, NULL);
}

static void named_table_dirty_authored(uint32_t cell, void *unused) {
    (void)unused;
    named_table_dirty_observed(cell, CAD_DIRTY_AUTHORED_ROWS);
}

static void named_table_dirty_frontier(uint32_t cell, void *unused) {
    (void)unused;
    if (route_cadence_on && !(named_table.dirty[cell / 64] & (UINT64_C(1) << (cell % 64))))
        ++named_table_rechecks.frontier[named_table_frontier_reason];
    named_table_dirty_observed(cell, CAD_DIRTY_FRONTIER_ROWS);
}

static int named_table_address_affected(uintptr_t owner, void *batch) {
    const uint32_t id = (uint32_t)owner - 1;
    if (route_cadence_on) ++named_table_address_checks;
    VkTableSelection selection = named_table_effective_selection(id);
    int sampled = 0;
    if (route_cadence_on && selection.kind == VK_TABLE_SELECTION_NATIVE) {
        const uint64_t row = ++named_table_native_attempts;
        sampled = (row & 1023) == ((row >> 10) & 1023);
    }
    if (!named_table.registrations[id] || !selection.kind ||
        (named_table.dirty[id / 64] & (UINT64_C(1) << (id % 64)))) {
        if (sampled) ++named_table_native_outcomes[named_table.registrations[id] ?
            VK_TABLE_NATIVE_DIRTY : VK_TABLE_NATIVE_REGISTRATION];
        return 1;
    }
    TextureTableDirectViews selected = {0};
    if (selection.kind == VK_TABLE_SELECTION_NATIVE) {
        selected = named_table.direct_views[id];
        if (!selected.image) selected = texture_table_direct_views(id, named_table.kinds, PL.image, named_table.holds);
    }
    uint64_t refreshed_serial = 0;
    unsigned refusal = VK_TABLE_NATIVE_ACCEPTED;
    const int unchanged = vk_texture_table_selection_unchanged_locked(named_table.cut, id,
        named_table.registrations[id], selection, named_table.resolved[id], selected.image, selected.hold, batch,
        &refreshed_serial, sampled ? &refusal : NULL);
    if (sampled) ++named_table_native_outcomes[refusal];
    if (refreshed_serial) {
        // The callback kept every installed view and hold. Only its proof tag follows the
        // current resident serial, independently of any non-address entry on the dirty queue.
        named_table_set_selection_serial(id, refreshed_serial);
        if (route_cadence_on) {
            ++named_table_serial_refreshed;
            named_table_serial_cells[named_table_serial_rows++] = (uint16_t)id;
        }
    }
    if (route_cadence_on) {
        named_table_rechecks.address_valid += unchanged;
        named_table_address_reuses += unchanged;
    }
    return !unchanged;
}

static void named_table_retry_cell(uint32_t id, uint8_t reason) {
    const uint8_t old = named_table.retry[id];
    const uint64_t bit = UINT64_C(1) << (id % 64);
    named_table.backlog -= old == VK_TEXTURE_TABLE_BUDGET;
    named_table.backlog += reason == VK_TEXTURE_TABLE_BUDGET;
    named_table.retries -= old != 0;
    named_table.retries += reason != 0;
    named_table.retry[id] = reason;
    if (reason) named_table.pending[id / 64] |= bit;
    else named_table.pending[id / 64] &= ~bit;
}

static void named_table_base_release(NamedTableBase *base) {
    if (!base || __atomic_sub_fetch(&base->refs, 1, __ATOMIC_ACQ_REL)) return;
    for (uint32_t i = 0; i < base->nviews; ++i) vk_texture_table_view_hold_release(base->views[i].selected.hold);
    free(base->by_cell);
    free(base->views);
    free(base->cells);
    free(base);
}

static void named_table_projection_changed(void) {
    if (!++named_table.projection_epoch) rt_fatal("vk: texture table projection epoch exhausted");
    named_table_base_release(named_table.frozen);
    named_table.frozen = NULL;
}

static int named_table_delta_trace_on(void) {
    static int mode;
    if (!mode) mode = rt_knob("TEXTURE_TABLE_DELTA_TRACE", "0") ? 2 : 1;
    return mode == 2;
}

static void named_table_watch_refresh(RcRegistryPosition position, int groups_safe);
static int named_table_visit_write_ranges(void (*visit)(RcSourceRange, void *), void *context);

static void named_table_observe_write_range(RcSourceRange range, void *watch) {
    texture_table_watch_range(watch, range);
}

static void named_table_census_write_range(RcSourceRange range, void *opaque) {
    int *broad = opaque;
    *broad |= range.backing == RC_GUEST_COMPATIBILITY_BACKING && !range.offset && range.size == UINT64_MAX;
}

static void named_table_recheck_work(const TextureTableRefresh *r) {
    if (!route_cadence_on || !r->count) return;
    named_table_rechecks.rows += r->count;
    named_table_rechecks.resolve_ns += r->plan_ns;
    if (r->count >= 128) {
        int broad = 0;
        if (!named_table_visit_write_ranges(named_table_census_write_range, &broad)) broad = 1;
        if (broad) {
            ++named_table_rechecks.broad_plans;
            named_table_rechecks.broad_rows += r->count;
        }
    }
}

static int named_table_continuation_delta_on(void) {
    static int mode;
    if (!mode) mode = rt_knob("TEXTURE_TABLE_CONTINUATION_DELTA", "1") ? 2 : 1;
    return mode == 2;
}

static int named_table_prefix_proof_mode(void) {
    static int mode;
    if (!mode) mode = rt_knob("TEXTURE_TABLE_PREFIX_PROOF", "1") ? 2 : 1;
    return mode;
}

// Reuse is bounded by the watched projection's original submission and the authored registration
// journal. This check precedes the full refresh's population walk, which also marks clean cells.
static int named_table_prefix_forward(RcRegistryPosition position) {
    return named_table.installed && named_table.epoch == vk_texture_epoch() &&
        position.scene == named_table.position.scene && position.ordinal >= named_table.position.ordinal;
}

static int named_table_prefix_changes(const VkTextureTableCut *cut, uint64_t *dirty) {
    for (uint32_t word = 0; word < (VK_POOL_TEX + 63) / 64; ++word)
        dirty[word] = named_table.dirty[word] | named_table.pending[word];
    return cut == named_table.cut || vk_texture_table_changes_locked(named_table.cut, cut, table_reuse_mark, dirty);
}

typedef struct {
    uint64_t mapping, protection, bytes, ordered, legacy;
} NamedTableProofEpoch;

static NamedTableProofEpoch named_table_proof_epoch(void) {
    RcRegistry *registry = rc_registry_runtime();
    return (NamedTableProofEpoch){mem_mapping_serial(), mem_protection_serial(),
        vk_mem_dependency_serial(), rc_registry_ordered_epoch(registry), rc_registry_authority_epoch(registry)};
}

static int named_table_proof_epoch_current(NamedTableProofEpoch before, RcRegistryPosition at) {
    static int mode;
    if (!mode) mode = rt_knob("TEXTURE_TABLE_ORDERED_PROOF", "1") == 1 ? 2 : 1;
    // This read position was declared before the draw and remains owned by its recorder.
    // A later positioned producer or a cancellation cannot change what that finite read can see.
    // Earlier writes and unknown producers still invalidate the ordered epoch, as do lost authority
    // and every mapping, protection or byte observation transition.
    const int open = rc_registry_position_open(rc_registry_runtime(), at);
    const NamedTableProofEpoch now = named_table_proof_epoch();
    const int mapping = before.mapping && now.mapping == before.mapping;
    const int protection = before.protection && now.protection == before.protection;
    const int bytes = before.bytes && now.bytes == before.bytes;
    const int ordered = before.ordered && now.ordered == before.ordered;
    const int legacy = before.legacy && now.legacy == before.legacy;
    const int usable = open && mapping && protection && bytes && before.legacy && now.legacy &&
        (mode == 2 ? ordered : legacy);
    if (route_cadence_on && (!usable || !legacy)) {
        if (!mapping) route_cadence_add(CAD_PROOF_RACE_MAPPING, 1);
        if (!protection) route_cadence_add(CAD_PROOF_RACE_PROTECTION, 1);
        if (!bytes) route_cadence_add(CAD_PROOF_RACE_BYTES, 1);
        if (!ordered) route_cadence_add(CAD_PROOF_RACE_ORDERED, 1);
        if (!open) route_cadence_add(CAD_PROOF_RACE_CLOSED, 1);
        if (usable && !legacy) route_cadence_add(CAD_PROOF_LEGACY_ONLY_ACCEPTED, 1);
    }
    return usable;
}

static int named_table_prefix_range_affected(RcSourceRange dependency, const RcSourceRange *ranges,
                                               uint32_t count, NamedTableProofEpoch before,
                                               NamedTableProofEpoch now) {
    // Prefix views that were explicitly selected and retained come from the ordinary guest
    // storage registration. GPU-owned, virtual and unproved views cannot get this certificate.
    if (!rc_range_valid(dependency) || dependency.backing != RC_GUEST_COMPATIBILITY_BACKING) return 1;
    if (before.mapping != now.mapping &&
        !mem_mapping_range_unchanged(dependency.offset, dependency.size, before.mapping)) return 1;
    if (before.protection != now.protection &&
        !mem_protection_range_unchanged(dependency.offset, dependency.size, before.protection)) return 1;
    if (before.bytes != now.bytes &&
        !vk_mem_dependency_range_unchanged(dependency.offset, dependency.size, before.bytes)) return 1;
    for (uint32_t i = 0; i < count; ++i)
        if (rc_range_overlap(dependency, ranges[i])) return 1;
    return 0;
}

static int named_table_recheck_prefix_rows(NamedTableBase *base, const VkTextureTableCut *prefix,
                                           RcRegistryPosition at, NamedTableProofEpoch before,
                                           RcRegistryRangeWatch *watch) {
    RcSourceRange ranges[128];
    uint32_t count;
    const uint64_t journal = rc_registry_range_watch_finish(watch, ranges, 128, &count);
    const NamedTableProofEpoch observed = named_table_proof_epoch();
    if (!journal || journal != observed.ordered || !before.ordered ||
        (observed.ordered != before.ordered && !count) ||
        !before.mapping || observed.mapping < before.mapping ||
        !before.protection || observed.protection < before.protection ||
        !before.bytes || observed.bytes < before.bytes ||
        !named_table_prefix_forward(at)) {
        if (route_cadence_on) route_cadence_add(CAD_CAPTURE_RANGE_UNAVAILABLE, 1);
        return 0;
    }
    uint32_t checked = 0;
    for (uint32_t i = 0; i < base->ncells; ++i) {
        NamedTableBaseCell *cell = &base->cells[i];
        if (!cell->reusable && !cell->view_count) continue;
        if (!named_table_prefix_range_affected(cell->authored, ranges, count, before, observed) &&
            !named_table_prefix_range_affected(cell->resolved, ranges, count, before, observed)) continue;
        ++checked;
        named_table_dirty(cell->id, NULL);
        cell->reusable = 0;
        // Preserve only views independently verified again at the still-open original cut.
        // Compact in place. A cleared slot carries no hold when the flat array is finally released.
        if (!cell->view_count) continue;
        NamedTableBaseView *views = base->views + cell->first_view;
        uint32_t kept = 0;
        for (uint32_t j = 0; j < cell->view_count; ++j) {
            const NamedTableBaseView view = views[j];
            if (vk_texture_table_prefix_view_locked(prefix, cell->id, cell->registration,
                                                     view.selected.image, view.selected.hold)) views[kept++] = view;
            else vk_texture_table_view_hold_release_locked(view.selected.hold);
        }
        if (kept != cell->view_count)
            memset(views + kept, 0, (cell->view_count - kept) * sizeof *views);
        cell->view_count = kept;
    }
    // A second moving observation still takes the established whole conservative fallback.
    if (!named_table_proof_epoch_current(observed, at)) {
        if (route_cadence_on) route_cadence_add(CAD_CAPTURE_RANGE_RECHECK_FAILED, 1);
        return 0;
    }
    if (route_cadence_on) {
        route_cadence_add(CAD_CAPTURE_RANGE_ACCEPTED, 1);
        route_cadence_add(CAD_CAPTURE_RANGE_RECHECKED_ROWS, checked);
    }
    return 1;
}

static NamedTableBase *named_table_base_capture_impl(const VkTextureTableCut *prefix, int proof_mode) {
    ROUTE_STAGE(route_capture, ROUTE_NAMED_CAPTURE);
    if (prefix && (!named_table.installed ||
        vk_texture_table_cut_pool(prefix) != vk_texture_table_cut_pool(named_table.cut))) {
        if (route_cadence_on) route_cadence_add(named_table.installed ?
            CAD_CAPTURE_POOL_CHANGED : CAD_CAPTURE_NO_PROJECTION, 1);
        return NULL;
    }
    NamedTableBase *base = prefix ? NULL : named_table.frozen;
    if (!base) {
        const int measure = prefix && named_table_delta_trace_on();
        const uint64_t capture_start = measure ? kern_now_ns() : 0;
        const int census = proof_mode && table_reuse_census_on();
        const uint64_t proof_started = census ? kern_now_ns() : 0;
        uint64_t dirty[(VK_POOL_TEX + 63) / 64];
        const RcRegistryPosition at = proof_mode ? vk_exec_resource_position() : (RcRegistryPosition){0};
        if (proof_mode && !named_table_prefix_forward(at)) {
            if (route_cadence_on) {
                const unsigned cause = named_table.epoch != vk_texture_epoch() ? CAD_CAPTURE_TEXTURE_EPOCH :
                    at.scene != named_table.position.scene ? CAD_CAPTURE_SCENE : CAD_CAPTURE_ORDINAL;
                route_cadence_add(cause, 1);
            }
            proof_mode = 0;
        }
        RcRegistryRangeWatch watch = {0};
        static int sparse_mode;
        if (!sparse_mode) sparse_mode = rt_knob("TEXTURE_TABLE_PARTIAL_PREFIX", "1") == 1 ? 2 : 1;
        if (proof_mode == 2 && sparse_mode == 2) rc_registry_range_watch_begin(rc_registry_runtime(), at, &watch);
        const NamedTableProofEpoch proof_epoch = proof_mode ? named_table_proof_epoch() : (NamedTableProofEpoch){0};
        if (proof_mode) {
            named_table_watch_refresh(at, 0);
            if (!named_table_prefix_changes(prefix, dirty)) {
                if (route_cadence_on) route_cadence_add(CAD_CAPTURE_AUTHORED_JOURNAL, 1);
                proof_mode = 0;
            }
        }
        if (census) {
            ++table_reuse_census.proof_captures;
            table_reuse_census.proof_setup_ns += kern_now_ns() - proof_started;
        }
        base = calloc(1, sizeof *base);
        if (!base) rt_fatal("vk: retaining named texture table projection");
        base->refs = 1;
        base->epoch = named_table.projection_epoch;
        base->kinds = named_table.kinds;
        base->measure_prefix = measure;
        base->proof_mode = (uint8_t)proof_mode;
        if (prefix && rt_knob("TEXTURE_TABLE_PREFIX_INDEX", "1")) {
            _Static_assert(VK_POOL_TEX <= UINT16_MAX, "named prefix index capacity");
            base->by_cell = calloc(VK_POOL_TEX, sizeof *base->by_cell);
            if (base->by_cell) base->trace_prefix = rt_knob("TEXTURE_TABLE_TRACE", "0") != 0;
        }
        uint32_t views = 0;
        for (uint32_t kind = 0; kind < VK_POOL_KINDS; ++kind) views += named_table.native_by_kind[kind];
        if (named_table.live) base->cells = calloc(named_table.live, sizeof *base->cells);
        if (views) base->views = calloc(views, sizeof *base->views);
        if ((named_table.live && !base->cells) || (views && !base->views))
            rt_fatal("vk: retaining named texture table members");
        for (uint32_t id = 0; id < VK_POOL_TEX; ++id) {
            if (!named_table.registrations[id]) continue;
            NamedTableBaseCell *cell = &base->cells[base->ncells++];
            *cell = (NamedTableBaseCell){.id = id, .registration = named_table.registrations[id],
                .authored = named_table.authored[id], .resolved = named_table.resolved[id],
                .retry = named_table.retry[id], .first_view = base->nviews,
                .reusable = named_table.reusable[id],
                .compatibility_window = named_table.compatibility_window[id]};
            cell->refresh_by = texture_table_frontier_deadline(&named_table.frontier, id);
            if (prefix) {
                cell->reusable = proof_mode && cell->reusable &&
                    !(dirty[id / 64] & (UINT64_C(1) << (id % 64)));
                for (uint32_t pending = named_table.kinds; cell->reusable && pending; pending &= pending - 1) {
                    uint32_t kind = (uint32_t)__builtin_ctz(pending);
                    uint32_t entry = kind * VK_POOL_TEX + id;
                    if (PL.image[entry] && (!named_table.holds[entry] ||
                            vk_texture_table_view_retired_locked(named_table.holds[entry]))) cell->reusable = 0;
                }
            }
            VkImage checked_image = VK_NULL_HANDLE;
            VkTextureTableViewHold *checked_hold = NULL;
            int checked_valid = 0;
            for (uint32_t pending = named_table.kinds; pending; pending &= pending - 1) {
                uint32_t kind = (uint32_t)__builtin_ctz(pending);
                uint32_t entry = kind * VK_POOL_TEX + id;
                VkImage image = PL.image[entry];
                VkTextureTableViewHold *hold = named_table.holds[entry];
                if (!image || !hold) continue;
                if (prefix && !(cell->reusable && proof_mode == 2)) {
                    // Different typed views can name the same retained material and physical image.
                    if (image != checked_image || hold != checked_hold) {
                        checked_valid = vk_texture_table_prefix_view_locked(prefix, id, cell->registration, image, hold);
                        checked_image = image;
                        checked_hold = hold;
                    }
                    if (!checked_valid) continue;
                }
                if (base->nviews == views) rt_fatal("vk: inconsistent named texture table view count");
                NamedTableBaseView *view = &base->views[base->nviews++];
                *view = (NamedTableBaseView){{image, PL.view[entry], hold}, kind};
                vk_texture_table_view_hold_retain(hold);
                cell->view_count++;
            }
            if (prefix && !cell->view_count && !cell->reusable) base->ncells--;
            else if (base->by_cell) base->by_cell[id] = (uint16_t)base->ncells;
        }
        if (prefix) {
            if (census) table_reuse_census.proof_capture_ns += kern_now_ns() - proof_started;
            int stable = !proof_mode || named_table_proof_epoch_current(proof_epoch, at);
            if (!stable && watch.registry)
                stable = named_table_recheck_prefix_rows(base, prefix, at, proof_epoch, &watch);
            rc_registry_range_watch_cancel(&watch);
            if (!stable) {
                if (census) ++table_reuse_census.proof_epoch_retries;
                if (route_cadence_on) route_cadence_add(CAD_CAPTURE_EPOCH_RACE, 1);
                named_table_base_release(base);
                return named_table_base_capture_impl(prefix, 0);
            }
            if (measure) base->capture_ns = kern_now_ns() - capture_start;
            if (base->ncells) return base;
            if (route_cadence_on) route_cadence_add(CAD_CAPTURE_EMPTY, 1);
            named_table_base_release(base);
            return NULL;
        }
        named_table.frozen = base;
    }
    __atomic_add_fetch(&base->refs, 1, __ATOMIC_RELAXED);
    return base;
}

static NamedTableBase *named_table_base_capture(const VkTextureTableCut *prefix) {
    const int mode = prefix ? named_table_prefix_proof_mode() : 0;
    return named_table_base_capture_impl(prefix, mode == 2 || (mode && table_reuse_census_on()) ? mode : 0);
}

static void named_table_collect_retired(void) {
    // Progress/capacity code can run while another thread prepares a captured version. Reclamation must
    // never wait for that planner; already sealed sets always own their own physical references.
    if (!plat_mutex_trylock(&named_table_planning)) { vk_exec_texture_publications_request_reclaim(); return; }
    if (named_table.installed) {
        int changed = 0;
        ROUTE_CALL(ROUTE_LOCK, vk_texture_lock());
        for (uint32_t i = 0; i < VK_POOL_TEX * VK_POOL_KINDS; i++) {
            VkTextureTableViewHold *hold = named_table.holds[i];
            if (!vk_texture_table_view_retired_locked(hold)) continue;
            named_address_detach(i % VK_POOL_TEX);
            named_table_dirty(i % VK_POOL_TEX, NULL);
            named_table.holds[i] = NULL;
            vk_texture_table_view_hold_release(hold);
            changed = 1;
        }
        if (changed) named_table_projection_changed();
        vk_texture_unlock();
    }
    plat_mutex_unlock(&named_table_planning);
}

static void named_table_release_cell(TextureTableCell *cell) {
    for (uint32_t k = 0; k < VK_POOL_KINDS; k++) {
        if (cell->views[k].hold) vk_texture_table_view_hold_release(cell->views[k].hold);
    }
}

static VkImageView named_table_default(uint32_t kind);

static void named_table_discard_idle_base(void) {
    NamedTableBase *base = named_table.frozen;
    if (!base || __atomic_load_n(&base->refs, __ATOMIC_ACQUIRE) != 1) return;
    named_table.frozen = NULL;
    named_table_base_release(base);
}

static void named_table_refresh_release(TextureTableRefresh *refresh) {
    if (!refresh->cut) return;
    for (uint32_t i = 0; i < refresh->count; i++) named_table_release_cell(&refresh->cells[i]);
    free(refresh->cells);
    named_table_base_release(refresh->base);
    named_table_discard_idle_base();
    ROUTE_CALL(ROUTE_LOCK, vk_texture_lock());
    vk_texture_table_cut_release_locked(refresh->cut);
    vk_texture_unlock();
    *refresh = (TextureTableRefresh){0};
}

static void named_table_retry_release(DrawCtx *draw) {
    TextureTableRefresh *retry = draw->table_retry;
    if (!retry) return;
    draw->table_retry = NULL;
    ROUTE_CALL(ROUTE_LOCK, plat_mutex_lock(&named_table_planning));
    named_table_refresh_release(retry);
    plat_mutex_unlock(&named_table_planning);
    free(retry);
}

// A waiting read shares the compact nondefault projection of its desired base. Its own changed
// entries remain a separate delta, with physical views retained through completion of the older prefix.
static void named_table_retry_save(VkExec *ex, TextureTableRefresh *r) {
    if (!r->full && !r->base) r->base = named_table_base_capture(NULL);
    // A deferred resolver can keep the original draw's held views. A later draw must
    // establish a new certificate after the deferred read releases the planning lock.
    for (uint32_t i = 0; i < r->count; ++i) {
        TextureTableCell *cell = &r->cells[i];
        if (!cell->reusable && !cell->compatibility_window) continue;
        cell->reusable = cell->compatibility_window = 0;
        if (r->position.ordinal < UINT64_MAX)
            cell->refresh_by = (RcRegistryPosition){r->position.scene, r->position.ordinal + 1};
    }
    TextureTableRefresh *retry = malloc(sizeof *retry);
    if (!retry) rt_fatal("vk: retaining deferred named texture table cut");
    *retry = *r;
    retry->failure = 0;
    retry->replay = 1;
    ex->dc->table_retry = retry;
    *r = (TextureTableRefresh){.failure = VK_TEXTURE_SAMPLE_DEFERRED};
}

static void named_table_retry_rebase(TextureTableRefresh *r) {
    const NamedTableBase *base = r->base;
    if (!base || base->epoch == named_table.projection_epoch || r->full) return;
    if (base->ncells) {
        TextureTableCell *cells = realloc(r->cells, (r->count + base->ncells) * sizeof *cells);
        if (!cells) rt_fatal("vk: rebasing deferred named texture table projection");
        r->cells = cells;
    }
    uint64_t override[(VK_POOL_TEX + 63) / 64] = {0};
    for (uint32_t i = 0; i < r->count; ++i) {
        uint32_t id = r->cells[i].id;
        override[id / 64] |= UINT64_C(1) << (id % 64);
    }
    for (uint32_t i = 0; i < base->ncells; ++i) {
        const NamedTableBaseCell *old = &base->cells[i];
        if ((override[old->id / 64] >> (old->id % 64)) & 1) continue;
        TextureTableCell *cell = &r->cells[r->count++];
        *cell = (TextureTableCell){.id = old->id, .registration = old->registration, .authored = old->authored,
            .resolved = old->resolved, .refresh_by = old->refresh_by, .resolved_view = 1, .retry = old->retry};
        if (old->compatibility_window && r->position.ordinal < UINT64_MAX)
            cell->refresh_by = (RcRegistryPosition){r->position.scene, r->position.ordinal + 1};
        for (uint32_t pending = r->kinds; pending; pending &= pending - 1) {
            uint32_t kind = (uint32_t)__builtin_ctz(pending);
            cell->views[kind].view = named_table_default(kind);
        }
        for (uint32_t j = 0; j < old->view_count; ++j) {
            const NamedTableBaseView *view = &base->views[old->first_view + j];
            cell->views[view->kind] = view->selected;
            vk_texture_table_view_hold_retain(view->selected.hold);
        }
    }
    r->full = 1;
}

static int named_table_matches(int index, const TextureTableRefresh *refresh) {
    return refresh->cut && !refresh->changed && named_table.set_sequence[index] == named_table.sequence;
}

static void named_table_compare(TextureTableRefresh *r) {
    if (!r->cut) return;
    r->changed = r->full || r->cut != named_table.cut;
    for (uint32_t i = 0; !r->changed && i < r->count; i++) {
        const TextureTableCell *cell = &r->cells[i];
        for (uint32_t pending = r->kinds; pending; pending &= pending - 1) {
            uint32_t k = (uint32_t)__builtin_ctz(pending);
            uint32_t entry = k * VK_POOL_TEX + cell->id;
            const TextureTableView *view = &cell->views[k];
            if (PL.image[entry] != view->image || PL.view[entry] != view->view || named_table.holds[entry] != view->hold) {
                r->changed = 1;
                break;
            }
        }
    }
}

static VkImageView named_table_default(uint32_t kind) {
    uint16_t type = pool_kind_type((int)kind);
    return Z.img[dummy_index(res_view_type(type), 0)].view;
}

static void named_table_reason(const VkTextureTableCut *cut, const TextureTableCell *cell,
                              const VkTextureTableSample *sample, uint8_t reason, int kind) {
    static unsigned reports[VK_TEXTURE_TABLE_HISTORY_UNAVAILABLE + 1];
    static unsigned selected_reports[VK_TEXTURE_TABLE_HISTORY_UNAVAILABLE + 1];
    static int selected_cell = -2;
    if (selected_cell == -2) {
        const char *setting = cfg_get("NX2NAVI_TEXTURE_TABLE_TRACE_CELL");
        char *end = NULL;
        long cell = setting ? strtol(setting, &end, 10) : -1;
        selected_cell = end && end != setting && !*end && cell >= 0 && cell < VK_POOL_TEX ? (int)cell : -1;
    }
    const int selected = selected_cell >= 0 && cell->id == (uint32_t)selected_cell;
    if (!sample->registration || (!selected && reason == VK_TEXTURE_TABLE_MATERIAL) ||
        (reason == VK_TEXTURE_TABLE_CAPACITY && !sample->admission)) return;
    unsigned *count = selected ? &selected_reports[reason] : &reports[reason];
    if (*count >= (selected ? 2u : 4u)) return;
    ++*count;
    static const char *const names[] = {
        "material", "unregistered", "unsupported", "unmapped", "disused", "work-window",
        "native-missing", "view-creation", "incompatible-kind", "custody", "worker-turn", "upload-retry", "shared-capacity", "history-unavailable",
    };
    RcRegistryPosition position = vk_exec_resource_position();
    rt_log("resource-core texture-table outcome=%s pool_id=%llu authored=%llu cell=%u registration=%llu serial=%llu "
                        "nvn_format=%u target=%u address=%#llx bytes=%llu native=%p ordinary=%u kind=%d scene=%llu ordinal=%llu frame=%llu domain=%s mapping=%llu admission=%u",
        names[reason], (unsigned long long)vk_texture_table_cut_pool(cut),
        (unsigned long long)vk_texture_table_cut_publication(cut), cell->id, (unsigned long long)sample->registration,
        (unsigned long long)sample->serial, sample->format, sample->target, (unsigned long long)sample->authored.offset,
        (unsigned long long)sample->authored.size, sample->sample.image ? (void *)sample->sample.image->image : NULL,
        sample->ordinary, kind, (unsigned long long)position.scene,
        (unsigned long long)position.ordinal, (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED),
        sample->gpu ? "gpu" : "host", (unsigned long long)sample->chosen_mapping, sample->admission);
}

static const NamedTableBaseCell *named_table_prefix_cell(const NamedTableBase *base, uint32_t id) {
    if (base->by_cell) {
        uint16_t index = base->by_cell[id];
        return index ? &base->cells[index - 1] : NULL;
    }
    uint32_t lo = 0, hi = base->ncells;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (base->cells[mid].id < id) lo = mid + 1;
        else hi = mid;
    }
    if (lo == base->ncells || base->cells[lo].id != id) return NULL;
    return &base->cells[lo];
}

static uint32_t named_table_apply_prefix(const NamedTableBase *base, const NamedTableBaseCell *old,
                                        RcRegistryPosition at, uint32_t kinds, TextureTableCell *cell,
                                        uint32_t proved_kinds, int carry) {
    if (!old) return 0;
    uint32_t retained = 0;
    for (uint32_t i = 0; i < old->view_count; i++) {
        const NamedTableBaseView *view = &base->views[old->first_view + i];
        if (!(kinds & (1u << view->kind))) continue;
        TextureTableView *current = &cell->views[view->kind];
        *current = view->selected;
        vk_texture_table_view_hold_retain(current->hold);
        retained |= 1u << view->kind;
    }
    for (uint32_t pending = proved_kinds & ~retained; pending; pending &= pending - 1) {
        uint32_t kind = (uint32_t)__builtin_ctz(pending);
        cell->views[kind].view = named_table_default(kind);
    }
    retained |= proved_kinds;
    if (!retained) return 0;
    cell->registration = old->registration;
    cell->authored = old->authored;
    cell->resolved = old->resolved;
    if (carry && retained == kinds) {
        cell->reusable = 1;
        cell->refresh_by = old->refresh_by;
    } else if (at.ordinal < UINT64_MAX) {
        cell->refresh_by = (RcRegistryPosition){at.scene, at.ordinal + 1};
    }
    if (base->by_cell ? base->trace_prefix : rt_knob("TEXTURE_TABLE_TRACE", "0"))
        rt_log("resource-core texture-table prefix-retained cell=%u registration=%llu scene=%llu ordinal=%llu",
               cell->id, (unsigned long long)cell->registration,
               (unsigned long long)at.scene, (unsigned long long)at.ordinal);
    return retained;
}

static int named_table_resolve(const VkTextureTableCut *cut, VkExec *ex, uint32_t kinds, TextureTableCell *cell,
                               uint64_t creation_deadline, uint64_t refused_registration, uint32_t retained,
                               uint32_t *native_hold_calls) {
    if (retained == kinds) {
        cell->resolved_view = 1;
        return VK_TEXTURE_SAMPLE_READY;
    }
    VkTextureTableSample sample;
    int status = vk_texture_table_sample_locked(cut, cell->id, creation_deadline, refused_registration, &sample);
    if (route_cadence_on) {
        named_table_rechecks.windows += sample.compatibility_window;
        named_table_rechecks.operation_only += sample.operation_only;
    }
    cell->registration = sample.registration;
    cell->authored = sample.authored;
    if (!retained) {
        cell->resolved = sample.resolved;
        cell->refresh_by = sample.refresh_by;
    }
    cell->retry = 0;
    cell->cold = 0;
    cell->history_standins = 0;
    cell->reusable = !retained && sample.reusable;
    cell->selection = retained ? (VkTableSelection){0} : sample.selection;
    cell->compatibility_window = !retained && sample.compatibility_window;
    named_table_reason(cut, cell, &sample, sample.outcome, -1);
    if (status != VK_TEXTURE_SAMPLE_READY) return status;
    if (sample.outcome == VK_TEXTURE_TABLE_BUDGET || sample.outcome == VK_TEXTURE_TABLE_CAPACITY ||
            sample.outcome == VK_TEXTURE_TABLE_NATIVE_MISSING ||
            sample.outcome == VK_TEXTURE_TABLE_UPLOAD_RETRY)
        cell->retry = sample.outcome;
    VkTextureTableViewHold *sample_hold = NULL;
    ViewNode *sample_view = NULL;
    for (uint32_t pending = kinds & ~retained; pending; pending &= pending - 1) {
        uint32_t kind = (uint32_t)__builtin_ctz(pending);
        uint16_t type = pool_kind_type((int)kind);
        const int volume = res_view_type(type) == VK_IMAGE_VIEW_TYPE_3D;
        if (volume) {
            cell->reusable = 0;
            cell->selection = (VkTableSelection){0};
            sample_hold = NULL;
            sample_view = NULL;
        }
        TextureTableView *selected = &cell->views[kind];
        if (sample.sample.image) {
            selected->view = get_view_actual_with_hint(ex, sample.sample.image, &sample.sample.view, sample.sample.has_view,
                type, 0, &selected->image, flat3d_pool_consuming, volume ? NULL : &sample_view);
            if (vk_texture_deferred()) return VK_TEXTURE_SAMPLE_DEFERRED;
            if (selected->view) {
                const int shares_image = !volume && selected->image == sample.sample.image->image;
                if (shares_image && sample_hold) {
                    selected->hold = sample_hold;
                    vk_texture_table_view_hold_retain(selected->hold);
                } else {
                    if (native_hold_calls) ++*native_hold_calls;
                    selected->hold = vk_texture_table_view_hold_locked(selected->image);
                    if (shares_image) sample_hold = selected->hold;
                }
                if (!selected->hold) {
                    named_table_reason(cut, cell, &sample, VK_TEXTURE_TABLE_NO_HOLD, (int)kind);
                    return VK_TEXTURE_SAMPLE_UNAVAILABLE;
                }
                cell->cold |= sample.cold;
                // Flat 3D is an operation-scoped GPU copy rather than another typed view of this image.
                if (selected->image != sample.sample.image->image) {
                    cell->reusable = 0;
                    cell->selection = (VkTableSelection){0};
                    RcRegistryPosition position = vk_exec_resource_position();
                    if (position.ordinal == UINT64_MAX) return VK_TEXTURE_SAMPLE_UNAVAILABLE;
                    cell->refresh_by = (RcRegistryPosition){position.scene, position.ordinal + 1};
                }
            } else {
                uint8_t missing = selected->image ? VK_TEXTURE_TABLE_MISSING_VIEW : VK_TEXTURE_TABLE_WRONG_KIND;
                if (missing == VK_TEXTURE_TABLE_MISSING_VIEW) cell->reusable = 0;
                named_table_reason(cut, cell, &sample, missing, (int)kind);
                if (missing == VK_TEXTURE_TABLE_MISSING_VIEW) cell->retry = missing;
            }
        }
        if (!selected->view) {
            *selected = (TextureTableView){.view = named_table_default(kind)};
            if (sample.outcome == VK_TEXTURE_TABLE_HISTORY_UNAVAILABLE) {
                cell->history_standins |= 1u << kind;
                cell->history_format = sample.format;
            }
        }
    }
    cell->resolved_view = 1;
    return VK_TEXTURE_SAMPLE_READY;
}

static int named_table_resolve_pending(VkExec *ex, TextureTableRefresh *r, const uint64_t *census_dirty,
                                       const uint64_t *proof_dirty) {
    const NamedTableBase *prefix = r->cut == ex->dc->table_prefix_cut ? ex->dc->table_prefix_base : NULL;
    const int measure = prefix && prefix->measure_prefix;
    uint32_t *native_hold_calls = r->full && named_table_delta_trace_on() ? &r->native_hold_calls : NULL;
    if (measure) {
        r->prefix_capture_ns = prefix->capture_ns;
        r->prefix_views = prefix->nviews;
    }
    for (uint32_t i = 0; i < r->count; i++) {
        TextureTableCell *cell = &r->cells[i];
        if (cell->resolved_view) continue;
        // A dependency can expose a prepared image or a newer registration before the next frame.
        // Revalidating the unchanged refused registration cannot open another allocation attempt.
        uint64_t refused = !r->full && !r->prefix_delta && named_table.sampled_retry_frame == r->frame &&
            named_table.retry[cell->id] == VK_TEXTURE_TABLE_CAPACITY ? named_table.registrations[cell->id] : 0;
        // Rotate the bounded timing sample across cells as the logical position advances.
        const int sampled = measure && ((i + r->position.ordinal / 2) & 127) == 0;
        const uint64_t started = sampled ? kern_now_ns() : 0;
        const NamedTableBaseCell *old = prefix ? named_table_prefix_cell(prefix, cell->id) : NULL;
        const int eligible = old && old->reusable &&
            vk_exec_effects_read_allowed(old->resolved.offset, old->resolved.size);
        const uint32_t proved_kinds = eligible && prefix->proof_mode == 2 ? prefix->kinds & r->kinds : 0;
        const int carry = proved_kinds == r->kinds && proof_dirty &&
            !(proof_dirty[cell->id / 64] & (UINT64_C(1) << (cell->id % 64)));
        if (old && old->reusable && prefix->proof_mode == 2 && !eligible) old = NULL;
        const uint32_t retained = named_table_apply_prefix(prefix, old, r->position, r->kinds, cell, proved_kinds, carry);
        const uint64_t resolved_start = sampled ? kern_now_ns() : 0;
        if (route_cadence_on) r->material_lookups += retained != r->kinds;
        int status = named_table_resolve(r->cut, ex, r->kinds, cell, r->creation_deadline,
                                         refused, retained, native_hold_calls);
        if (measure) {
            r->prefix_all += retained == r->kinds;
            r->prefix_partial += retained && retained != r->kinds;
            r->prefix_miss += !retained;
            if (sampled) {
                r->prefix_samples++;
                r->prefix_sample_ns += resolved_start - started;
                r->resolve_sample_ns += kern_now_ns() - resolved_start;
            }
        }
        if (eligible && census_dirty && prefix->kinds == r->kinds) {
            ++table_reuse_census.eligible;
            table_reuse_census.reused += proved_kinds == r->kinds;
            if (sampled) {
                ++table_reuse_census.eligible_samples;
                table_reuse_census.eligible_apply_ns += resolved_start - started;
                table_reuse_census.eligible_resolve_ns += kern_now_ns() - resolved_start;
            }
        }
        if (status == VK_TEXTURE_SAMPLE_READY) {
            if (census_dirty) {
                uint32_t id = cell->id;
                if (census_dirty[id / 64] & (UINT64_C(1) << (id % 64))) table_reuse_census.dirty++;
                else {
                    uint64_t elapsed = sampled ? kern_now_ns() - started : 0;
                    if (retained == r->kinds) {
                        table_reuse_census.clean_proved++;
                        if (sampled) table_reuse_census.proved_samples++, table_reuse_census.proved_sample_ns += elapsed;
                    } else {
                        table_reuse_census.clean_unproved++;
                        if (sampled) table_reuse_census.unproved_samples++, table_reuse_census.unproved_sample_ns += elapsed;
                    }
                }
            }
            r->cold += cell->cold;
            continue;
        }
        named_table_release_cell(cell);
        memset(cell->views, 0, sizeof cell->views);
        r->failure = (uint8_t)status;
        r->failed_cell = cell->id;
        return 0;
    }
    return 1;
}

static int named_table_watch_ready(void) {
    if (named_table.watch.ranges) return 1;
    named_table.watch.exact = rt_knob("TEXTURE_TABLE_EXACT_DEPS", "1") != 0;
    named_table.watch.ranges = named_table.watch.exact ?
        fresh_deps_create_start_indexed(TABLE_REGION_COUNT, TABLE_REGION_SHIFT) :
        fresh_deps_create(TABLE_REGION_COUNT, TABLE_REGION_SHIFT);
    if (!named_table.watch.ranges) return 0;
    named_table.watch.address_affected = named_table_address_affected;
    if (named_table.watch.exact && named_address_group_enabled())
        named_table.watch.address_grouped = named_address_visit;
    vk_mem_dependency_watch();
    return 1;
}

static void named_table_watch_refresh(RcRegistryPosition position, int groups_safe) {
    named_table_serial_rows = 0;
    if (route_cadence_on) {
        named_table_recheck_frame(__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED));
        named_table_frontier_reason = position.scene != named_table.position.scene ? TABLE_DEADLINE_SCENE :
            position.ordinal < named_table.position.ordinal ? TABLE_DEADLINE_BACKWARDS : TABLE_DEADLINE_DUE;
    }
    // A scheduled producer can be in a later submission even though this read still
    // uses the current projection's proof. Keep its full position when testing the deadline.
    texture_table_frontier_visit(&named_table.frontier, named_table.position, position, named_table_dirty_frontier, NULL);
    const uint32_t epoch = vk_texture_epoch();
    if (named_table.epoch != epoch && position.scene == named_table.position.scene) {
        // Compatibility preparation reads a submission snapshot. A new snapshot needs
        // its own preparation even if the command recorder kept the same scene.
        if (route_cadence_on) named_table_frontier_reason = TABLE_DEADLINE_SCENE;
        for (uint32_t i = 0; i < named_table.frontier.heap.count; ++i) {
            const uint32_t id = named_table.frontier.heap.ids[i];
            if (named_table.compatibility_window[id]) named_table_dirty_frontier(id, NULL);
        }
    }
    named_table.watch.group_topology = 0;
    if (named_address_groups && groups_safe && position.scene == named_table.position.scene &&
        position.ordinal >= named_table.position.ordinal && vk_exec_recording_fence() && !vk_exec_turn_due() &&
        vk_texture_table_cut_current_locked(named_table.cut)) {
        named_table.watch.group_authority = rc_registry_authority_epoch(rc_registry_runtime());
        if (named_table.watch.group_authority) named_table.watch.group_topology = vk_native_effect_topology();
    }
    texture_table_watch_changes(&named_table.watch, epoch, named_table.epoch != epoch);
    named_table.watch.group_topology = 0;
    if (!texture_table_precise_epoch() && named_table.epoch != epoch) {
        vk_mem_gen_lock_shared();
        texture_table_watch_scene(&named_table.watch, epoch);
        vk_mem_gen_unlock_shared();
    }
    for (uint32_t node = fresh_deps_first(named_table.watch.ranges); node; node = fresh_deps_next(named_table.watch.ranges, node))
        named_table_dirty_observed((uint32_t)fresh_deps_owner(named_table.watch.ranges, node) - 1, CAD_DIRTY_WATCH_ROWS);
}

static void named_table_open_window(TextureTableRefresh *r) {
    r->frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    ROUTE_CALL(ROUTE_LOCK, plat_mutex_lock(&pool_mt));
    named_marks_collect();
    if (PL.frame != r->frame) PL.frame = r->frame, PL.frame_ns = 0;
    r->creation_deadline = pool_creation_deadline();
    plat_mutex_unlock(&pool_mt);
}

static void named_table_schedule_pending(const TextureTableRefresh *r) {
    if (!named_table.retries) return;
    const int later_frame = named_table.sampled_retry_frame != r->frame;
    if (!later_frame && (!named_table.backlog ||
            (r->creation_deadline && kern_now_ns() >= r->creation_deadline))) return;
    for (uint32_t word = 0; word < (VK_POOL_TEX + 63) / 64; word++) {
        for (uint64_t left = named_table.pending[word]; left; left &= left - 1) {
            uint32_t id = word * 64 + (uint32_t)__builtin_ctzll(left);
            if (later_frame || named_table.retry[id] == VK_TEXTURE_TABLE_BUDGET) named_table_dirty_observed(id, CAD_DIRTY_RETRY_ROWS);
        }
    }
}

static int named_table_continuation_scope(const NamedTableBase *prefix, const TextureTableRefresh *refresh,
                                         RcRegistryPosition original) {
    if (!prefix || prefix->proof_mode != 2 || prefix->epoch != named_table.projection_epoch ||
        prefix->kinds != refresh->kinds || !named_table_prefix_forward(refresh->position) ||
        rc_registry_position_compare(refresh->position, original)) return 0;
    // A flat texture under a 3D binding can require an operation-scoped copy, including
    // when a previously absent copy becomes admissible without a registration change.
    for (uint32_t pending = refresh->kinds; pending; pending &= pending - 1) {
        const int kind = __builtin_ctz(pending);
        if (res_view_type(pool_kind_type(kind)) == VK_IMAGE_VIEW_TYPE_3D) return 0;
    }
    return 1;
}

static unsigned named_table_prefix_fallback_reason(const NamedTableBase *prefix,
    const TextureTableRefresh *r, RcRegistryPosition original, int journals, int epoch, int writes, int census) {
    if (!prefix) return CAD_PREFIX_NO_BASE;
    if (prefix->proof_mode != 2) return CAD_PREFIX_MODE;
    if (prefix->epoch != named_table.projection_epoch) return CAD_PREFIX_EPOCH;
    if (prefix->kinds != r->kinds) return CAD_PREFIX_KINDS;
    if (!named_table_prefix_forward(r->position) || rc_registry_position_compare(r->position, original))
        return CAD_PREFIX_ORDER;
    for (uint32_t pending = r->kinds; pending; pending &= pending - 1)
        if (res_view_type(pool_kind_type(__builtin_ctz(pending))) == VK_IMAGE_VIEW_TYPE_3D)
            return CAD_PREFIX_VOLUME;
    if (!named_table_continuation_delta_on()) return CAD_PREFIX_DISABLED;
    if (!writes) return CAD_PREFIX_WRITES;
    if (!journals) return CAD_PREFIX_JOURNAL;
    if (!epoch) return CAD_PREFIX_PROOF_EPOCH;
    if (census) return CAD_PREFIX_CENSUS;
    return CAD_PREFIX_LIVE_JOURNAL;
}

static int named_table_continuation_work(const VkTextureTableCut *original, uint64_t *work) {
    // The first journal was installed -> original. Add cells whose live name changed after the
    // original cut; only these can require the retained prefix proof in preference to live resolution.
    return vk_texture_table_live_changes_locked(original, table_reuse_mark, work);
}

// Planning serializes logical desired state only. Completion, old set reclamation, texture retirement and
// upload progress never need this lock. In particular a converted source may release the texture lock here.
static TextureTableRefresh named_table_prepare(VkExec *ex, const VkPipeInfo *info) {
    CADENCE_SCOPE(cadence_plan, CAD_NAMED_PLAN_NS);
    ROUTE_STAGE(route_plan, ROUTE_NAMED_PLAN);
    NamedTableCostProbe cost __attribute__((cleanup(named_table_cost_end))) = named_table_cost_begin(TABLE_COST_PLAN);
    const int census = table_reuse_census_on();
    const uint64_t census_plan_start = census ? kern_now_ns() : 0;
    if (census) table_reuse_census.plans++;
    TextureTableRefresh r = {0};
    uint64_t started = 0;
    RcRegistryPosition position = vk_exec_resource_position();
    TextureTableRefresh *retry = ex->dc->table_retry;
    if (retry) {
        if (census) table_reuse_census.retries++;
        if (rc_registry_position_compare(position, retry->position)) rt_fatal("vk: texture table replay changed original position");
        ex->dc->table_retry = NULL;
        r = *retry;
        free(retry);
        r.plan_ns = 0;
        cost.retry = 1;
        named_table_cost_work(&cost, &r, 0);
        ROUTE_CALL(ROUTE_LOCK, vk_texture_lock());
        if (!named_table_watch_ready()) { r.failure = VK_TEXTURE_SAMPLE_UNAVAILABLE; goto incomplete; }
        named_table_retry_rebase(&r);
        started = kern_now_ns();
        named_table_cost_phase(&cost, TABLE_COST_ROWS);
        const int resolved = named_table_resolve_pending(ex, &r, NULL, NULL);
        named_table_cost_phase(&cost, TABLE_COST_FINISH);
        if (!resolved) goto incomplete;
        r.plan_ns = kern_now_ns() - started;
        named_table_recheck_work(&r);
        vk_texture_unlock();
        return r;
    }
    r.position = position;
    if (!rc_registry_position_valid(position) || !rc_registry_position_open(rc_registry_runtime(), position) ||
        (!ex->dc->table_prefix_cut && !nvn_texture_pool_publication_identity(ex->tex_pool).incarnation) ||
        ex->dc->flat3d_pool_ready) return r;
    r.kinds = (uint32_t)info->pool & ((1u << VK_POOL_KINDS) - 1u);
    if (info->pool & (1u << (VK_POOL_KINDS + 1))) return r;
    named_table_open_window(&r);
    ROUTE_CALL(ROUTE_LOCK, vk_texture_lock());
    r.cut = ex->dc->table_prefix_cut;
    if (r.cut) vk_texture_table_cut_retain_locked(r.cut);
    else r.cut = vk_texture_table_cut_locked(ex->tex_pool);
    if (!r.cut) { vk_texture_unlock(); return r; }
    uint64_t pool = vk_texture_table_cut_pool(r.cut);
    if (pool == vk_texture_table_cut_pool(named_table.cut)) r.kinds |= named_table.kinds;
    if (!r.kinds) goto incomplete;
    if (!named_table_watch_ready()) goto incomplete;
    r.full = ex->dc->table_prefix_base || !named_table.installed || named_table.kinds != r.kinds ||
        vk_texture_table_cut_pool(r.cut) != vk_texture_table_cut_pool(named_table.cut);
    if (!r.full && r.cut != named_table.cut && !vk_texture_table_changes_locked(named_table.cut, r.cut, named_table_dirty_authored, NULL))
        r.full = 1;
    const NamedTableBase *prefix = r.cut == ex->dc->table_prefix_cut ? ex->dc->table_prefix_base : NULL;
    const int carry_proof = prefix && prefix->proof_mode == 2 && prefix->epoch == named_table.projection_epoch &&
        named_table_prefix_forward(position);
    const int delta_scope = named_table_continuation_scope(prefix, &r, ex->dc->table_prefix_at) &&
        named_table_continuation_delta_on();
    const NamedTableProofEpoch proof_epoch = carry_proof ? named_table_proof_epoch() : (NamedTableProofEpoch){0};
    const int writes_known = delta_scope &&
        named_table_visit_write_ranges(named_table_observe_write_range, &named_table.watch);
    named_table_cost_phase(&cost, TABLE_COST_WATCH);
    named_table_watch_refresh(position, !r.full && !prefix && r.cut == named_table.cut);
    named_table_cost_phase(&cost, TABLE_COST_BUILD);
    uint64_t *census_dirty = NULL;
    if (census && r.full) {
        const uint64_t sample = kern_now_ns();
        census_dirty = table_reuse_probe(&r, ex->dc->table_prefix_base);
        table_reuse_census.setup_ns += kern_now_ns() - sample;
    }
    uint64_t proof_mask[(VK_POOL_TEX + 63) / 64];
    const int journal_ok = carry_proof && named_table_prefix_changes(r.cut, proof_mask);
    const int epoch_ok = journal_ok && named_table_proof_epoch_current(proof_epoch, position);
    const uint64_t *proof_dirty = epoch_ok ? proof_mask : NULL;
    const uint64_t *work = named_table.dirty;
    if (r.full && proof_dirty && writes_known && !census) {
        if (named_table_continuation_work(r.cut, proof_mask)) {
            // The installed projection still is the one observed before parking. Advance it using
            // the ordinary invalidation graph and registration journals. Changed rows select through
            // the original cut and can consume a retained view proof; untouched rows keep their owner.
            r.full = 0;
            r.prefix_delta = 1;
            r.prefix_kept = named_table.live;
            work = proof_mask;
        } else {
            proof_dirty = NULL;
        }
    }
    if (route_cadence_on && r.full && ex->dc->table_prefix_cut)
        route_cadence_add(named_table_prefix_fallback_reason(prefix, &r, ex->dc->table_prefix_at,
            journal_ok, epoch_ok, writes_known, census), 1);
    if (r.full) vk_texture_table_members_locked(r.cut, named_table_dirty, NULL);
    else if (!r.prefix_delta) named_table_schedule_pending(&r);
    uint32_t count = 0;
    for (uint32_t i = 0; i < (VK_POOL_TEX + 63) / 64; i++) count += (uint32_t)__builtin_popcountll(work[i]);
    if (count && !(r.cells = calloc(count, sizeof *r.cells))) { r.failure = VK_TEXTURE_SAMPLE_UNAVAILABLE; goto incomplete; }
    for (uint32_t word = 0; word < (VK_POOL_TEX + 63) / 64; word++) {
        for (uint64_t cells = work[word]; cells; cells &= cells - 1) {
            TextureTableCell *cell = &r.cells[r.count++];
            cell->id = word * 64 + (uint32_t)__builtin_ctzll(cells);
            if (r.prefix_delta) r.prefix_kept -= named_table.registrations[cell->id] != 0;
        }
    }
    named_table_cost_work(&cost, &r, 0);
    if (count && vk_exec_turn_due()) { r.wait_turn = 1; goto incomplete; }
    if (count) started = kern_now_ns();
    named_table_cost_phase(&cost, TABLE_COST_ROWS);
    const int resolved = named_table_resolve_pending(ex, &r, census_dirty, proof_dirty);
    named_table_cost_phase(&cost, TABLE_COST_FINISH);
    if (!resolved) goto incomplete;
    if (started) r.plan_ns = kern_now_ns() - started;
    for (uint32_t i = 0; !r.full && i < named_table_serial_rows; ++i) {
        const uint32_t id = named_table_serial_cells[i];
        named_table_serial_without_repair += !(work[id / 64] & (UINT64_C(1) << (id % 64)));
    }
    named_table_recheck_work(&r);
    if (census && !r.full && !count && r.cut == named_table.cut && r.kinds == named_table.kinds &&
        r.position.scene == named_table.position.scene && r.position.ordinal >= named_table.position.ordinal) {
        table_reuse_census.adjacent_empty++;
        table_reuse_census.adjacent_empty_ns += kern_now_ns() - census_plan_start;
    }
    vk_texture_unlock();
    return r;

incomplete:
    if (started) r.plan_ns = kern_now_ns() - started;
    if (started) named_table_recheck_work(&r);
    vk_texture_unlock();
    if (r.plan_ns) {
        ROUTE_CALL(ROUTE_LOCK, plat_mutex_lock(&pool_mt));
        if (PL.frame == r.frame) PL.frame_ns += r.plan_ns;
        plat_mutex_unlock(&pool_mt);
        r.plan_ns = 0;
    }
    if (r.failure == VK_TEXTURE_SAMPLE_DEFERRED) { named_table_retry_save(ex, &r); return r; }
    uint8_t wait = r.wait_turn, failure = r.failure;
    uint32_t failed_cell = r.failed_cell;
    named_table_refresh_release(&r);
    r.wait_turn = wait;
    r.failure = failure;
    r.failed_cell = failed_cell;
    return r;
}

static int named_table_view(uint32_t entry, const VkTextureTableViewHold **hold) {
    *hold = named_table.installed ? named_table.holds[entry] : NULL;
    return named_table.installed;
}

static void named_table_forget(void) {
    if (!named_table.installed && !named_table.watch.ranges) return;
    named_table_projection_changed();
    ROUTE_CALL(ROUTE_LOCK, vk_texture_lock());
    named_address_forget();
    vk_texture_table_cut_release_locked(named_table.cut);
    named_table.cut = NULL;
    vk_texture_unlock();
    for (uint32_t i = 0; i < VK_POOL_TEX * VK_POOL_KINDS; i++) {
        if (named_table.holds[i]) vk_texture_table_view_hold_release(named_table.holds[i]);
        named_table.holds[i] = NULL;
    }
    fresh_deps_destroy(named_table.watch.ranges);
    named_table.watch = (TextureTableWatch){0};
    vk_pool_frontier_reset(&named_table.frontier.heap);
    memset(named_table.registrations, 0, sizeof named_table.registrations);
    memset(named_table.direct_views, 0, sizeof named_table.direct_views);
    memset(named_table.dirty, 0, sizeof named_table.dirty);
    memset(named_table.native_by_kind, 0, sizeof named_table.native_by_kind);
    memset(named_table.pending, 0, sizeof named_table.pending);
    memset(named_table.retry, 0, sizeof named_table.retry);
    named_table.live = named_table.backlog = named_table.retries = 0;
    named_table.installed = 0;
}

typedef struct {
    uint64_t next_frame, full, default_checks, final_checks, unchanged_native, changed_native, owner_changes;
    uint64_t table_writes, driver_writes, whole_rewrites, resolve_ns, install_ns;
    uint64_t prefix_all, prefix_partial, prefix_miss, prefix_views, prefix_capture_ns;
    uint64_t prefix_samples, prefix_sample_ns, resolve_sample_ns, default_kind_checks_skipped, native_hold_calls;
} NamedTableDeltaStats;

static NamedTableDeltaStats named_table_delta_stats;

// The trace compares each planned view with the still-installed projection before either mode changes it.
static void named_table_delta_measure(const TextureTableRefresh *r, int delta, uint32_t clear_kinds) {
    NamedTableDeltaStats *s = &named_table_delta_stats;
    const uint64_t selected = (uint64_t)r->count * __builtin_popcount(r->kinds);
    ++s->full;
    const uint32_t clear_count = (uint32_t)__builtin_popcount(clear_kinds);
    const uint64_t prepared_in_clear = (uint64_t)r->count * __builtin_popcount(clear_kinds & r->kinds);
    s->default_checks += (uint64_t)VK_POOL_TEX * clear_count - (delta ? prepared_in_clear : 0);
    s->default_kind_checks_skipped += (uint64_t)VK_POOL_TEX * (VK_POOL_KINDS - clear_count);
    s->native_hold_calls += r->native_hold_calls;
    s->final_checks += selected;
    s->resolve_ns += r->plan_ns;
    s->prefix_all += r->prefix_all;
    s->prefix_partial += r->prefix_partial;
    s->prefix_miss += r->prefix_miss;
    s->prefix_views += r->prefix_views;
    s->prefix_capture_ns += r->prefix_capture_ns;
    s->prefix_samples += r->prefix_samples;
    s->prefix_sample_ns += r->prefix_sample_ns;
    s->resolve_sample_ns += r->resolve_sample_ns;
    for (uint32_t i = 0; i < r->count; ++i) {
        const TextureTableCell *cell = &r->cells[i];
        for (uint32_t kinds = r->kinds; kinds; kinds &= kinds - 1) {
            uint32_t k = (uint32_t)__builtin_ctz(kinds);
            uint32_t entry = k * VK_POOL_TEX + cell->id;
            const TextureTableView *view = &cell->views[k];
            int same_owner = named_table.holds[entry] == view->hold;
            int same = same_owner && PL.image[entry] == view->image && PL.view[entry] == view->view;
            s->unchanged_native += view->image && same;
            s->changed_native += view->image && !same;
            s->owner_changes += !same_owner;
        }
    }
}

static void named_table_delta_report(uint64_t frame, int delta) {
    NamedTableDeltaStats *s = &named_table_delta_stats;
    if (frame < s->next_frame) return;
    s->next_frame = frame + 60;
    rt_log("resource-core texture-table delta frame=%llu enabled=%d full=%llu default_checks=%llu final_checks=%llu "
           "unchanged_native=%llu changed_native=%llu owner_changes=%llu table_writes=%llu driver_writes=%llu "
           "whole_rewrites=%llu resolve_ns=%llu install_ns=%llu prefix_all=%llu prefix_partial=%llu "
           "prefix_miss=%llu prefix_views=%llu prefix_capture_ns=%llu prefix_samples=%llu prefix_sample_ns=%llu "
           "resolve_sample_ns=%llu default_kind_checks_skipped=%llu native_hold_calls=%llu",
        (unsigned long long)frame, delta, (unsigned long long)s->full, (unsigned long long)s->default_checks,
        (unsigned long long)s->final_checks, (unsigned long long)s->unchanged_native, (unsigned long long)s->changed_native,
        (unsigned long long)s->owner_changes, (unsigned long long)s->table_writes, (unsigned long long)s->driver_writes,
        (unsigned long long)s->whole_rewrites, (unsigned long long)s->resolve_ns, (unsigned long long)s->install_ns,
        (unsigned long long)s->prefix_all, (unsigned long long)s->prefix_partial, (unsigned long long)s->prefix_miss,
        (unsigned long long)s->prefix_views, (unsigned long long)s->prefix_capture_ns, (unsigned long long)s->prefix_samples,
        (unsigned long long)s->prefix_sample_ns, (unsigned long long)s->resolve_sample_ns,
        (unsigned long long)s->default_kind_checks_skipped, (unsigned long long)s->native_hold_calls);
}

static void named_table_install(VkExec *ex, int index, TextureTableRefresh *r) {
    CADENCE_SCOPE(cadence_install, CAD_NAMED_INSTALL_NS);
    ROUTE_STAGE(route_install, ROUTE_NAMED_INSTALL);
    NamedTableCostProbe cost __attribute__((cleanup(named_table_cost_end))) = named_table_cost_begin(TABLE_COST_INSTALL);
    named_table_cost_work(&cost, r, index < 0);
    const uint64_t prefix_install_at = route_cadence_on && r->full && ex->dc->table_prefix_base ? kern_now_ns() : 0;
    if (PL.frame == r->frame) PL.frame_ns += r->plan_ns;
    const int indirect = index < 0;
    uint64_t from = indirect ? 0 : PL.set_synced[index];
    uint64_t before_writes = PL.logn;
    const uint64_t driver_writes = route_cadence_on ? PL.writes : 0;
    const int cut_rotation = route_cadence_on && r->cut != named_table.cut;
    const int capture = route_cadence_work_capture && named_table.watch.capture;
    int take = !indirect && (PL.cur != index || PL.cur_fence != ex->fence);
    if (indirect) pool_journal_only = 1;
    else {
        if (take) sampler_pool_observer_rotate(index);
        PL.cur = index;
        PL.set = PL.sets[index];
        PL.set_fence[index] = PL.cur_fence = ex->fence;
        if (take) PL.sealed = 0;
        if (!PL.publication[index]) PL.publication[index] = vk_texture_publication_create_indexed(VK_POOL_KINDS * VK_POOL_TEX);
    }
    __atomic_store_n(&pool_ready_generation, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&pool_ready_authority, 0, __ATOMIC_RELEASE);
    ROUTE_CALL(ROUTE_LOCK, vk_texture_lock());
    named_table_cost_phase(&cost, TABLE_COST_BUILD);
    if (r->full || r->count || r->cut != named_table.cut || r->base) named_table_projection_changed();
    if (!named_table.installed) {
        pool_association_clear();
        pool_compatibility_drop(1);
        for (uint32_t id = 0; id < VK_POOL_TEX; id++) pool_hold(id, 0);
    }
    static int delta_mode;
    int delta = 0, trace = 0;
    uint64_t measured_at = 0, driver_before = 0, rewrites_before = 0;
    if (r->full) {
        if (!delta_mode) delta_mode = rt_knob("TEXTURE_TABLE_DELTA", "1") ? 2 : 1;
        delta = delta_mode == 2;
        trace = named_table_delta_trace_on();
        // The first named install initializes all default bindings. Until the named projection is
        // dropped, only its installed kinds can contain values other than the typed defaults.
        const uint32_t clear_kinds = delta && named_table.installed ? named_table.kinds : (1u << VK_POOL_KINDS) - 1;
        if (trace) {
            named_table_delta_measure(r, delta, clear_kinds);
            driver_before = PL.writes;
            rewrites_before = PL.rewrites;
            measured_at = kern_now_ns();
        }
        // Every prepared cell supplies its final value for each requested kind. Clear the omitted
        // entries here and let the install below compare the prepared entries with their old owners.
        uint64_t prepared[(VK_POOL_TEX + 63) / 64] = {0};
        for (uint32_t i = 0; delta && i < r->count; i++) {
            uint32_t id = r->cells[i].id;
            prepared[id / 64] |= UINT64_C(1) << (id % 64);
        }
        for (uint32_t kinds = clear_kinds; kinds; kinds &= kinds - 1) {
            uint32_t k = (uint32_t)__builtin_ctz(kinds);
            VkImageView fallback = named_table_default(k);
            int selected = (r->kinds & (1u << k)) != 0;
            for (uint32_t id = 0; id < VK_POOL_TEX; id++) {
                if (selected && (prepared[id / 64] & (UINT64_C(1) << (id % 64)))) continue;
                uint32_t entry = k * VK_POOL_TEX + id;
                VkTextureTableViewHold *old = named_table.holds[entry];
                named_table.holds[entry] = NULL;
                pool_set_image(k, id, VK_NULL_HANDLE, fallback);
                if (old) vk_texture_table_view_hold_release_locked(old);
            }
        }
        for (uint32_t id = 0; id < VK_POOL_TEX; id++) {
            named_address_detach(id);
            if (named_table.registrations[id]) texture_table_watch_set(&named_table.watch, id, (RcSourceRange){0}, (RcSourceRange){0});
            named_table.registrations[id] = 0;
            named_table.direct_views[id] = (TextureTableDirectViews){0};
        }
        memset(named_table.native_by_kind, 0, sizeof named_table.native_by_kind);
        memset(named_table.pending, 0, sizeof named_table.pending);
        memset(named_table.retry, 0, sizeof named_table.retry);
        named_table.live = named_table.backlog = named_table.retries = 0;
        vk_pool_frontier_reset(&named_table.frontier.heap);
    }
    named_table.installed = 1;
    named_table_cost_phase(&cost, TABLE_COST_ROWS);
    for (uint32_t i = 0; i < r->count; i++) {
        TextureTableCell *cell = &r->cells[i];
        named_address_detach(cell->id);
        int direct = cell->selection.kind == VK_TABLE_SELECTION_NATIVE && !cell->retry;
        TextureTableDirectViews selected = {0};
        for (uint32_t missing = cell->history_standins; missing; missing &= missing - 1) {
            RcRegistryPosition at = vk_exec_resource_position();
            vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_HISTORICAL_VIEW,
                .program=ex->prog ? ex->prog->serial : 0,.cell=cell->id,
                .format=cell->history_format,.binding=(uint32_t)__builtin_ctz(missing)}, at.scene,at.ordinal);
        }
        for (uint32_t pending = r->kinds; pending; pending &= pending - 1) {
            uint32_t k = (uint32_t)__builtin_ctz(pending);
            uint32_t entry = k * VK_POOL_TEX + cell->id;
            TextureTableView *view = &cell->views[k];
            VkTextureTableViewHold *old = named_table.holds[entry];
            const int same_binding = PL.image[entry] == view->image && PL.view[entry] == view->view;
            if (direct) direct = texture_table_direct_view_append(&selected, view->image, view->hold);
            if (same_binding && old == view->hold) {
                // Preserve the installed reference and drop the plan's duplicate under the lock above.
                if (r->full) named_table.native_by_kind[k] += view->image != VK_NULL_HANDLE;
                if (old) vk_texture_table_view_hold_release_locked(old);
                view->hold = NULL;
                continue;
            }
            named_table.holds[entry] = view->hold;
            view->hold = NULL;
            if (!r->full) named_table.native_by_kind[k] -= PL.image[entry] != VK_NULL_HANDLE;
            named_table.native_by_kind[k] += view->image != VK_NULL_HANDLE;
            // The selected source can change custody while the Vulkan image and view stay equal.
            // Send that new use through the same descriptor history as a changed Vulkan view.
            if (same_binding) pool_write(k, cell->id, view->view, VK_NULL_HANDLE);
            else pool_set_image(k, cell->id, view->image, view->view);
            if (old) vk_texture_table_view_hold_release_locked(old);
        }
        if (capture && cell->id % 257 == 17)
            route_cadence_event(CAD_TABLE_CELLS, cell->id, cell->authored.offset, cell->resolved.offset);
        named_table.live -= named_table.registrations[cell->id] != 0;
        named_table.live += cell->registration != 0;
        named_table.registrations[cell->id] = cell->registration;
        named_table.authored[cell->id] = cell->authored;
        named_table.resolved[cell->id] = cell->resolved;
        named_table.reusable[cell->id] = cell->reusable && !cell->retry;
        named_table.selection[cell->id] = cell->retry ? (VkTableSelection){0} : cell->selection;
        named_table.direct_views[cell->id] = direct ? selected : (TextureTableDirectViews){0};
        named_table.compatibility_window[cell->id] = cell->compatibility_window && !cell->retry;
        named_table_retry_cell(cell->id, cell->retry);
        if (!texture_table_watch_set(&named_table.watch, cell->id, cell->authored, cell->resolved))
            named_table.dirty[cell->id / 64] |= UINT64_C(1) << (cell->id % 64);
        else {
            named_table.dirty[cell->id / 64] &= ~(UINT64_C(1) << (cell->id % 64));
            if (!rc_registry_position_valid(cell->refresh_by)) named_address_attach(cell->id, r->cut, r->kinds);
        }
        texture_table_frontier_set(&named_table.frontier, cell->id, r->position, cell->refresh_by);
    }
    if (named_table.cut) vk_texture_table_cut_release_locked(named_table.cut);
    named_table.cut = r->cut;
    r->cut = NULL;
    if (r->count) named_table.sampled_retry_frame = r->frame;
    pool_note_load(named_table.backlog, PL.frame);
    named_table.kinds = r->kinds;
    named_table.position = vk_exec_resource_position();
    named_table.epoch = vk_texture_epoch();
    if (r->changed && !++named_table.sequence) rt_fatal("vk: texture table generation exhausted");
    named_table_cost_phase(&cost, indirect ? TABLE_COST_FINISH : TABLE_COST_DRIVER);
    if (indirect) pool_journal_only = 0;
    else {
        if (named_table.set_sequence[index] != named_table.sequence || PL.set_rebuild[index]) {
            if (!++named_table.physical_generation) rt_fatal("vk: texture table set generation exhausted");
            named_table.set_generation[index] = named_table.physical_generation;
        }
        if (take || PL.set_rebuild[index] || from != before_writes) pool_catch_up(from, before_writes);
        else pool_flush();
        PL.set_synced[index] = PL.logn;
        named_table.set_sequence[index] = named_table.sequence;
        PL.ready = 1;
    }
    if (!indirect) named_table_cost_phase(&cost, TABLE_COST_FINISH);
    PL.wanted_reconcile = 0;
    vk_texture_unlock();
    if (trace) {
        NamedTableDeltaStats *s = &named_table_delta_stats;
        s->install_ns += kern_now_ns() - measured_at;
        s->table_writes += PL.logn - before_writes;
        s->driver_writes += PL.writes - driver_before;
        s->whole_rewrites += PL.rewrites - rewrites_before;
        named_table_delta_report(r->frame, delta);
    }
    if (prefix_install_at) {
        route_cadence_add(CAD_PREFIX_FULL, 1);
        route_cadence_add(CAD_PREFIX_CELLS, r->count);
        route_cadence_add(CAD_PREFIX_RESOLVE_NS, r->plan_ns);
        route_cadence_add(CAD_PREFIX_INSTALL_NS, kern_now_ns() - prefix_install_at);
    }
    if (route_cadence_on) {
        route_cadence_add(CAD_TABLE_CELLS, r->count);
        route_cadence_add(CAD_MATERIAL_LOOKUPS, r->material_lookups);
        route_cadence_add(CAD_CONTINUATION_PLANS, r->prefix_delta && !r->full);
        route_cadence_add(CAD_CONTINUATION_KEPT, r->prefix_delta && !r->full ? r->prefix_kept : 0);
        route_cadence_add(CAD_DESCRIPTOR_WRITES, PL.logn - before_writes);
        route_cadence_add(CAD_PHYSICAL_WRITES, PL.writes - driver_writes);
        route_cadence_add(CAD_CUT_ROTATIONS, cut_rotation);
        route_cadence_add(CAD_CUT_WITHOUT_WRITES, cut_rotation && PL.writes == driver_writes);
    }
    named_table_base_release(r->base);
    free(r->cells);
    *r = (TextureTableRefresh){0};
}

static void named_table_bind(VkExec *ex, const VkPipeInfo *info, int index, uint64_t part, int replay, uint32_t cold) {
    ex->dc->table_issue = (TextureTableIssued){0};
    uint32_t kinds = (uint32_t)info->pool & ((1u << VK_POOL_KINDS) - 1u);
    if (!named_table.installed || !part || !kinds) return;
    uint32_t native_views = 0;
    for (uint32_t pending = kinds; pending; pending &= pending - 1)
        native_views += named_table.native_by_kind[(uint32_t)__builtin_ctz(pending)];
    ex->dc->table_issue = (TextureTableIssued){.exec = ex, .position = vk_exec_resource_position(),
        .pool = vk_texture_table_cut_pool(named_table.cut), .authored = vk_texture_table_cut_publication(named_table.cut),
        .generation = named_table.sequence, .part = part, .set = PL.sets[index], .index = (uint32_t)index,
        .queue_prefix = ex->dc->table_prefix_point,
        .set_generation = named_table.set_generation[index], .live = named_table.live, .kinds = kinds,
        .cold = cold, .native_views = native_views, .pending = named_table.retries, .compute = info->bind_point == VK_PIPELINE_BIND_POINT_COMPUTE, .replay = (uint8_t)replay};
}

static void named_table_issued(const VkExec *ex) {
    TextureTableIssued issue = ex->dc->table_issue;
    ex->dc->table_issue = (TextureTableIssued){0};
    RcRegistryPosition position = vk_exec_resource_position();
    RcRegistryPosition indirect = ex->dc->indirect_issue_at;
    ex->dc->indirect_issue_at = (RcRegistryPosition){0};
    if (rc_registry_position_valid(indirect) && !rc_registry_position_compare(indirect, position)) {
        vk_named_record_note_indirect(ex->cb);
        sampler_pending_clear(ex->dc);
    }
    if (issue.exec != ex || !issue.pool || rc_registry_position_compare(issue.position, position)) return;
    if (!issue.compute && vk_exec_named_worker_coverage_enabled)
        vk_exec_named_worker_observe((VkExecNamedWorkerPublication){issue.part, issue.pool, issue.authored,
            issue.generation, issue.set_generation, sampler_sets[issue.index].lease.generation, issue.index,
            issue.kinds}, issue.pending != 0, issue.queue_prefix != 0);
    if (PL.marks) named_marks_issue((int)issue.index, issue.kinds);
    if (!issue.live || !issue.native_views) return;
    static uint64_t reported[2];
    static int trace_mode;
    static unsigned trace_count, prefix_count;
    int trace = __atomic_load_n(&trace_mode, __ATOMIC_RELAXED);
    if (!trace) {
        trace = rt_knob("TEXTURE_TABLE_TRACE", "0") == 1 ? 2 : 1;
        __atomic_store_n(&trace_mode, trace, __ATOMIC_RELAXED);
    }
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    uint64_t window = frame / 120 + 1;
    if (trace == 2) {
        if (__atomic_fetch_add(&trace_count, 1, __ATOMIC_RELAXED) >= 256) return;
    } else if ((!issue.queue_prefix || __atomic_fetch_add(&prefix_count, 1, __ATOMIC_RELAXED) >= 128) &&
               __atomic_exchange_n(&reported[issue.compute], window, __ATOMIC_RELAXED) == window) return;
    rt_log("resource-core texture-table issued pool_id=%llu authored=%llu generation=%llu part=%llu "
           "descriptor_set=2 set=%p set_index=%u set_gen=%llu active=%u native_views=%u pending=%u kinds=%#x consumer=%s replay=%u cold=%u scene=%llu ordinal=%llu frame=%llu queue_prefix=%llu",
        (unsigned long long)issue.pool, (unsigned long long)issue.authored, (unsigned long long)issue.generation,
        (unsigned long long)issue.part, (void *)issue.set, issue.index, (unsigned long long)issue.set_generation,
        issue.live, issue.native_views, issue.pending, issue.kinds, issue.compute ? "compute" : "graphics", issue.replay, issue.cold, (unsigned long long)position.scene,
        (unsigned long long)position.ordinal, (unsigned long long)frame, (unsigned long long)issue.queue_prefix);
}
