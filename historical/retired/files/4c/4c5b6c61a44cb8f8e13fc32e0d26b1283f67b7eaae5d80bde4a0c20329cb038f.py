"""Verify actual registry event history and original-prefix affected-row ownership."""
import subprocess
from pathlib import Path


D=Path(__file__).resolve().parent
B=D.parent/"lane/runtime"
BASE=D.parents[1]/"resource-core-hybrid-player-tail-repair/inputs/runtime"
draw=(B/"texture_table_draw.inc").read_text(encoding="utf-8")
a=draw.index("typedef struct {\n    uint64_t mapping, protection, bytes, ordered, legacy;")
b=draw.index("static NamedTableBase *named_table_base_capture_impl",a)
prefix=draw[a:b]
shim=r"""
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
"""
cases=r"""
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
"""
c=D/"check_partial.c"
c.write_text(shim+prefix+cases,encoding="utf-8")
exe=c.with_suffix(".exe")
clang=Path.home()/"AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe"
subprocess.run([str(clang),"-std=gnu17","-Werror","-O2","-I",str(B),"-I",str(BASE),str(c),"-o",str(exe)],check=True)
subprocess.run([str(exe)],check=True)
