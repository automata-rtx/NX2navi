"""Check the real named prefix guard against the accepted runtime registry."""
import subprocess
from pathlib import Path


HERE = Path(__file__).resolve().parent
PARENT = HERE.parents[1]/"resource-core-hybrid-player-retained-heap-fixed/inputs/runtime"
s=(HERE.parent/"lane/runtime/texture_table_draw.inc").read_text(encoding="utf-8")
a=s.index("typedef struct {\n    uint64_t mapping, protection, bytes, ordered, legacy;")
b=s.index("static NamedTableBase *named_table_base_capture_impl",a)
body=s[a:b]
deps=r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#define RC_REGISTRY_SINGLE_THREADED 1
#define rc_registry_runtime rc_registry_offline_default
#include "resource_core_registry.c"
#undef rc_registry_runtime
static RcRegistry *registry;
static uint64_t observed_mapping = 2, observed_protection = 2, observed_bytes = 2;
static uint64_t mem_mapping_serial(void) { return observed_mapping; }
static uint64_t mem_protection_serial(void) { return observed_protection; }
static uint64_t vk_mem_dependency_serial(void) { return observed_bytes; }
static RcRegistry *rc_registry_runtime(void) { return registry; }
static int requested;
static int rt_knob(const char *k,const char *d) { (void)k;(void)d;return requested; }
enum { CAD_PROOF_RACE_MAPPING, CAD_PROOF_RACE_PROTECTION, CAD_PROOF_RACE_BYTES, CAD_PROOF_RACE_ORDERED,
       CAD_PROOF_RACE_CLOSED, CAD_PROOF_LEGACY_ONLY_ACCEPTED, METRICS };
static int route_cadence_on = 1;
static uint64_t counters[METRICS];
static void route_cadence_add(unsigned category,uint64_t value) { counters[category]+=value; }
#define OK(x) assert((x)==RC_REGISTRY_OK)
static RcRegistryPosition at(uint64_t n) {return (RcRegistryPosition){1,n};}
static RcSourceRange bytes(uint64_t offset, uint64_t length) {return (RcSourceRange){1,offset,length};}
static void fresh(void) {
    rc_registry_destroy(registry);
    registry=rc_registry_create((RcRegistryConfig){128,16,8});
    assert(registry);
}
"""
tests=r"""
static void finite_original_cut(void) {
    fresh();
    RcRegistryHandle h;
    OK(rc_registry_source(registry,1,bytes(64,16),&h));
    OK(rc_registry_declare_through(registry,at(2)));
    RcRegistryReadObservation before, latest;
    OK(rc_registry_observe_at(registry,h,1,at(2),&before));
    NamedTableProofEpoch stamp=named_table_proof_epoch();
    RcRegistryWrite future;
    OK(rc_registry_write_begin_at(registry,bytes(64,16),RC_REGISTRY_BUFFER,at(3),&future));
    assert(named_table_proof_epoch().legacy!=stamp.legacy);
    assert(named_table_proof_epoch_current(stamp,at(2))==requested);
    OK(rc_registry_read_revalidate(registry,&before,1,at(2),&latest));
    OK(rc_registry_write_cancel(registry,future));
    assert(named_table_proof_epoch_current(stamp,at(2))==requested);
    assert(!named_table_proof_epoch_current(stamp,at(4)));   // never declared
    OK(rc_registry_handoff_through(registry,at(2)));
    assert(!named_table_proof_epoch_current(named_table_proof_epoch(),at(2)));  // returned sealed prefix
}

static void hard_writes_and_invalidations(void) {
    fresh();
    RcRegistryHandle h;
    OK(rc_registry_source(registry,1,bytes(64,16),&h));
    RcRegistryWrite prior;
    OK(rc_registry_write_begin_at(registry,bytes(64,16),RC_REGISTRY_BUFFER,at(1),&prior));
    OK(rc_registry_declare_through(registry,at(2)));
    OK(rc_registry_handoff_through(registry,at(1)));
    OK(rc_registry_write_submit(registry,prior,1));
    NamedTableProofEpoch observed=named_table_proof_epoch();
    RcSourceRange actual=bytes(64,16);
    OK(rc_registry_write_complete_effects(registry,prior,&actual,1,NULL,0));
    assert(!named_table_proof_epoch_current(observed,at(2)));
    assert(counters[CAD_PROOF_RACE_ORDERED]);
    // Fresh snapshots may represent the completed write; they cannot retroactively re-use the old one.
    assert(named_table_proof_epoch_current(named_table_proof_epoch(),at(2)));
    RcRegistryReadObservation readable;
    OK(rc_registry_observe_at(registry,h,1,at(2),&readable));
    NamedTableProofEpoch earlier=named_table_proof_epoch();
    RcRegistryWrite future;
    OK(rc_registry_write_begin_at(registry,bytes(128,16),RC_REGISTRY_IMAGE,at(5),&future));
    OK(rc_registry_write_expand(registry,future,bytes(64,16)));
    assert(!named_table_proof_epoch_current(earlier,at(2)));
    OK(rc_registry_write_cancel(registry,future));
    NamedTableProofEpoch selected=named_table_proof_epoch();
    OK(rc_registry_finalize_object(registry,1,bytes(64,16)));
    assert(!named_table_proof_epoch_current(selected,at(2)));
    rc_registry_fail_closed(registry);
    assert(!named_table_proof_epoch_current(named_table_proof_epoch(),at(2)));
}

static void metadata_never_becomes_an_order_only_event(void) {
    fresh();
    OK(rc_registry_declare_through(registry,at(2)));
    uint64_t *counters_under_test[]={&observed_mapping,&observed_protection,&observed_bytes};
    for (unsigned i=0;i<3;i++) {
        const NamedTableProofEpoch stale=named_table_proof_epoch();
        ++*counters_under_test[i];  // published before the next watcher starts
        const NamedTableProofEpoch fresh_observation=named_table_proof_epoch();
        assert(!named_table_proof_epoch_current(stale,at(2)));
        assert(named_table_proof_epoch_current(fresh_observation,at(2)));
        ++*counters_under_test[i];  // concurrent while the guarded snapshot is used
        assert(!named_table_proof_epoch_current(fresh_observation,at(2)));
        const NamedTableProofEpoch seal=named_table_proof_epoch();
        assert(named_table_proof_epoch_current(seal,at(2)));
        *counters_under_test[i]=0;  // lost/wrapped tracker state after the seal
        assert(!named_table_proof_epoch_current(seal,at(2)));
        assert(!named_table_proof_epoch_current(named_table_proof_epoch(),at(2)));
        *counters_under_test[i]=5;
        assert(counters[i]>=3);
    }
}

int main(int argc,char **argv) {
    assert(argc==2);
    requested=atoi(argv[1]);
    finite_original_cut();
    hard_writes_and_invalidations();
    metadata_never_becomes_an_order_only_event();
    assert(counters[CAD_PROOF_LEGACY_ONLY_ACCEPTED]==(requested ? 2 : 0));
    rc_registry_destroy(registry);
    printf("Finite prefix guard mode %d passed original read, interference, metadata, and fallback checks.\n",requested);
    return 0;
}
"""
path=HERE/"check_prefix_epoch.c"
path.write_text(deps+body+tests,encoding="utf-8")
clang=Path.home()/"AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe"
exe=path.with_suffix(".exe")
subprocess.run([str(clang),"-std=gnu17","-Werror","-O2","-I",str(PARENT),str(path),"-o",str(exe)],check=True)
for mode in ("0","1"):
    subprocess.run([str(exe),mode],check=True)
