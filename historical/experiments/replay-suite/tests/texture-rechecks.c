#include <assert.h>
#include <stdio.h>
#include "fresh_deps.h"

#define RC_REGISTRY_SINGLE_THREADED 1
#include "resource_core_registry.c"

#define VK_POOL_TEX 32768
#include "texture_table_frontier.h"

typedef uintptr_t VkImage;
typedef struct VkTextureTableViewHold { int token; } VkTextureTableViewHold;
#include "texture_table_direct.h"

static RcRegistryPosition pos(uint64_t scene, uint64_t ordinal) {
    return (RcRegistryPosition){scene, ordinal};
}

static RcSourceRange raw(uint64_t address, uint64_t size) {
    return (RcSourceRange){RC_GUEST_COMPATIBILITY_BACKING, address, size};
}

static void whole_storage_producer(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){32, 16, 4});
    assert(r);
    const RcSourceRange bytes = raw(0x4000, 256);
    const RcSourceRange whole = raw(0, UINT64_MAX);
    RcRegistryHandle source;
    RcRegistryWrite first, second, disjoint, unknown;
    RcRegistryPosition deadline;
    assert(rc_registry_source(r, 1, bytes, &source) == RC_REGISTRY_OK);
    const uint64_t hard = rc_registry_ordered_epoch(r);
    assert(rc_registry_write_begin_at(r, whole, RC_REGISTRY_BUFFER, pos(1, 3), &first) == RC_REGISTRY_OK);
    assert(rc_registry_write_begin_at(r, raw(0x9000, 16), RC_REGISTRY_BUFFER, pos(1, 7), &disjoint) == RC_REGISTRY_OK);
    assert(rc_registry_write_begin_at(r, whole, RC_REGISTRY_BUFFER, pos(1, 11), &second) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(r, pos(1, 20)) == RC_REGISTRY_OK);
    assert(!rc_registry_compatibility_window(r, source, bytes, pos(1, 2), hard, &deadline));
    assert(rc_registry_compatibility_window(r, source, bytes, pos(1, 4), hard, &deadline));
    assert(deadline.scene == 1 && deadline.ordinal == 10);
    assert(!rc_registry_compatibility_window(r, source, bytes, pos(1, 10), hard, &deadline));
    assert(rc_registry_handoff_through(r, pos(1, 3)) == RC_REGISTRY_OK);
    assert(rc_registry_write_submit(r, first, 1) == RC_REGISTRY_OK);
    assert(rc_registry_write_complete(r, first, 0) == RC_REGISTRY_OK);
    assert(!rc_registry_compatibility_window(r, source, bytes, pos(1, 4), hard, &deadline));
    assert(rc_registry_write_begin(r, whole, RC_REGISTRY_UNKNOWN, &unknown) == RC_REGISTRY_OK);
    assert(!rc_registry_compatibility_window(r, source, bytes, pos(1, 4), rc_registry_ordered_epoch(r), &deadline));
    rc_registry_destroy(r);
}

static void repeated_image_producer(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){32, 16, 4});
    assert(r);
    const RcSourceRange bytes = raw(0x4000, 256);
    RcRegistryHandle source;
    RcRegistryWrite image;
    RcRegistryPosition deadline;
    assert(rc_registry_source(r, 1, bytes, &source) == RC_REGISTRY_OK);
    assert(rc_registry_write_begin_at(r, bytes, RC_REGISTRY_IMAGE, pos(1, 3), &image) == RC_REGISTRY_OK);
    assert(rc_registry_image_producer_add(r, image, pos(1, 3)) == RC_REGISTRY_OK);
    assert(rc_registry_image_producer_add(r, image, pos(1, 11)) == RC_REGISTRY_OK);
    assert(rc_registry_image_producer_add(r, image, pos(1, 15)) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(r, pos(1, 20)) == RC_REGISTRY_OK);
    const uint64_t hard = rc_registry_ordered_epoch(r);
    assert(!rc_registry_compatibility_window(r, source, bytes, pos(1, 4), hard, &deadline));
    assert(rc_registry_image_producer_resolve(r, image, pos(1, 3), NULL, 0) == RC_REGISTRY_OK);
    assert(rc_registry_compatibility_window(r, source, bytes, pos(1, 4), hard, &deadline));
    assert(deadline.ordinal == 10);
    assert(!rc_registry_compatibility_window(r, source, bytes, pos(1, 10), hard, &deadline));
    assert(rc_registry_image_producer_resolve(r, image, pos(1, 11), NULL, 1) == RC_REGISTRY_OK);
    assert(rc_registry_compatibility_window(r, source, bytes, pos(1, 4), hard, &deadline));
    assert(deadline.ordinal == 14);
    assert(!rc_registry_compatibility_window(r, source, bytes, pos(1, 16), hard, &deadline));
    assert(rc_registry_handoff_through(r, pos(1, 4)) == RC_REGISTRY_OK);
    assert(!rc_registry_compatibility_window(r, source, bytes, pos(1, 4), hard, &deadline));
    rc_registry_destroy(r);
}

