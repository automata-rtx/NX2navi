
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
