"""Stage bounded original-cut row revalidation after an observed hard authority race."""
from hashlib import file_digest
import json
from pathlib import Path


OUT = Path(__file__).resolve().parents[1]
PARENT = OUT.parent/"resource-core-hybrid-player-tail-repair"
BASE = PARENT/"inputs/runtime"
LANE=OUT/"lane/runtime"
LANE.mkdir(parents=True,exist_ok=True)
SHA="67b09af3105008f5003eb253316b8a4d4f0ab838f1920b67a396fd6833bf2b19"
manifest=json.loads((PARENT/"input-manifest.json").read_bytes())


def digest(path):
    with path.open("rb") as f:
        return file_digest(f,"sha256").hexdigest()


def edit(name,pairs):
    b=BASE/name
    assert digest(b)==manifest["effective_source_inputs"]["runtime/"+name]
    data=b.read_text(encoding="utf-8")
    for a,z in pairs:
        if data.count(a)!=1:
            raise ValueError((name,a))
        data=data.replace(a,z)
    (LANE/name).write_text(data,encoding="utf-8")


assert digest(PARENT/"ocarina.exe")==SHA
edit("resource_core_registry.h",[
    ("uint64_t rc_registry_ordered_epoch(RcRegistry *);", """uint64_t rc_registry_ordered_epoch(RcRegistry *);
// Collect hard transitions during one declared original read. The affected byte intervals remain
// ordered by publication; an unknown interval, overflow or a closed original read refuses reuse.
typedef struct {
    RcRegistry *registry;
    RcRegistryPosition read;
    uint64_t authority;
} RcRegistryRangeWatch;
int rc_registry_range_watch_begin(RcRegistry *, RcRegistryPosition, RcRegistryRangeWatch *);
void rc_registry_range_watch_cancel(RcRegistryRangeWatch *);
uint64_t rc_registry_range_watch_finish(RcRegistryRangeWatch *, RcSourceRange *, uint32_t capacity, uint32_t *count);"""),
])
edit("resource_core_registry.c",[
    ("struct { RcSourceRange range; RcRegistryPosition future; } cohort_changes[256];",
     "struct { RcSourceRange range; RcRegistryPosition future; uint8_t hard; } cohort_changes[256];"),
    ("static void authority_epoch_advance(RcRegistry *r, RcSourceRange range, RcRegistryPosition future) {",
     "static void authority_epoch_advance(RcRegistry *r, RcSourceRange range, RcRegistryPosition future, int hard) {"),
    ("        r->cohort_changes[i].future = future;",
     "        r->cohort_changes[i].future = future;\n        r->cohort_changes[i].hard = hard != 0;"),
    ("static void authority_changed(RcRegistry *r, RcSourceRange range) {\n    authority_epoch_advance(r, range, (RcRegistryPosition){0});",
     "static void authority_changed(RcRegistry *r, RcSourceRange range) {\n    authority_epoch_advance(r, range, (RcRegistryPosition){0}, 1);"),
    ("    int flags = 2;\n    authority_epoch_advance(r, range, (RcRegistryPosition){0});",
     "    int flags = 2;\n    authority_epoch_advance(r, range, (RcRegistryPosition){0}, 0);"),
    ("authority_epoch_advance(r, range, kind == RC_REGISTRY_SCHEDULE_ADD ? position : (RcRegistryPosition){0});",
     "authority_epoch_advance(r, range, kind == RC_REGISTRY_SCHEDULE_ADD ? position : (RcRegistryPosition){0}, 0);"),
    ("static int future_pending_writer(const Writer *w, RcRegistryPosition position) {", """int rc_registry_range_watch_begin(RcRegistry *r, RcRegistryPosition read, RcRegistryRangeWatch *watch) {
    if (!r || !watch || watch->registry || !rc_registry_position_valid(read) || (read.ordinal & 1)) return 0;
    lock_registry(r);
    const uint64_t authority = rc_registry_authority_epoch(r);
    const int open = authority && !r->stats.fail_closed && read_position_open(r, read) && r->read_cohorts < UINT32_MAX;
    if (open) {
        *watch = (RcRegistryRangeWatch){r, read, authority};
        r->read_cohorts++;
    }
    unlock_registry(r);
    return open;
}

void rc_registry_range_watch_cancel(RcRegistryRangeWatch *watch) {
    if (!watch || !watch->registry) return;
    RcRegistry *r = watch->registry;
    lock_registry(r);
    --r->read_cohorts;
    unlock_registry(r);
    *watch = (RcRegistryRangeWatch){0};
}

uint64_t rc_registry_range_watch_finish(RcRegistryRangeWatch *watch, RcSourceRange *ranges,
                                        uint32_t capacity, uint32_t *count) {
    if (count) *count = 0;
    if (!watch || !watch->registry || !ranges || !capacity || !count) {
        rc_registry_range_watch_cancel(watch);
        return 0;
    }
    RcRegistry *r = watch->registry;
    lock_registry(r);
    --r->read_cohorts;
    const uint64_t now = rc_registry_authority_epoch(r);
    const uint64_t slots = sizeof r->cohort_changes / sizeof r->cohort_changes[0];
    uint64_t ordered = rc_registry_ordered_epoch(r);
    if (!now || now < watch->authority || now - watch->authority > slots ||
        r->stats.fail_closed || !read_position_open(r, watch->read)) ordered = 0;
    for (uint64_t at = watch->authority; ordered && at < now; ++at) {
        const uint32_t slot = (uint32_t)((at + 1) % slots);
        if (!r->cohort_changes[slot].hard) continue;
        const RcSourceRange range = r->cohort_changes[slot].range;
        if (!rc_range_valid(range) || *count == capacity) { ordered = 0; break; }
        ranges[(*count)++] = range;
    }
    unlock_registry(r);
    *watch = (RcRegistryRangeWatch){0};
    if (!ordered) *count = 0;
    return ordered;
}

static int future_pending_writer(const Writer *w, RcRegistryPosition position) {"""),
])
edit("texture_table_draw.inc",[
    ("static NamedTableBase *named_table_base_capture_impl(const VkTextureTableCut *prefix, int proof_mode) {", """static int named_table_prefix_range_affected(RcSourceRange dependency, const RcSourceRange *ranges,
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

static NamedTableBase *named_table_base_capture_impl(const VkTextureTableCut *prefix, int proof_mode) {"""),
    ("        const NamedTableProofEpoch proof_epoch = proof_mode ? named_table_proof_epoch() : (NamedTableProofEpoch){0};",
     """        RcRegistryRangeWatch watch = {0};
        static int sparse_mode;
        if (!sparse_mode) sparse_mode = rt_knob("TEXTURE_TABLE_PARTIAL_PREFIX", "1") == 1 ? 2 : 1;
        if (proof_mode == 2 && sparse_mode == 2) rc_registry_range_watch_begin(rc_registry_runtime(), at, &watch);
        const NamedTableProofEpoch proof_epoch = proof_mode ? named_table_proof_epoch() : (NamedTableProofEpoch){0};"""),
    ("            if (proof_mode && !named_table_proof_epoch_current(proof_epoch, at)) {",
     """            int stable = !proof_mode || named_table_proof_epoch_current(proof_epoch, at);
            if (!stable && watch.registry)
                stable = named_table_recheck_prefix_rows(base, prefix, at, proof_epoch, &watch);
            rc_registry_range_watch_cancel(&watch);
            if (!stable) {"""),
])
extra=("capture_range_unavailable","capture_range_recheck_failed","capture_range_accepted","capture_range_rechecked_rows")
edit("route_cadence.h",[
    ("    CAD_SCENE_WIDTH, CAD_SCENE_HEIGHT, CAD_COUNTERS",
     "".join(f"    CAD_{k.upper()},\n" for k in extra)+"    CAD_SCENE_WIDTH, CAD_SCENE_HEIGHT, CAD_COUNTERS"),
])
edit("route_cadence.inc",[
    ("sizeof(RouteCadenceApp) == 672","sizeof(RouteCadenceApp) == 704"),
    ('{"NX2CAD6", route_cadence_apps,','{"NX2CAD7", route_cadence_apps,'),
])
(OUT/"offline/schema-extra.json").write_text(json.dumps(extra,indent=2)+"\n",encoding="utf-8")
(OUT/"offline/source-closure.json").write_text(json.dumps({
    "parent":SHA,"sources":{p.name:digest(p) for p in sorted(LANE.iterdir())}
},indent=2)+"\n",encoding="utf-8")
