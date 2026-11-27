#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "address_journal_under_test.h"

typedef struct {
    unsigned count, distinct;
    uint8_t seen[256];
    uint64_t order[256];
} Visits;

static void collect(uint64_t address, void *context) {
    Visits *v = context;
    assert(address < sizeof v->seen);
    if (!v->seen[address]) {
        v->seen[address] = 1;
        v->order[v->distinct++] = address;
    }
    ++v->count;
}

static Visits compare_from(uint64_t start) {
    uint64_t cursor = start;
    Visits expected = {0}, actual = {0};
    for (uint64_t p = start + 1; p <= texture_table_source_serial; ++p)
        collect(texture_table_source_history[p % IMAGE_TABLE_SOURCE_HISTORY], &expected);
    assert(vk_texture_table_source_changes_locked(&cursor, collect, &actual));
    assert(cursor == texture_table_source_serial && actual.count <= expected.count);
    assert(actual.distinct == expected.distinct && !memcmp(actual.order, expected.order, sizeof actual.order));
    return actual;
}

static void fail_closed(uint64_t cursor) {
    Visits actual = {0};
    assert(!vk_texture_table_source_changes_locked(&cursor, collect, &actual));
    assert(cursor == texture_table_source_serial && actual.count == 0);
}

int main(void) {
    uint64_t start = texture_table_source_serial;
    texture_table_source_changed_locked(3);
    texture_table_source_changed_locked(1);
    texture_table_source_changed_locked(3);
    texture_table_source_changed_locked(1);
    texture_table_source_changed_locked(0);
    assert(compare_from(start).count == 3);
    assert(compare_from(start + 2).count == 3);
    assert(compare_from(start + 4).count == 1);
    assert(compare_from(start + 5).count == 0);
    assert(compare_from(start).count == 3);
    fail_closed(0);
    fail_closed(texture_table_source_serial + 1);
    start = texture_table_source_serial;
    // Zero and 233 collide in the direct-mapped seen table.
    texture_table_source_changed_locked(0);
    texture_table_source_changed_locked(233);
    texture_table_source_changed_locked(0);
    texture_table_source_changed_locked(233);
    assert(compare_from(start).distinct == 2);

    uint32_t rng = 187;
    for (uint32_t round = 0; round < 2200; ++round) {
        start = texture_table_source_serial;
        for (unsigned i = 0; i < 40; ++i) {
            rng = rng * 1664525u + 1013904223u;
            texture_table_source_changed_locked((rng >> 20) % 41);
        }
        compare_from(start);
        compare_from(start - round % 5);
    }
    compare_from(texture_table_source_serial - IMAGE_TABLE_SOURCE_HISTORY);
    fail_closed(texture_table_source_serial - IMAGE_TABLE_SOURCE_HISTORY - 1);
    texture_table_source_serial = UINT64_MAX;
    texture_table_source_changed_locked(1);
    fail_closed(UINT64_MAX - 1);
    puts("Address journal passed overlapping readers, interleaving, zero address, ring wrap, loss and exhaustion.");
}
