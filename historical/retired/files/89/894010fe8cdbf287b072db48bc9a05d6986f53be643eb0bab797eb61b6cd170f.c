#include "resource_core_registry.h"

typedef struct { int fate; RcRegistryGraphicsStamp stamp; } TestPart;
static int test_unhanded(const void *arg) { return ((const TestPart *)arg)->fate == RC_EFFECT_PART_OPEN; }
static int test_handed(const void *arg) { return ((const TestPart *)arg)->fate; }
static RcRegistryGraphicsStamp test_stamp(const void *arg) { return ((const TestPart *)arg)->stamp; }
static void test_drop(void *arg, void *same, int abandoned) { (void)abandoned; assert(arg == same); }

enum { ONE, MULTI_SAME, MIXED, CANCELED, UNTRACKED, PART_MISMATCH, CANCELED_MIXED, NO_NATIVE, SCOPED, COMPANION, SCOPED_UNHANDED, OPAQUE_LINEAR };
static int drops;
static int disjoint(const void *opaque, uint64_t memory, uint64_t off, uint64_t bytes) {
    assert(opaque && bytes);
    return memory != 333 || off >= 72 || off + bytes <= 64;
}
static void release(void *opaque) { assert(opaque); drops++; }
static uint32_t count(const void *opaque) { assert(opaque); return 1; }
static int range(const void *opaque, uint32_t i, RcRegistryPhysicalRange *out) {
    assert(opaque);
    if (i) return 0;
    *out = (RcRegistryPhysicalRange){333, 64, 8, 0};
    return 1;
}

static void original(int mode) {
    const RcRegistryPosition read = {1, 2}, output = {1, 3};
    registry = rc_registry_create((RcRegistryConfig){16, 64, 4});
    assert(registry);
    assert(rc_registry_declare_through(registry, read) == RC_REGISTRY_OK);
    ResourceCommandEffects *effect = resource_effects_create(output);
    RcRegistryWrite id;
    assert(resource_effects_opaque_intervals(effect, &id) == RC_REGISTRY_OK);
    if (mode == COMPANION) {
        const RcSourceRange unrelated = {RC_GUEST_COMPATIBILITY_BACKING, 33, 12};
        resource_effects_add(effect, unrelated, unrelated, RC_REGISTRY_BUFFER);
    }
    assert(rc_registry_declare_through(registry, output) == RC_REGISTRY_OK);
    ResourceCommandEffects *prior = resource_effects_enter(effect);
    const int canceled = mode == CANCELED || mode == CANCELED_MIXED || mode == SCOPED_UNHANDED;
    TestPart part = {canceled ? RC_EFFECT_PART_OPEN : RC_EFFECT_PART_COMPLETED,
                     {5, 18, mode == PART_MISMATCH ? 21 : 20}};
    if (mode != NO_NATIVE) {
        if (mode == UNTRACKED) resource_effects_emitted();
        resource_effects_graphics_emitted((RcRegistryNativeRecording){20, 99}, 5);
        if (mode == MULTI_SAME || mode == MIXED || mode == CANCELED_MIXED)
            resource_effects_graphics_emitted((RcRegistryNativeRecording){mode==MULTI_SAME?20:21,
                                                mode==MULTI_SAME?99:78}, 5);
        resource_effects_origin(effect, 27, 721, mode == COMPANION ? 64 : 16, 57, 1);
        const ResourceNativeEmission mark = resource_effects_native_emission(effect);
        assert(mark.emissions >= 1 && mark.recording.part == 20 && mark.epoch == 5);
        assert(mark.mixed == (mode==MIXED || mode==CANCELED_MIXED));
        assert(mark.untracked == (mode==UNTRACKED));
        resource_effects_retain_part_disposition(&part, test_unhanded, test_handed, test_stamp, &part, test_drop);
        const int linear = mode == SCOPED || mode == COMPANION || mode == SCOPED_UNHANDED || mode == OPAQUE_LINEAR;
        if (!mark.mixed && !mark.untracked) resource_effects_record_opaque_part(mark.recording, linear);
        if (mode == SCOPED || mode == COMPANION || mode == SCOPED_UNHANDED)
            assert(resource_effects_attach_physical((RcRegistryPhysicalWriter){
                .owner=&part,.disjoint=disjoint,.release=release,.count=count,.range=range}) ==
                (mode == COMPANION ? RC_REGISTRY_UNSUPPORTED : RC_REGISTRY_OK));
    }
    resource_effects_leave(prior);
    assert(rc_registry_handoff_through(registry, output) == RC_REGISTRY_OK);
    resource_effects_release(effect);
    if (nq) {
        assert(nq == 1);
        if (canceled) q[0].cancel(q[0].arg, 0);
        else q[0].done(q[0].arg);
        nq = 0;
    }
    const int unresolved = !!rc_registry_unresolved_guard(registry).id;
    assert(unresolved == (mode == MIXED || mode == UNTRACKED || mode == PART_MISMATCH || mode == CANCELED_MIXED ||
                          mode == COMPANION || mode == OPAQUE_LINEAR));
    const RcRegistryOpaqueFrontier settled = rc_registry_opaque_frontier_before(registry, 5, (RcRegistryPosition){2, 3});
    assert(!!settled.revision == (mode == ONE || mode == MULTI_SAME));
    rc_registry_destroy(registry);
}
int main(void) {
    for (int mode=ONE; mode <= OPAQUE_LINEAR; ++mode) original(mode);
    assert(drops == 2);
    puts("12 exact command effect origin controls passed: same-part multi, mixed/untracked, real cancel, footprint attachment and companion refusal.");
    return 0;
}

