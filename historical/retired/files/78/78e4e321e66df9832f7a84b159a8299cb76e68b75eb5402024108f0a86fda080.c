
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#define RC_REGISTRY_SINGLE_THREADED 1
#define rc_registry_runtime registry_offline_null
#include "resource_core_registry.c"
#undef rc_registry_runtime

static RcRegistry *registry;
static uint64_t mapping = 1, protection = 1, bytes_stamp = 1, affected_offset;
static uint64_t mem_mapping_serial(void) {return mapping;}
static uint64_t mem_protection_serial(void) {return protection;}
static uint64_t vk_mem_dependency_serial(void) {return bytes_stamp;}
static int mem_mapping_range_unchanged(uint64_t lo,uint64_t size,uint64_t old) {
    return mapping==old || (affected_offset<lo || affected_offset>=lo+size);
}
static int mem_protection_range_unchanged(uint64_t lo,uint64_t size,uint64_t old) {
    return protection==old || (affected_offset<lo || affected_offset>=lo+size);
}
static int vk_mem_dependency_range_unchanged(uint64_t lo,uint64_t size,uint64_t old) {
    return bytes_stamp==old || (affected_offset<lo || affected_offset>=lo+size);
}
static RcRegistry *rc_registry_runtime(void) {return registry;}
static int rt_knob(const char *k,const char *d) {(void)k;(void)d;return 1;}
typedef struct {int refs, valid, mutate_later;} VkTextureTableViewHold;
typedef struct {uint64_t image; VkTextureTableViewHold *hold;} TextureTableView;
typedef struct {TextureTableView selected; uint32_t kind;} NamedTableBaseView;
typedef struct {
    uint32_t id, first_view, view_count; uint64_t registration;
    RcSourceRange authored, resolved; int reusable;
} NamedTableBaseCell;
typedef struct {NamedTableBaseCell *cells; uint32_t ncells; NamedTableBaseView *views;} NamedTableBase;
typedef struct {unsigned check;} VkTextureTableCut;
static unsigned resolution_checks, dirty_mask;
static int cut_open=1;
static int named_table_prefix_forward(RcRegistryPosition at) {return cut_open && at.ordinal==2 && at.scene==1;}
static void named_table_dirty(uint32_t id,void *unused) {(void)unused; dirty_mask |= 1u<<id;}
static void vk_texture_table_view_hold_release_locked(VkTextureTableViewHold *owner) {
    assert(owner && owner->refs);
    --owner->refs;
}
static int vk_texture_table_prefix_view_locked(const VkTextureTableCut *cut,uint32_t cell,uint64_t registration,
                                              uint64_t image,VkTextureTableViewHold *owner){
    assert(cut->check==123 && owner && owner->refs && registration==cell+9 && image==registration);
    ++resolution_checks;
    if(owner->mutate_later) ++bytes_stamp;
    return owner->valid;
}
enum {CAD_PROOF_RACE_MAPPING,CAD_PROOF_RACE_PROTECTION,CAD_PROOF_RACE_BYTES,
      CAD_PROOF_RACE_ORDERED,CAD_PROOF_RACE_CLOSED,CAD_PROOF_LEGACY_ONLY_ACCEPTED,
      CAD_CAPTURE_RANGE_UNAVAILABLE,CAD_CAPTURE_RANGE_RECHECK_FAILED,CAD_CAPTURE_RANGE_ACCEPTED,
      CAD_CAPTURE_RANGE_RECHECKED_ROWS,COUNTERS};
