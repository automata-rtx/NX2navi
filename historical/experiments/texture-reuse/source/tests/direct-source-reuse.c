#include <assert.h>
#include <stdio.h>
#define RC_REGISTRY_SINGLE_THREADED 1
#include "resource_core_registry.c"

#define OK(call) assert((call) == RC_REGISTRY_OK)
#define MISS(call) assert((call) != RC_REGISTRY_OK && !lease.id && !fresh.handle.id)

static RcRegistryPosition at(uint64_t ordinal) {
    return (RcRegistryPosition){1, ordinal};
}

static void unchanged_repeated_reads(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){128, 16, 4});
    assert(r);
    const RcSourceRange range = {1, 100, 16}, unrelated = {1, 10000, 16};
    const RcPreparedInput input = {1, 2, 3, 4, RC_PROVIDER_CAPTURE};
    RcRegistryWrite pending;
    RcRegistrySource entry = {0};
    RcRegistryReadObservation prior;
    RcRegistryReadVersion original;
    OK(rc_registry_source_acquire(r, 41, range, &entry));
    OK(rc_registry_write_begin_at(r, unrelated, RC_REGISTRY_BUFFER, at(3001), &pending));
    OK(rc_registry_declare_through(r, at(4)));
    OK(rc_registry_observe_at(r, entry.handle, 1, at(2), &prior));
    OK(rc_registry_read_commit(r, &prior, &input, &original));

    const uint64_t visits = rc_registry_stats(r).overlap_visits;
    for (uint64_t ordinal = 4; ordinal <= 2000; ordinal += 2) {
        OK(rc_registry_declare_through(r, at(ordinal)));
        RcRegistrySource lease = {0};
        RcRegistryReadObservation fresh;
        RcRegistryReadVersion repeated;
        OK(rc_registry_source_read_reuse(r, 41, range, &entry, &prior, 1, at(ordinal), &lease, &fresh));
        assert(lease.id != entry.id && lease.handle.id == entry.handle.id);
        assert(fresh.position.ordinal == ordinal && fresh.content_revision == prior.content_revision);
        OK(rc_registry_read_commit(r, &fresh, &input, &repeated));
        assert(repeated.id == original.id && repeated.origin.position.ordinal == 2);
        OK(rc_registry_source_release(r, &lease));
        prior = fresh;
    }
    RcRegistryStats stats = rc_registry_stats(r);
    assert(stats.overlap_visits == visits && stats.read_renew_fast == 998 && stats.read_renew_queries == 0);
    assert(stats.source_leases == 1 && stats.read_versions == 1);
    OK(rc_registry_source_release(r, &entry));
    OK(rc_registry_write_cancel(r, pending));
    rc_registry_destroy(r);
}

static void changed_authority_falls_back(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){128, 16, 4});
    assert(r);
    const RcSourceRange range = {1, 100, 16}, shifted = {1, 101, 16};
    const RcPreparedInput input = {1, 2, 3, 4, RC_PROVIDER_CAPTURE};
    const RcPreparedInput changed_input = {5, 6, 3, 7, RC_PROVIDER_CAPTURE};
    RcRegistrySource entry = {0}, lease = {0};
    RcRegistryReadObservation prior, fresh;
    RcRegistryReadVersion original, changed;
    RcRegistryWrite writer;
    OK(rc_registry_source_acquire(r, 41, range, &entry));
    OK(rc_registry_write_begin_at(r, range, RC_REGISTRY_BUFFER, at(5), &writer));
    OK(rc_registry_declare_through(r, at(6)));
    OK(rc_registry_observe_at(r, entry.handle, 1, at(2), &prior));
    OK(rc_registry_read_commit(r, &prior, &input, &original));
    MISS(rc_registry_source_read_reuse(r, 42, range, &entry, &prior, 1, at(4), &lease, &fresh));
    MISS(rc_registry_source_read_reuse(r, 41, shifted, &entry, &prior, 1, at(4), &lease, &fresh));
    MISS(rc_registry_source_read_reuse(r, 41, range, &entry, &prior, 2, at(4), &lease, &fresh));
    MISS(rc_registry_source_read_reuse(r, 41, range, &entry, &prior, 1, at(1), &lease, &fresh));
    MISS(rc_registry_source_read_reuse(r, 41, range, &entry, &prior, 1, at(6), &lease, &fresh));

    // When the producer is cancelled, ordinary acquisition can again observe and prepare the source.
    OK(rc_registry_write_cancel(r, writer));
    OK(rc_registry_source_acquire(r, 41, range, &lease));
    OK(rc_registry_observe_at(r, lease.handle, 1, at(6), &prior));
    OK(rc_registry_source_release(r, &lease));
    OK(rc_registry_cpu_changed(r, (RcSourceRange){1, 104, 1}));
    MISS(rc_registry_source_read_reuse(r, 41, range, &entry, &prior, 1, at(6), &lease, &fresh));
    OK(rc_registry_observe_at(r, entry.handle, 1, at(6), &prior));
    OK(rc_registry_read_commit(r, &prior, &changed_input, &changed));
    assert(changed.id != original.id && !rc_input_equal(&changed.input, &original.input));

    // A retry owns its lease independently of entry retirement. A stale entry cannot grant a new read.
    OK(rc_registry_source_read_reuse(r, 41, range, &entry, &prior, 1, at(6), &lease, &fresh));
    RcRegistrySource stale = entry;
    OK(rc_registry_source_release(r, &entry));
    assert(rc_registry_read_observation_current(r, &fresh));
    OK(rc_registry_source_release(r, &lease));
    MISS(rc_registry_source_read_reuse(r, 41, range, &stale, &prior, 1, at(6), &lease, &fresh));
    OK(rc_registry_source_acquire(r, 42, range, &entry));
    OK(rc_registry_observe_at(r, entry.handle, 1, at(6), &fresh));
    assert(fresh.handle.id != prior.handle.id);
    OK(rc_registry_source_release(r, &entry));
    rc_registry_destroy(r);
}

int main(void) {
    unchanged_repeated_reads();
    changed_authority_falls_back();
    puts("Direct source reuse checks passed");
    return 0;
}
