#pragma once

#include "resource_core_registry.h"
#include "vk_pool_frontier.h"

typedef struct {
    VkPoolFrontier heap;
    uint64_t scenes[VK_POOL_TEX];
    RcRegistryPosition observed[VK_POOL_TEX];
} TextureTableFrontier;

static inline void texture_table_frontier_set(TextureTableFrontier *frontier, uint32_t id,
        RcRegistryPosition observed, RcRegistryPosition deadline) {
    if (deadline.scene) {
        frontier->observed[id] = observed;
        vk_pool_frontier_set_key(&frontier->heap, frontier->scenes, id, deadline.scene, deadline.ordinal);
    } else {
        vk_pool_frontier_remove_key(&frontier->heap, frontier->scenes, id);
    }
}

static inline RcRegistryPosition texture_table_frontier_deadline(const TextureTableFrontier *frontier, uint32_t id) {
    if (!frontier->heap.at[id]) return (RcRegistryPosition){0};
    return (RcRegistryPosition){frontier->scenes[id], frontier->heap.deadline[id]};
}

// A child cannot be due when its parent has a later deadline. Keep the heap intact until
// installation so an abandoned plan, prefix capture, or retry cannot consume notifications.
static inline void texture_table_frontier_visit_due(const TextureTableFrontier *frontier, uint32_t at,
    RcRegistryPosition position, void (*visit)(uint32_t, void *), void *context) {
    if (at >= frontier->heap.count) return;
    const uint32_t id = frontier->heap.ids[at];
    const RcRegistryPosition deadline = {frontier->scenes[id], frontier->heap.deadline[id]};
    if (rc_registry_position_compare(deadline, position) > 0) return;
    visit(id, context);
    texture_table_frontier_visit_due(frontier, at * 2 + 1, position, visit, context);
    texture_table_frontier_visit_due(frontier, at * 2 + 2, position, visit, context);
}

static inline void texture_table_frontier_visit(const TextureTableFrontier *frontier, RcRegistryPosition installed,
    RcRegistryPosition position, void (*visit)(uint32_t, void *), void *context) {
    if (position.scene != installed.scene) {
        // Finite permissions and operation-only results stay in their original submission.
        for (uint32_t i = 0; i < frontier->heap.count; i++) visit(frontier->heap.ids[i], context);
        return;
    }
    if (position.ordinal < installed.ordinal) {
        for (uint32_t i = 0; i < frontier->heap.count; i++) {
            uint32_t id = frontier->heap.ids[i];
            // The projection may have moved forward without selecting this row. Its own
            // observation still covers a replay between its original read and its deadline.
            const RcRegistryPosition observed = frontier->observed[id];
            if (observed.scene != position.scene || position.ordinal < observed.ordinal ||
                rc_registry_position_compare(texture_table_frontier_deadline(frontier, id), position) <= 0)
                visit(id, context);
        }
        return;
    }
    texture_table_frontier_visit_due(frontier, 0, position, visit, context);
}