static void authority_settlement(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){32, 16, 4});
    assert(r);
    const RcSourceRange bytes = raw(0x4000, 256);
    RcRegistryHandle source;
    RcRegistryWrite writer, hold;
    RcRegistryPosition deadline;
    RcRegistryChange events[8];
    int overflow;
    assert(rc_registry_source(r, 1, bytes, &source) == RC_REGISTRY_OK);
    assert(rc_registry_write_begin_at(r, bytes, RC_REGISTRY_BUFFER, pos(1, 3), &writer) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(r, pos(1, 8)) == RC_REGISTRY_OK);
    const uint64_t recorded = rc_registry_ordered_epoch(r);
    assert(rc_registry_compatibility_window(r, source, bytes, pos(1, 4), recorded, &deadline));
    uint64_t changes = rc_registry_change_position(r);
    assert(rc_registry_handoff_through(r, pos(1, 3)) == RC_REGISTRY_OK);
    assert(rc_registry_write_submit(r, writer, 1) == RC_REGISTRY_OK);
    assert(rc_registry_write_complete(r, writer, 0) == RC_REGISTRY_OK);
    assert(!rc_registry_compatibility_window(r, source, bytes, pos(1, 4), recorded, &deadline));
    assert(rc_registry_changes(r, &changes, events, 8, &overflow) == 1 && !overflow);
    assert(events[0].handle.id == source.id && rc_range_equal(events[0].range, bytes));
    const uint64_t foreign = rc_registry_ordered_epoch(r);
    assert(rc_registry_compatibility_window(r, source, bytes, pos(1, 4), foreign, &deadline));
    assert(rc_registry_reconcile_cpu(r, bytes) == RC_REGISTRY_OK);
    assert(!rc_registry_compatibility_window(r, source, bytes, pos(1, 4), foreign, &deadline));
    assert(rc_registry_changes(r, &changes, events, 8, &overflow) == 1 && !overflow);
    assert(rc_registry_hold_begin(r, bytes, RC_REGISTRY_IMAGE, &hold) == RC_REGISTRY_OK);
    assert(!rc_registry_compatibility_window(r, source, bytes, pos(1, 4), rc_registry_ordered_epoch(r), &deadline));
    assert(rc_registry_hold_release(r, hold, 1) == RC_REGISTRY_OK);
    assert(rc_registry_changes(r, &changes, events, 8, &overflow) == 2 && !overflow);

    uint64_t schedule = rc_registry_schedule_change_position(r);
    const uint64_t read = rc_registry_ordered_epoch(r);
    assert(rc_registry_compatibility_window(r, source, bytes, pos(1, 4), read, &deadline) && !deadline.scene);
    assert(rc_registry_write_begin_at(r, raw(0, UINT64_MAX), RC_REGISTRY_BUFFER, pos(1, 11), &writer) == RC_REGISTRY_OK);
    assert(rc_registry_ordered_epoch(r) == read);
    RcRegistryScheduleChange added;
    assert(rc_registry_schedule_changes(r, &schedule, &added, 1, &overflow) == 1 && !overflow);
    assert(added.position.ordinal == 11 && rc_range_equal(added.range, bytes));
    assert(rc_registry_compatibility_window(r, source, bytes, pos(1, 4), read, &deadline) && deadline.ordinal == 10);
    rc_registry_destroy(r);
}

static void mark(uint32_t cell, void *opaque) {
    *(uint32_t *)opaque |= 1u << cell;
}

