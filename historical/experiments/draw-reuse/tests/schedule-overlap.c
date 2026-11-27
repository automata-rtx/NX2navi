#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include "resource_core_registry.h"

#define OK(result) assert((result) == RC_REGISTRY_OK)

static RcRegistryPosition at(uint64_t ordinal) { return (RcRegistryPosition){1, ordinal}; }
static RcSourceRange bytes(uint64_t address, uint64_t size) { return (RcSourceRange){2, address, size}; }

static uint64_t digest = UINT64_C(14695981039346656037);
static void remember(uint64_t value) { digest = (digest ^ value) * UINT64_C(1099511628211); }

static void checked_events(RcRegistry *registry, uint64_t *cursor, uint32_t expected) {
    RcRegistryScheduleChange changes[32];
    int lost = 0;
    const uint32_t count = rc_registry_schedule_changes(registry, cursor, changes, 32, &lost);
    assert(!lost && count == expected);
    for (uint32_t i = 0; i < count; ++i) {
        const RcRegistryScheduleChange *event = &changes[i];
        remember(event->handle.id);
        remember(event->handle.index);
        remember(event->topology_revision);
        remember(event->position.ordinal);
        remember(event->writer.id);
        remember(event->writer.index);
        remember(event->range.backing);
        remember(event->range.offset);
        remember(event->range.size);
        remember(event->kind);
    }
}

int main(void) {
    RcRegistry *registry = rc_registry_create((RcRegistryConfig){1024, 32, 4});
    assert(registry);
    for (unsigned i = 0; i < 250; ++i) {
        RcRegistryHandle filler;
        OK(rc_registry_source(registry, 100 + i, bytes(0x10000 + i * 32, 16), &filler));
    }
    RcRegistrySource early = {0};
    RcRegistryHandle kept, descriptor;
    OK(rc_registry_source_acquire(registry, 1, bytes(0x1000, 16), &early));
    const RcRegistryHandle old = early.handle;
    OK(rc_registry_source(registry, 2, bytes(0x1008, 16), &kept));
    OK(rc_registry_register(registry, 1, 2, bytes(0x100c, 16), 3, &descriptor));
    OK(rc_registry_declare_through(registry, at(2)));
    RcRegistryReadObservation read, validated;
    OK(rc_registry_observe_at(registry, kept, 1, at(2), &read));
    const uint64_t visits_before = rc_registry_stats(registry).overlap_visits;
    uint64_t cursor = rc_registry_schedule_change_position(registry);
    RcRegistryWrite writer;
    OK(rc_registry_write_begin_at(registry, bytes(0x1000, 32), RC_REGISTRY_IMAGE, at(3), &writer));
    checked_events(registry, &cursor, 2);
    OK(rc_registry_image_producer_add(registry, writer, at(3)));
    checked_events(registry, &cursor, 0);

    for (unsigned i = 0; i < 128; ++i) {
        const RcRegistryPosition position = at(5 + 2 * i);
        OK(rc_registry_image_producer_add(registry, writer, position));
        checked_events(registry, &cursor, 2);
        OK(rc_registry_image_producer_add(registry, writer, position));
        checked_events(registry, &cursor, 2);
    }
    const uint64_t steady_visits = rc_registry_stats(registry).overlap_visits - visits_before;
    OK(rc_registry_read_revalidate(registry, &read, 1, at(2), &validated));
    remember(validated.content_revision);

    // The cache was hot before removing and recycling a registration slot.
    OK(rc_registry_source_release(registry, &early));
    rc_registry_collect(registry, 1024);
    RcRegistryHandle recycled;
    OK(rc_registry_source(registry, 3, bytes(0x3000, 16), &recycled));
    assert(recycled.index == old.index && recycled.id != old.id);
    OK(rc_registry_image_producer_add(registry, writer, at(263)));
    checked_events(registry, &cursor, 1);
    RcRegistryHandle added;
    OK(rc_registry_source(registry, 4, bytes(0x1004, 8), &added));
    OK(rc_registry_image_producer_add(registry, writer, at(265)));
    checked_events(registry, &cursor, 2);
    OK(rc_registry_write_cancel(registry, writer));

    // More overlaps than the bounded lookup retains. Both reads of this range must visit every source.
    for (unsigned i = 0; i < 10; ++i) {
        RcRegistryHandle extra;
        OK(rc_registry_source(registry, 500 + i, bytes(0x1000 + i, 8), &extra));
    }
    OK(rc_registry_write_begin_at(registry, bytes(0x1000, 32), RC_REGISTRY_IMAGE, at(267), &writer));
    checked_events(registry, &cursor, 12);
    OK(rc_registry_image_producer_add(registry, writer, at(267)));
    OK(rc_registry_image_producer_add(registry, writer, at(269)));
    checked_events(registry, &cursor, 12);
    OK(rc_registry_image_producer_resolve(registry, writer, at(267), NULL, 1));
    OK(rc_registry_declare_through(registry, at(268)));
    OK(rc_registry_write_cancel(registry, writer));

    const RcRegistryStats stats = rc_registry_stats(registry);
    remember(stats.invalidations);
    remember(stats.image_positions);
    remember(rc_registry_ordered_epoch(registry));
    remember(rc_registry_authority_epoch(registry));
    remember(rc_registry_change_position(registry));
    remember(rc_registry_schedule_change_position(registry));
    printf("schedule %" PRIx64 "\nvisits %" PRIu64 "\n", digest, steady_visits);
    rc_registry_destroy(registry);
}
