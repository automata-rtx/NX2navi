#include <assert.h>
#include <stdio.h>
#define RC_REGISTRY_SINGLE_THREADED
#include "../runtime/resource_core_registry.c"

#define OK(x) assert((x) == RC_REGISTRY_OK)
#define IS(x, expected) assert((x) == (expected))

static RcRegistryResult read_capture(RcRegistry *r, RcRegistryGpuCapture capture, RcSourceRange range,
                                    uint64_t scene, uint64_t ordinal) {
    return rc_registry_gpu_capture_read_at(r, capture, &range, 1, (RcRegistryPosition){scene, ordinal});
}

static void hand(RcRegistry *r, RcRegistryWrite write, uint64_t scene, uint64_t ordinal) {
    OK(rc_registry_handoff_through(r, (RcRegistryPosition){scene, ordinal}));
    OK(rc_registry_write_submit(r, write, scene));
}

static void ordered_and_exact(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){8, 8, 3});
    assert(r);
    const RcSourceRange coverage[] = {{3,100,32}, {4,200,16}};
    const RcSourceRange write = {3,106,4}, neighbor = {3,120,4}, other = {4,204,4};
    RcRegistryGpuCapture older = {0}, later = {0}, spare = {0}, refused = {0};
    RcRegistryWrite first, canceled;
    OK(rc_registry_write_begin_at(r, write, RC_REGISTRY_BUFFER, (RcRegistryPosition){10,3}, &first));
    OK(rc_registry_write_begin_at(r, neighbor, RC_REGISTRY_BUFFER, (RcRegistryPosition){10,5}, &canceled));
    OK(rc_registry_gpu_capture_begin(r, coverage, 2, &older));
    OK(rc_registry_declare_through(r, (RcRegistryPosition){10,6}));
    IS(read_capture(r, older, write, 10, 4), RC_REGISTRY_BLOCKED);
    OK(read_capture(r, older, neighbor, 10, 4)); // Its output is later than the selected read.
    OK(read_capture(r, older, neighbor, 10, 5)); // The query includes only strictly earlier producers.
    OK(rc_registry_write_cancel(r, canceled));
    hand(r, first, 10, 3);
    IS(read_capture(r, older, write, 10, 4), RC_REGISTRY_BLOCKED);
    OK(rc_registry_write_complete(r, first, 1));
    OK(rc_registry_read_range_at(r, write, (RcRegistryPosition){10,4})); // Current bytes are readable.
    IS(read_capture(r, older, write, 10, 4), RC_REGISTRY_STALE); // Earlier copied bytes are superseded.
    OK(read_capture(r, older, neighbor, 10, 4));
    OK(rc_registry_gpu_capture_begin(r, coverage, 2, &later));
    OK(read_capture(r, later, write, 10, 4));
    OK(rc_registry_cpu_changed(r, write));
    OK(read_capture(r, later, write, 10, 4)); // Later intentional CPU writes do not rewrite copied contents.
    IS(read_capture(r, later, (RcSourceRange){10,106,4}, 10, 4), RC_REGISTRY_INVALID); // A replacement backing.
    OK(rc_registry_gpu_capture_begin(r, coverage, 2, &spare));
    IS(rc_registry_gpu_capture_begin(r, coverage, 2, &refused), RC_REGISTRY_CAPACITY);
    assert(!refused.id && !refused.index);
    RcRegistryGpuCapture obsolete = later;
    OK(rc_registry_gpu_capture_end(r, &later));
    assert(!later.id && !later.index);
    OK(rc_registry_gpu_capture_begin(r, coverage, 2, &later));
    IS(read_capture(r, obsolete, write, 10, 4), RC_REGISTRY_STALE);
    OK(rc_registry_gpu_capture_end(r, &spare));
    OK(rc_registry_gpu_capture_end(r, &older));
    OK(rc_registry_gpu_capture_end(r, &later));

    // An earlier execution can settle before the copy while guest visibility still waits for readback.
    OK(rc_registry_write_begin_at(r, coverage[1], RC_REGISTRY_BUFFER, (RcRegistryPosition){11,3}, &first));
    OK(rc_registry_declare_through(r, (RcRegistryPosition){11,6}));
    hand(r, first, 11, 3);
    OK(rc_registry_write_complete(r, first, 0));
    OK(rc_registry_gpu_capture_begin(r, coverage, 2, &older));
    IS(read_capture(r, older, other, 11, 4), RC_REGISTRY_BLOCKED);
    OK(rc_registry_reconcile_cpu(r, other));
    IS(read_capture(r, older, other, 11, 4), RC_REGISTRY_STALE);
    IS(read_capture(r, older, (RcSourceRange){4,208,4}, 11, 4), RC_REGISTRY_BLOCKED);
    OK(rc_registry_gpu_capture_begin(r, coverage, 2, &later));
    OK(read_capture(r, later, other, 11, 4));
    OK(rc_registry_gpu_capture_end(r, &older));
    OK(rc_registry_gpu_capture_end(r, &later));

    // Precise actual coverage survives guard retirement. Unwritten bytes do not inherit the declaration.
    OK(rc_registry_write_guard_begin_reason_at(r, RC_REGISTRY_BUFFER, (RcRegistryPosition){12,3},
                                               RC_REGISTRY_GUARD_GPA_PROJECTION, &first));
    OK(rc_registry_declare_through(r, (RcRegistryPosition){12,6}));
    OK(rc_registry_gpu_capture_begin(r, coverage, 2, &older));
    IS(read_capture(r, older, neighbor, 12, 4), RC_REGISTRY_BLOCKED);
    hand(r, first, 12, 3);
    OK(rc_registry_write_guard_accumulate(r, first));
    IS(read_capture(r, older, neighbor, 12, 4), RC_REGISTRY_BLOCKED);
    RcRegistryWriteCompletion actual = {rc_registry_unresolved_guard(r), &write, NULL, 1, 0};
    OK(rc_registry_write_complete_extents(r, &actual, 1));
    IS(read_capture(r, older, write, 12, 4), RC_REGISTRY_STALE);
    OK(read_capture(r, older, neighbor, 12, 4));
    OK(rc_registry_gpu_capture_end(r, &older));
    rc_registry_destroy(r);
}

