#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "resource_core_registry.h"

typedef struct {
    uint64_t memory, offset, length;
    int complete, drops;
} Footprint;

static int disjoint(const void *owner, uint64_t memory, uint64_t offset, uint64_t length) {
    const Footprint *proof = owner;
    if (!proof->complete) return -1;
    return proof->memory != memory || proof->offset >= offset + length ||
        offset >= proof->offset + proof->length;
}

static void release(void *owner) { ((Footprint *)owner)->drops++; }
static uint32_t count(const void *owner) { return ((const Footprint *)owner)->complete ? 1 : 0; }
static int range(const void *owner, uint32_t index, RcRegistryPhysicalRange *out) {
    const Footprint *proof = owner;
    if (!proof->complete || index) return 0;
    *out=(RcRegistryPhysicalRange){proof->memory,proof->offset,proof->length,0};
    return 1;
}

static void declare(RcRegistry *r, RcRegistryPosition at) {
    assert(rc_registry_declare_through(r, at) == RC_REGISTRY_OK);
}

static RcRegistryWrite scoped(RcRegistry *r, RcRegistryPosition at, uint64_t part, Footprint *proof, int stamped) {
    RcRegistryWrite writer;
    declare(r, (RcRegistryPosition){at.scene,at.ordinal-1});
    assert(rc_registry_write_guard_begin_reason_at(r, RC_REGISTRY_UNKNOWN, at,
        RC_REGISTRY_GUARD_COMMAND_OPAQUE, &writer) == RC_REGISTRY_OK);
    declare(r, at);
    if (proof) {
        RcRegistryResult status = rc_registry_write_guard_physical(r,writer,at,
            (RcRegistryNativeRecording){stamped ? part : 0,123},
            (RcRegistryPhysicalWriter){proof,disjoint,release,proof->complete ? count : NULL,proof->complete ? range : NULL});
        assert(status == (stamped ? RC_REGISTRY_OK : RC_REGISTRY_INVALID));
    } else if (stamped) assert(rc_registry_record_opaque_native(r, writer, at, (RcRegistryNativeRecording){part,123}));
    return writer;
}

static void complete(RcRegistry *r, RcRegistryWrite writer, RcRegistryPosition at, uint64_t point, uint64_t part) {
    assert(rc_registry_handoff_through(r, at) == RC_REGISTRY_OK);
    assert(rc_registry_write_guard_complete_graphics(r, writer, at, (RcRegistryGraphicsStamp){6,point,part}) == RC_REGISTRY_OK);
}

static const RcInterval plane = {0x8000010000,9,{8,72,22}};

static RcRegistryImageBinding seeded(RcRegistry *r, RcRegistryPosition at) {
    RcRegistryImageBinding binding = {.image=100};
    assert(rc_registry_image_hold_begin_extents(r,binding.image,&plane,1,&binding.hold)==RC_REGISTRY_OK);
    assert(rc_registry_image_memory(r,binding,(RcRegistryImageMemory){66,72,22,64}));
    declare(r, at);
    assert(rc_registry_placed_image_written(r,binding,plane,at,1));
    assert(rc_registry_native_attachment_write(r,binding,51,at,(RcRegistryNativeRecording){300,51},1));
    return binding;
}

static int select_at(RcRegistry *r, RcRegistryImageBinding binding, RcRegistryPosition at, RcRegistryPosition read,
                     uint64_t epoch, RcRegistryOpaqueFrontier cut) {
    declare(r, read);
    return rc_registry_placed_image_read_frontier(r,binding,plane,at,at,read,1,epoch,cut);
}

static void active_scopes(void) {
    RcRegistryResult raw[6];
    for (int mode=0; mode<6; ++mode) {
        RcRegistry *r = rc_registry_create((RcRegistryConfig){8,256,8});
        assert(r);
        const RcRegistryPosition seed={1,3}, observer={2,3}, read={3,2};
        RcRegistryImageBinding image = seeded(r,seed);
        Footprint proof={mode==0?99:66,mode==1?128:110,4,mode!=3,0};
        RcRegistryWrite writer=scoped(r,observer,701,&proof,mode!=4);
        if (mode==5) assert(rc_registry_write_cancel(r,writer)==RC_REGISTRY_OK && proof.drops==1);
        int ready=select_at(r,image,seed,read,6,(RcRegistryOpaqueFrontier){0});
        assert(ready==(mode==0 || mode==1 || mode==5));
        raw[mode]=rc_registry_read_range_at(r,(RcSourceRange){RC_GUEST_COMPATIBILITY_BACKING,0x900000,64},read);
        rc_registry_destroy(r);
        assert(proof.drops==(mode!=4));
    }
    assert(raw[0]==raw[4] && raw[1]==raw[4] && raw[2]==raw[4] && raw[3]==raw[4]);
}

