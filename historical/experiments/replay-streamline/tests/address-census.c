#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "texture_table_address_census.h"

static struct { uint64_t frames; } gfx_counters;
static int route_cadence_on;
static void rt_log(const char *format, ...) { (void)format; }
#include "address-census-journal.h"

typedef struct { unsigned count; uint64_t mask; } Visits;

static void collect(uint64_t address, void *opaque) {
    Visits *visits = opaque;
    assert(address < 64);
    ++visits->count;
    visits->mask |= UINT64_C(1) << address;
}

static uint64_t event(uint64_t address, unsigned kind, uint64_t release) {
    texture_table_source_changed_locked(address);
    return table_address_annotate_locked(address, kind, release);
}

static Visits drain(uint64_t *cursor) {
    Visits seen = {0};
    assert(vk_texture_table_source_changes_locked(cursor, collect, &seen));
    assert(*cursor == vk_texture_table_source_serial_locked());
    return seen;
}

int main(void) {
    uint64_t cursor = vk_texture_table_source_serial_locked();
    texture_table_source_changed_locked(0);
    route_cadence_on = 1;
    uint64_t released = event(1, TABLE_ADDRESS_RELEASE, 0);
    event(1, TABLE_ADDRESS_TAKEBACK_SAME, released);
    assert(drain(&cursor).count == 2);
    assert(texture_table_address_census.windows == 0);

    // A same-object pair in one window is an opportunity, but must still be visited.
    released = event(2, TABLE_ADDRESS_RELEASE, 0);
    event(2, TABLE_ADDRESS_TAKEBACK_SAME, released);
    assert(drain(&cursor).mask == (UINT64_C(1) << 2));
    assert(texture_table_address_census.candidate_visits == 1);

    // The release was already seen. The later takeback is a separate observation.
    released = event(3, TABLE_ADDRESS_RELEASE, 0);
    assert(drain(&cursor).count == 1);
    event(3, TABLE_ADDRESS_TAKEBACK_SAME, released);
    assert(drain(&cursor).count == 1);
    assert(texture_table_address_census.candidate_visits == 1);

    // Rebound descriptors, different objects and other address changes preserve the visit.
    released = event(4, TABLE_ADDRESS_RELEASE, 0);
    event(4, TABLE_ADDRESS_TAKEBACK_REPLACED, released);
    texture_table_source_changed_locked(4);
    released = event(5, TABLE_ADDRESS_RELEASE, 0);
    event(5, TABLE_ADDRESS_TAKEBACK_SAME, released - 1);
    released = event(6, TABLE_ADDRESS_RELEASE, 0);
    event(6, TABLE_ADDRESS_TAKEBACK_SAME, released);
    texture_table_source_changed_locked(6);
    released = event(7, TABLE_ADDRESS_RELEASE, 0);
    event(8, TABLE_ADDRESS_TAKEBACK_SAME, released);
    released = event(9, TABLE_ADDRESS_RELEASE, 0);
    texture_table_source_changed_locked(10);
    event(9, TABLE_ADDRESS_TAKEBACK_SAME, released);
    assert(drain(&cursor).count == 7);
    assert(texture_table_address_census.same == 2 && texture_table_address_census.replaced == 1);
    assert(texture_table_address_census.candidate_visits == 1);

    for (unsigned i = 0; i < TABLE_ADDRESS_CENSUS_LIMIT + 1; ++i) texture_table_source_changed_locked(0);
    assert(drain(&cursor).count == 1 && texture_table_address_census.large_windows == 1);
    for (unsigned i = 0; i < IMAGE_TABLE_SOURCE_HISTORY - 1; ++i) texture_table_source_changed_locked(0);
    Visits seen = {0};
    assert(!vk_texture_table_source_changes_locked(&released, collect, &seen) && seen.count == 0);
    cursor = vk_texture_table_source_serial_locked();
    released = event(11, TABLE_ADDRESS_RELEASE, 0);
    event(11, TABLE_ADDRESS_TAKEBACK_SAME, released);
    assert(drain(&cursor).count == 1 && texture_table_address_census.candidate_visits == 2);
    puts("Address census passed exact pairing, window boundaries, survivor events and ring loss.");
}