static void replay_reset(void) {
    static TextureTableFrontier frontier;
    texture_table_frontier_set(&frontier, 0, pos(5, 16), pos(5, 18));
    texture_table_frontier_set(&frontier, 1, pos(5, 12), pos(5, 27));
    texture_table_frontier_set(&frontier, 2, pos(5, 24), pos(6, 2));
    uint32_t rows = 0;
    texture_table_frontier_visit(&frontier, pos(5, 24), pos(5, 14), mark, &rows);
    assert(rows == 5);
    rows = 0;
    texture_table_frontier_visit(&frontier, pos(5, 24), pos(5, 16), mark, &rows);
    assert(rows == 4);
    rows = 0;
    texture_table_frontier_visit(&frontier, pos(5, 24), pos(5, 24), mark, &rows);
    assert(rows == 1);
    rows = 0;
    texture_table_frontier_visit(&frontier, pos(5, 24), pos(6, 1), mark, &rows);
    assert(rows == 7);
}

static int selection_changed(uintptr_t owner, void *opaque) {
    return owner == *(const uintptr_t *)opaque;
}

static void address_notice(void) {
    FreshDeps *deps = fresh_deps_create(8, 12);
    assert(deps);
    uint32_t a = fresh_deps_add(deps, 1, 0x4100, 256);
    uint32_t b = fresh_deps_add(deps, 2, 0x4100, 256);
    uint32_t c = fresh_deps_add(deps, 3, 0x4180, 256);
    fresh_deps_clean(deps, a);
    fresh_deps_clean(deps, b);
    fresh_deps_clean(deps, c);
    uintptr_t changed = 2;
    fresh_deps_mark_start_if(deps, 0x4100, selection_changed, &changed);
    assert(!fresh_deps_dirty(deps, a) && fresh_deps_dirty(deps, b) && !fresh_deps_dirty(deps, c));
    fresh_deps_mark_range(deps, 0x4190, 1);
    assert(fresh_deps_dirty(deps, a) && fresh_deps_dirty(deps, b) && fresh_deps_dirty(deps, c));
    fresh_deps_destroy(deps);
}

static void multiple_typed_views(void) {
    static VkImage images[3 * VK_POOL_TEX];
    static VkTextureTableViewHold *holds[3 * VK_POOL_TEX];
    VkTextureTableViewHold old = {1}, replacement = {2};
    const uint32_t id = 52;
    images[id] = images[2 * VK_POOL_TEX + id] = 123;
    holds[id] = holds[2 * VK_POOL_TEX + id] = &old;
    TextureTableDirectViews selected = texture_table_direct_views(id, 7, images, holds);
    assert(selected.image == 123 && selected.hold == &old);
    holds[2 * VK_POOL_TEX + id] = &replacement;
    assert(!texture_table_direct_views(id, 7, images, holds).image);
    holds[2 * VK_POOL_TEX + id] = &old;
    images[2 * VK_POOL_TEX + id] = 456;
    assert(!texture_table_direct_views(id, 7, images, holds).image);
}

static void count_row(uint32_t unused, void *opaque) {
    (void)unused;
    ++*(uint64_t *)opaque;
}

static void unrelated_draws_between_writers(void) {
    static TextureTableFrontier frontier;
    const uint32_t rows = 32512, reads = 36;
    uint64_t operation_deadline = 0, writer_deadline = 0;
    for (uint32_t i = 0; i < rows; ++i)
        texture_table_frontier_set(&frontier, i, pos(1, 2), pos(1, 3));
    for (uint32_t draw = 0; draw < reads; ++draw)
        texture_table_frontier_visit(&frontier, pos(1, 2), pos(1, 4 + draw * 2), count_row, &operation_deadline);
    for (uint32_t i = 0; i < rows; ++i)
        texture_table_frontier_set(&frontier, i, pos(1, 2), pos(1, 74));
    for (uint32_t draw = 0; draw < reads; ++draw)
        texture_table_frontier_visit(&frontier, pos(1, 2), pos(1, 4 + draw * 2), count_row, &writer_deadline);
    assert(operation_deadline == (uint64_t)rows * reads && writer_deadline == rows);
    printf("36-read fixture: %llu operation-deadline checks, %llu producer-deadline checks\n",
        (unsigned long long)operation_deadline, (unsigned long long)writer_deadline);
}

int main(void) {
    whole_storage_producer();
    repeated_image_producer();
    authority_settlement();
    replay_reset();
    address_notice();
    multiple_typed_views();
    unrelated_draws_between_writers();
    puts("texture rechecks passed");
    return 0;
}
