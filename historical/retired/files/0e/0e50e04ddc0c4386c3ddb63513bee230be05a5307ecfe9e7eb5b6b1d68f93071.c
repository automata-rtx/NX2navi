#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#define RC_REGISTRY_SINGLE_THREADED 1
#include "../../runtime/resource_core_registry.c"

#define OK(call) assert((call) == RC_REGISTRY_OK)

static const RcRegistryPosition old_output = {13917, 237};
static const RcRegistryPosition read = {13917, 238};
static const RcRegistryBufferSpan descriptor = {
    {UINT64_C(0x2a349a000), 13, {14, UINT64_C(0x17349a000), 0x1840}}, {1967, 1, 0x4000}
};
static const RcRegistryBufferSpan word = {
    {UINT64_C(0x2a349a020), 13, {14, UINT64_C(0x17349a020), 4}}, {1967, 1, 0x4020}
};

static RcRegistryWrite declare(RcRegistry *registry, RcSourceRange range, RcRegistryPosition output) {
    RcRegistryWrite ticket;
    OK(rc_registry_write_begin_at(registry, range, RC_REGISTRY_BUFFER, output, &ticket));
    return ticket;
}

static void positive_prior_placement(void) {
    RcRegistry *registry = rc_registry_create((RcRegistryConfig){16, 24, 4});
    assert(registry);
    RcRegistryGpuCapture snapshot = {0};
    OK(rc_registry_gpu_capture_begin(registry, &word.interval.range, 1, &snapshot));
    RcRegistryWrite a = declare(registry, descriptor.interval.range, old_output);
    RcRegistryWrite b = declare(registry, word.interval.range, old_output);
    RcRegistryWrite later = declare(registry, word.interval.range, (RcRegistryPosition){13917, 239});
    OK(rc_registry_declare_through(registry, (RcRegistryPosition){13917, 240}));
    assert(rc_registry_buffer_access_check(registry, word, read) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_buffer_access_record(registry, a, descriptor, old_output));
    assert(rc_registry_buffer_access_check(registry, word, read) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_buffer_access_record(registry, b, word, old_output));
    OK(rc_registry_buffer_access_check(registry, word, read));
    RcRegistryBufferSpan wrong = word;
    wrong.native.offset += 4;
    assert(rc_registry_buffer_access_check(registry, wrong, read) == RC_REGISTRY_BLOCKED);
    wrong = word;
    ++wrong.native.incarnation;
    assert(rc_registry_buffer_access_check(registry, wrong, read) == RC_REGISTRY_BLOCKED);
    wrong = word;
    ++wrong.interval.mapping;
    assert(rc_registry_buffer_access_check(registry, wrong, read) == RC_REGISTRY_STALE);
    RcRegistryBufferFragment out[2];
    uint32_t fragments = 99;
    assert(rc_registry_gpu_capture_buffer_fragments(registry, snapshot, &word, 1, read, out, 2, &fragments) ==
        RC_REGISTRY_BLOCKED && !fragments);
    OK(rc_registry_gpu_capture_end(registry, &snapshot));
    OK(rc_registry_write_cancel(registry, later));

    OK(rc_registry_handoff_through(registry, old_output));
    OK(rc_registry_write_submit(registry, a, old_output.scene));
    OK(rc_registry_write_submit(registry, b, old_output.scene));
    OK(rc_registry_buffer_access_check(registry, word, read));
    OK(rc_registry_write_complete_effects(registry, a, &word.interval.range, 1, &word.interval.range, 1));
    OK(rc_registry_write_complete_effects(registry, b, NULL, 0, NULL, 0));
    assert(rc_registry_buffer_access_check(registry, word, read) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_reconcile_cpu(registry, word.interval.range));
    OK(rc_registry_buffer_access_check(registry, word, read));
    OK(rc_registry_handoff_through(registry, read));
    assert(rc_registry_buffer_access_check(registry, word, read) == RC_REGISTRY_STALE);
    rc_registry_destroy(registry);
}

static void unknown_legacy_and_conflict(void) {
    RcRegistry *registry = rc_registry_create((RcRegistryConfig){16, 24, 4});
    assert(registry);
    RcRegistryWrite a = declare(registry, descriptor.interval.range, old_output);
    RcSourceRange guest = {RC_GUEST_COMPATIBILITY_BACKING, word.interval.address, 4};
    RcRegistryWrite legacy = declare(registry, guest, old_output);
    RcRegistryWrite guard;
    OK(rc_registry_write_guard_begin_at(registry, RC_REGISTRY_UNKNOWN, old_output, &guard));
    OK(rc_registry_declare_through(registry, read));
    OK(rc_registry_buffer_access_record(registry, a, descriptor, old_output));
    assert(rc_registry_buffer_access_check(registry, word, read) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_write_cancel(registry, guard));
    assert(rc_registry_buffer_access_check(registry, word, read) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_write_cancel(registry, legacy));
    OK(rc_registry_buffer_access_check(registry, word, read));
    RcRegistryBufferSpan conflicting = descriptor;
    conflicting.native.allocation++;
    assert(rc_registry_buffer_access_record(registry, a, conflicting, old_output) == RC_REGISTRY_BLOCKED);
    assert(rc_registry_buffer_access_check(registry, word, read) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_write_cancel(registry, a));
    OK(rc_registry_buffer_access_check(registry, word, read));
    rc_registry_destroy(registry);
}

int main(void) {
    positive_prior_placement();
    unknown_legacy_and_conflict();
    puts("actual registry retained-word access PASS (two old placements, affine offset, stale mapping, no donor, future, legacy, conflict, submitted and foreign)");
    return 0;
}
