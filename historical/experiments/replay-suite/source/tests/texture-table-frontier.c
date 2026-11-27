#include <assert.h>
#include <stdio.h>

#define RC_REGISTRY_SINGLE_THREADED 1
#include "resource_core_registry.c"

#define VK_POOL_TEX 2048
#include "texture_table_frontier.h"

static TextureTableFrontier frontier;
static unsigned visited[VK_POOL_TEX];

static RcRegistryPosition pos(uint64_t scene, uint64_t ordinal) {
    return (RcRegistryPosition){scene, ordinal};
}

static void mark(uint32_t id, void *unused) {
    (void)unused;
    assert(!visited[id]++);
}

static void query(RcRegistryPosition installed, RcRegistryPosition at) {
    memset(visited, 0, sizeof visited);
    texture_table_frontier_visit(&frontier, installed, at, mark, NULL);
}

static void actual_future_writer(void) {
    RcRegistry *registry = rc_registry_create((RcRegistryConfig){.records = 8, .writers = 8, .scopes = 4});
    assert(registry);
    RcSourceRange range = {1, 1024, 64};
    RcRegistryHandle source;
    RcRegistryWrite writer;
    assert(rc_registry_source(registry, 1, range, &source) == RC_REGISTRY_OK);
    assert(rc_registry_write_begin_at(registry, range, RC_REGISTRY_BUFFER, pos(2, 9), &writer) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(registry, pos(2, 10)) == RC_REGISTRY_OK);
    RcRegistryReadObservation ordinary;
    assert(rc_registry_observe_at(registry, source, 1, pos(1, 4), &ordinary) == RC_REGISTRY_OK);
    RcRegistryReadSchedule schedule;
    assert(rc_registry_read_schedule(registry, &ordinary, 1, pos(1, 4), &schedule) == RC_REGISTRY_OK);
    assert(!rc_registry_position_compare(schedule.next_read, pos(2, 8)));
    texture_table_frontier_set(&frontier, 1, pos(1, 4), schedule.next_read);
    RcRegistryBindingObservation compatibility;
    RcRegistryBindingReceipt receipt;
    RcRegistryBindingSchedule binding_schedule;
    assert(rc_registry_binding_begin(registry, source, 1, pos(1, 4), &compatibility) == RC_REGISTRY_OK);
    assert(rc_registry_binding_commit(registry, &compatibility, &receipt) == RC_REGISTRY_OK);
    assert(rc_registry_binding_schedule(registry, &receipt, 1, pos(1, 4), &binding_schedule) == RC_REGISTRY_OK);
    assert(!rc_registry_position_compare(binding_schedule.next_read, pos(2, 8)));
    texture_table_frontier_set(&frontier, 2, pos(1, 4), binding_schedule.next_read);
    texture_table_frontier_set(&frontier, 3, pos(1, 12), pos(1, 15));
    assert(!rc_registry_position_compare(texture_table_frontier_deadline(&frontier, 1), pos(2, 8)));

    query(pos(1, 4), pos(1, 10));
    assert(!visited[1] && !visited[2] && !visited[3]);
    query(pos(1, 4), pos(1, 15));
    assert(!visited[1] && !visited[2] && visited[3]);
    query(pos(1, 4), pos(1, 15));
    assert(!visited[1] && !visited[2] && visited[3]); // An abandoned plan cannot consume the edge.
    query(pos(1, 15), pos(1, 10));
    assert(!visited[1] && !visited[2] && visited[3]); // Read precedes only the third cell's observation.
    query(pos(1, 15), pos(1, 2));
    assert(visited[1] && visited[2] && visited[3]);
    query(pos(1, 15), pos(2, 2));
    assert(visited[1] && visited[2] && visited[3]); // A new submission revokes the old permissions.
    query(pos(2, 2), pos(2, 8));
    assert(visited[1] && visited[2]); // The writer's read phase is still an exclusive edge.
    assert(rc_registry_observe_at(registry, source, 2, pos(2, 9), &ordinary) == RC_REGISTRY_BLOCKED);
    assert(rc_registry_write_cancel(registry, writer) == RC_REGISTRY_OK);
    assert(rc_registry_observe_at(registry, source, 2, pos(2, 9), &ordinary) == RC_REGISTRY_OK);
    rc_registry_destroy(registry);
}

static uint32_t next_random(uint32_t *state) {
    *state = *state * UINT32_C(1664525) + UINT32_C(1013904223);
    return *state >> 8;
}

static void compare_query(const RcRegistryPosition *expected, const RcRegistryPosition *observed,
                          RcRegistryPosition start, RcRegistryPosition at) {
    query(start, at);
    for (uint32_t id = 0; id < VK_POOL_TEX; ++id) {
        assert(!rc_registry_position_compare(expected[id], texture_table_frontier_deadline(&frontier, id)));
        int needs_new_observation = at.scene != start.scene ||
            (at.ordinal < start.ordinal && (observed[id].scene != at.scene || observed[id].ordinal > at.ordinal));
        assert(visited[id] == (expected[id].scene &&
            (needs_new_observation || rc_registry_position_compare(expected[id], at) <= 0)));
    }
}

static void compare_full_scan(void) {
    VkPoolFrontier *heap = &frontier.heap;
    vk_pool_frontier_reset(heap);
    static RcRegistryPosition expected[VK_POOL_TEX], observed[VK_POOL_TEX];
    uint32_t random = 731;
    for (uint32_t step = 0; step < 20000; ++step) {
        const uint32_t id = next_random(&random) % VK_POOL_TEX;
        const uint32_t scene = next_random(&random) % 6;
        const uint32_t ordinal = next_random(&random) % 80;
        expected[id] = scene ? pos(scene, ordinal + 1) : pos(0, 0);
        observed[id] = pos(1 + next_random(&random) % 5, 1 + next_random(&random) % 80);
        texture_table_frontier_set(&frontier, id, observed[id], expected[id]);
        texture_table_frontier_set(&frontier, id, observed[id], expected[id]);
        const RcRegistryPosition at = pos(1 + next_random(&random) % 5, 1 + next_random(&random) % 80);
        const RcRegistryPosition start = pos(1 + next_random(&random) % 5, 1 + next_random(&random) % 80);
        compare_query(expected, observed, start, at);
        compare_query(expected, observed, pos(at.scene, 1), at);
    }
}

int main(void) {
    actual_future_writer();
    compare_full_scan();
    puts("Named texture frontier preserves the registry's writer scene and matches 40,000 full-scan queries.");
    return 0;
}