static int route_cadence_on=1;
static unsigned metrics[COUNTERS];
static void route_cadence_add(unsigned k,uint64_t v){metrics[k]+=(unsigned)v;}
#define OK(x) assert((x)==RC_REGISTRY_OK)
static RcRegistryPosition read_at(void){return (RcRegistryPosition){1,2};}
static RcSourceRange b(uint64_t off){return (RcSourceRange){1,off,16};}
static void start(void){
    rc_registry_destroy(registry);
    registry=rc_registry_create((RcRegistryConfig){128,16,8});
    assert(registry);
    dirty_mask=resolution_checks=0; affected_offset=0;
    mapping=protection=bytes_stamp=1; cut_open=1;
    memset(metrics,0,sizeof metrics);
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


static void preserve_disjoint_rows_and_recheck_known_writes(void) {
    start();
    RcRegistryHandle a, z;
    OK(rc_registry_source(registry,1,b(64),&a));
    OK(rc_registry_source(registry,2,b(256),&z));
    RcRegistryWrite previous;
    OK(rc_registry_write_begin_at(registry,b(256),RC_REGISTRY_BUFFER,(RcRegistryPosition){1,1},&previous));
    OK(rc_registry_declare_through(registry,read_at()));
    OK(rc_registry_handoff_through(registry,(RcRegistryPosition){1,1}));
    OK(rc_registry_write_submit(registry,previous,1));

    NamedTableBaseCell cells[]={
        {.id=1,.first_view=0,.view_count=1,.registration=10,.authored=b(64),.resolved=b(64),.reusable=1},
        {.id=2,.first_view=1,.view_count=2,.registration=11,.authored=b(256),.resolved=b(256),.reusable=1},
        {.id=3,.first_view=3,.view_count=0,.registration=12,.authored=b(550),.resolved=b(550),.reusable=1}
    };
    VkTextureTableViewHold owners[]={{1,1,0},{1,0,0},{1,1,0}};
    NamedTableBaseView views[]={{{10,&owners[0]},0},{{11,&owners[1]},2},{{11,&owners[2]},3}};
    NamedTableBase base={cells,3,views};
    VkTextureTableCut cut={123};
    RcRegistryRangeWatch watch={0};
    assert(rc_registry_range_watch_begin(registry,read_at(),&watch));
    assert(!rc_registry_range_watch_begin(registry,read_at(),&watch));
    const NamedTableProofEpoch before=named_table_proof_epoch();
    RcRegistryWrite later;
    OK(rc_registry_write_begin_at(registry,b(64),RC_REGISTRY_IMAGE,(RcRegistryPosition){1,3},&later));
    OK(rc_registry_write_cancel(registry,later));   // both soft; A remains retained
    RcSourceRange actual = b(256);
    OK(rc_registry_write_complete_effects(registry,previous,&actual,1,NULL,0));
    affected_offset=550; ++mapping;
    assert(named_table_recheck_prefix_rows(&base,&cut,read_at(),before,&watch));
    assert(!watch.registry && !registry->read_cohorts);
    assert(dirty_mask==((1u<<2)|(1u<<3))&&resolution_checks==2);
    assert(cells[0].reusable&&cells[0].view_count==1&&owners[0].refs==1);
    assert(!cells[1].reusable&&cells[1].view_count==1&&views[1].selected.hold==&owners[2]&&!views[2].selected.hold);
    assert(!owners[1].refs&&owners[2].refs==1&&!cells[2].reusable);
    assert(metrics[CAD_CAPTURE_RANGE_RECHECKED_ROWS]==2);
}
static void keep_dormant_owner_safe_on_late_second_change(void){
    start();
    OK(rc_registry_declare_through(registry,read_at()));
    VkTextureTableViewHold actual={1,1,1};
    NamedTableBaseCell cell={.id=1,.view_count=1,.registration=10,.authored=b(64),.resolved=b(64),.reusable=1};
    NamedTableBaseView view={{10,&actual},2};
    NamedTableBase base={&cell,1,&view};
    VkTextureTableCut cut={123};
    RcRegistryRangeWatch watch={0};
    assert(rc_registry_range_watch_begin(registry,read_at(),&watch));
    const NamedTableProofEpoch before=named_table_proof_epoch();
    affected_offset=64; ++mapping;
    assert(!named_table_recheck_prefix_rows(&base,&cut,read_at(),before,&watch));
    assert(metrics[CAD_CAPTURE_RANGE_RECHECK_FAILED]==1 && !watch.registry);
    assert(actual.refs==1);
}
static void refuse_unknown_lost_handed_and_poisoned(void){
    for(unsigned mode=0;mode<5;mode++){
        start();
        OK(rc_registry_declare_through(registry,read_at()));
        RcRegistryRangeWatch watch={0};
        assert(rc_registry_range_watch_begin(registry,read_at(),&watch));
        const NamedTableProofEpoch before=named_table_proof_epoch();
        if(mode==0) authority_changed(registry,(RcSourceRange){0});
        if(mode==1) for(unsigned i=0;i<257;i++) authority_changed(registry,b(64+32*i));
        if(mode==2) OK(rc_registry_handoff_through(registry,read_at()));
        if(mode==3) rc_registry_fail_closed(registry);
        if(mode==4) for(unsigned i=0;i<129;i++) authority_changed(registry,b(64+32*i));
        NamedTableBase empty={0};
        VkTextureTableCut cut={123};
        assert(!named_table_recheck_prefix_rows(&empty,&cut,read_at(),before,&watch));
        assert(!watch.registry && !registry->read_cohorts && metrics[CAD_CAPTURE_RANGE_UNAVAILABLE]==1);
    }
}
int main(void){
    preserve_disjoint_rows_and_recheck_known_writes();
    keep_dormant_owner_safe_on_late_second_change();
    refuse_unknown_lost_handed_and_poisoned();
    rc_registry_destroy(registry);
    puts("Actual prefix recheck passed affected/disjoint rows, late race, unknown authority, wrap, limit and closed cut.");
    return 0;
}
