#include <assert.h>
#include <stdio.h>

#define RC_REGISTRY_SINGLE_THREADED 1
#include "resource_core_registry.c"

static const RcSourceRange source_range = {RC_GUEST_COMPATIBILITY_BACKING, 0x1000, 0x200};

static RcRegistryPosition at(uint64_t ordinal) {
    return (RcRegistryPosition){1, ordinal};
}

static RcRegistry *make_source(RcRegistryHandle *handle) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 16, 4});
    assert(r);
    assert(rc_registry_source(r, 7, source_range, handle) == RC_REGISTRY_OK);
    return r;
}

static void producer_deadline(void) {
    RcRegistryHandle source;
    RcRegistry *r = make_source(&source);
    RcRegistryWrite future;
    assert(rc_registry_write_begin_at(r, (RcSourceRange){1, 0x11ff, 2}, RC_REGISTRY_BUFFER, at(9), &future) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(r, at(12)) == RC_REGISTRY_OK);
    RcRegistryReadObservation old;
    assert(rc_registry_observe_at(r, source, 1, at(2), &old) == RC_REGISTRY_OK);
    RcRegistryReadSchedule schedule;
    assert(rc_registry_read_schedule(r, &old, 1, at(8), &schedule) == RC_REGISTRY_OK);
    assert(rc_registry_position_compare(schedule.next_read, at(8)) == 0);
    assert(schedule.observation.content_revision == old.content_revision);
    assert(rc_registry_read_schedule(r, &old, 1, at(9), &schedule) == RC_REGISTRY_BLOCKED);
    assert(!schedule.epoch);
    assert(rc_registry_write_cancel(r, future) == RC_REGISTRY_OK);
    assert(rc_registry_read_schedule(r, &old, 1, at(10), &schedule) == RC_REGISTRY_OK);
    assert(!rc_registry_position_valid(schedule.next_read));
    assert(schedule.observation.content_revision == old.content_revision);
    rc_registry_destroy(r);
}

static void changed_bytes_or_owner(void) {
    RcRegistryHandle source;
    RcRegistry *r = make_source(&source);
    assert(rc_registry_declare_through(r, at(12)) == RC_REGISTRY_OK);
    RcRegistryReadObservation old;
    assert(rc_registry_observe_at(r, source, 1, at(2), &old) == RC_REGISTRY_OK);
    RcRegistryReadSchedule schedule;
    assert(rc_registry_cpu_changed(r, (RcSourceRange){1, 0x1200, 1}) == RC_REGISTRY_OK);
    assert(rc_registry_read_schedule(r, &old, 1, at(4), &schedule) == RC_REGISTRY_OK);
    assert(rc_registry_read_schedule(r, &old, 2, at(4), &schedule) == RC_REGISTRY_STALE);
    assert(rc_registry_cpu_changed(r, (RcSourceRange){1, 0x11ff, 1}) == RC_REGISTRY_OK);
    assert(rc_registry_read_schedule(r, &old, 1, at(4), &schedule) == RC_REGISTRY_STALE);
    assert(rc_registry_observe_at(r, source, 1, at(4), &old) == RC_REGISTRY_OK);
    assert(rc_registry_finalize_object(r, 7, source_range) == RC_REGISTRY_OK);
    assert(rc_registry_read_schedule(r, &old, 1, at(6), &schedule) == RC_REGISTRY_STALE);
    RcRegistryHandle replaced;
    assert(rc_registry_source(r, 8, source_range, &replaced) == RC_REGISTRY_OK);
    assert(source.id != replaced.id);
    assert(rc_registry_read_schedule(r, &old, 1, at(6), &schedule) == RC_REGISTRY_STALE);
    rc_registry_destroy(r);
}

static void expanded_alias_producer(void) {
    RcRegistryHandle source;
    RcRegistry *r = make_source(&source);
    RcRegistryWrite alias;
    assert(rc_registry_write_begin_at(r, (RcSourceRange){1, 0x2000, 0x200}, RC_REGISTRY_BUFFER, at(9), &alias) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(r, at(12)) == RC_REGISTRY_OK);
    RcRegistryReadObservation old;
    assert(rc_registry_observe_at(r, source, 1, at(2), &old) == RC_REGISTRY_OK);
    RcRegistryReadSchedule schedule;
    assert(rc_registry_read_schedule(r, &old, 1, at(4), &schedule) == RC_REGISTRY_OK);
    assert(!rc_registry_position_valid(schedule.next_read));
    assert(rc_registry_write_expand(r, alias, source_range) == RC_REGISTRY_OK);
    // Expansion may enter a previously sealed range, so it invalidates the old content proof.
    assert(rc_registry_read_schedule(r, &old, 1, at(4), &schedule) == RC_REGISTRY_STALE);
    assert(rc_registry_observe_at(r, source, 1, at(4), &old) == RC_REGISTRY_OK);
    assert(rc_registry_read_schedule(r, &old, 1, at(4), &schedule) == RC_REGISTRY_OK);
    assert(rc_registry_position_compare(schedule.next_read, at(8)) == 0);
    assert(rc_registry_read_schedule(r, &old, 1, at(9), &schedule) == RC_REGISTRY_BLOCKED);
    rc_registry_destroy(r);
}

static void later_declaration_changes_only_schedule(void) {
    RcRegistryHandle source;
    RcRegistry *r = make_source(&source);
    assert(rc_registry_declare_through(r, at(6)) == RC_REGISTRY_OK);
    RcRegistryReadObservation old, current;
    assert(rc_registry_observe_at(r, source, 1, at(2), &old) == RC_REGISTRY_OK);
    assert(!rc_registry_position_valid(old.next_write));
    RcRegistryWrite future;
    assert(rc_registry_write_begin_at(r, source_range, RC_REGISTRY_BUFFER, at(9), &future) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(r, at(12)) == RC_REGISTRY_OK);
    assert(rc_registry_read_revalidate(r, &old, 1, at(4), &current) == RC_REGISTRY_OK);
    assert(!rc_registry_position_valid(current.next_write));
    RcRegistryReadSchedule schedule;
    assert(rc_registry_read_schedule(r, &old, 1, at(4), &schedule) == RC_REGISTRY_OK);
    assert(rc_registry_position_compare(schedule.next_read, at(8)) == 0);
    assert(schedule.observation.content_revision == old.content_revision);
    rc_registry_destroy(r);
}

int main(void) {
    producer_deadline();
    changed_bytes_or_owner();
    expanded_alias_producer();
    later_declaration_changes_only_schedule();
    puts("Ordinary source schedule passes cutoff, cancellation, CPU writes, scope, replacement, alias expansion, and later declarations.");
    return 0;
}