static void readback_and_overflow(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){2, 6, 2});
    assert(r);
    const RcSourceRange a = {3,100,16}, b = {4,200,16};
    RcRegistryGpuCapture untouched = {0}, affected = {0};
    OK(rc_registry_gpu_capture_begin(r, &a, 1, &untouched));
    OK(rc_registry_gpu_capture_begin(r, &b, 1, &affected));
    for (uint64_t scene = 1; scene <= 5; scene++) {
        RcRegistryWrite write;
        OK(rc_registry_write_begin_at(r, b, RC_REGISTRY_BUFFER, (RcRegistryPosition){scene,3}, &write));
        OK(rc_registry_declare_through(r, (RcRegistryPosition){scene,4}));
        hand(r, write, scene, 3);
        OK(rc_registry_write_complete(r, write, 1));
    }
    OK(read_capture(r, untouched, a, 5, 4)); // Unrelated cutoff unaffected by ring turnover.
    IS(read_capture(r, affected, b, 5, 4), RC_REGISTRY_CAPACITY);
    OK(rc_registry_gpu_capture_end(r, &affected));
    OK(rc_registry_gpu_capture_begin(r, &b, 1, &affected));
    OK(read_capture(r, affected, b, 5, 4)); // A new ordered observation can use the now-visible bytes.

    RcRegistryImageWriteExtent image = {.interval = {1000,77,a}};
    OK(rc_registry_image_hold_begin_extents(r, 51, &image.interval, 1, &image.hold));
    IS(read_capture(r, untouched, a, 5, 4), RC_REGISTRY_BLOCKED);
    const RcSourceRange visible = {RC_GUEST_COMPATIBILITY_BACKING,1002,4};
    OK(rc_registry_image_hold_readback(r, 51, &image, 1, &visible, 1));
    IS(read_capture(r, untouched, (RcSourceRange){3,102,4}, 5, 4), RC_REGISTRY_STALE);
    IS(read_capture(r, untouched, (RcSourceRange){3,107,4}, 5, 4), RC_REGISTRY_BLOCKED);
    OK(rc_registry_gpu_capture_end(r, &untouched));
    OK(rc_registry_gpu_capture_end(r, &affected));
    assert(!r->active_gpu_captures && !r->gpu_visible_sequence);
    rc_registry_destroy(r);
}

int main(void) {
    ordered_and_exact();
    readback_and_overflow();
    puts("GPU capture cutoff: ordered native writers, visibility after completion, exact alias ranges and bounded retirement passed");
    return 0;
}