static void closed_scope(void) {
    const RcRegistryPosition prior={1,3}, seed={2,3}, read={3,2};
    for (int different_memory=0; different_memory<2; ++different_memory) {
        RcRegistry *r=rc_registry_create((RcRegistryConfig){8,256,8});
        Footprint proof={different_memory ? 99 : 66,110,4,1,0};
        RcRegistryWrite writer=scoped(r,prior,701,&proof,1);
        complete(r,writer,prior,77,701);
        RcRegistryImageBinding image=seeded(r,seed);
        const RcRegistryOpaqueFrontier cut=rc_registry_opaque_frontier_before(r,6,seed);
        assert(!cut.epoch && !cut.point && !cut.revision);
        assert(select_at(r,image,seed,read,6,cut)==different_memory);
        rc_registry_destroy(r);
        assert(proof.drops==1);
    }
}

static void recycle_pressure(void) {
    RcRegistry *r=rc_registry_create((RcRegistryConfig){8,256,8});
    Footprint proofs[70];
    for (unsigned i=0; i<70; ++i) {
        proofs[i]=(Footprint){99,i*8,4,1,0};
        const RcRegistryPosition at={i+1,3};
        RcRegistryWrite writer=scoped(r,at,701+i,&proofs[i],1);
        complete(r,writer,at,77+i,701+i);
    }
    for (unsigned i=0; i<6; ++i) assert(proofs[i].drops==1);
    assert(!proofs[6].drops);
    const RcRegistryPosition seed={71,3}, read={72,2};
    RcRegistryImageBinding image=seeded(r,seed);
    assert(select_at(r,image,seed,read,6,rc_registry_opaque_frontier_before(r,6,seed)));
    rc_registry_destroy(r);
    for (unsigned i=0; i<70; ++i) assert(proofs[i].drops==1);
}

static void admission_pressure(void) {
    RcRegistry *r=rc_registry_create((RcRegistryConfig){8,256,8});
    Footprint proof={99,12,4,1,0};
    for (unsigned i=0; i<64; ++i) {
        const RcRegistryPosition at={i+1,3};
        scoped(r,at,701+i,&proof,1);
    }
    const RcRegistryPosition overflow={65,3};
    RcRegistryWrite writer;
    declare(r,(RcRegistryPosition){overflow.scene,2});
    assert(rc_registry_write_guard_begin_reason_at(r,RC_REGISTRY_UNKNOWN,overflow,
        RC_REGISTRY_GUARD_COMMAND_OPAQUE,&writer)==RC_REGISTRY_OK);
    declare(r,overflow);
    Footprint disjoint_proof={99,12,4,1,0};
    assert(rc_registry_write_guard_physical(r,writer,overflow,(RcRegistryNativeRecording){801,123},
        (RcRegistryPhysicalWriter){&disjoint_proof,disjoint,release,count,range})==RC_REGISTRY_CAPACITY);
    assert(rc_registry_handoff_through(r,overflow)==RC_REGISTRY_OK);
    assert(rc_registry_write_guard_complete_graphics(r,writer,overflow,(RcRegistryGraphicsStamp){6,77,801})!=RC_REGISTRY_OK);
    assert(rc_registry_write_guard_accumulate(r,writer)==RC_REGISTRY_OK);
    const RcRegistryPosition seed={66,3}, read={67,2};
    RcRegistryImageBinding image=seeded(r,seed);
    declare(r,read);
    RcRegistryPlacedCopyDecision decision;
    assert(!rc_registry_placed_image_read_checked(r,image,plane,seed,seed,read,1,6,
        rc_registry_opaque_frontier_before(r,6,seed),&decision));
    assert(decision.gate==RC_PLACED_COPY_BLOCKED && decision.blocker && !decision.blocker_scope &&
        !decision.blocker_recording.part && decision.memory.identity==66 && decision.memory.granularity==64);
    rc_registry_destroy(r);
    assert(proof.drops==64 && !disjoint_proof.drops);
}

int main(void) {
    active_scopes();
    closed_scope();
    recycle_pressure();
    admission_pressure();
    puts("10 placed footprint cases passed");
}
