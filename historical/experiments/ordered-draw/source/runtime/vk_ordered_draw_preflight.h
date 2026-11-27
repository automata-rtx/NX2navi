#ifndef VK_ORDERED_DRAW_PREFLIGHT_H
#define VK_ORDERED_DRAW_PREFLIGHT_H

#include "resource_core_registry.h"

struct VkExec;
enum {
    ORDERED_DRAW_DECLARE = 1u << 0,
    ORDERED_DRAW_BINDINGS = 1u << 1,
    ORDERED_DRAW_TARGETS = 1u << 2,
    ORDERED_DRAW_NO_ALIAS = 1u << 3,
    ORDERED_DRAW_NO_FEEDBACK = 1u << 4,
    ORDERED_DRAW_NO_SUBSTITUTE = 1u << 5,
    ORDERED_DRAW_NO_PIPELINE_WAIT = 1u << 6,
    ORDERED_DRAW_READONLY = 1u << 7,
    ORDERED_DRAW_NO_QUERY = 1u << 8,
    ORDERED_DRAW_CPU_SAMPLED = 1u << 9,
    ORDERED_DRAW_NATIVE_SAMPLED = 1u << 10,
};

typedef struct {
    uint64_t pipeline, program;
    uint32_t primitive, flags;
} VkOrderedDrawEvidence;

int vk_exec_ordered_draw_observing(const struct VkExec *);
void vk_exec_ordered_draw_issued(const struct VkExec *, RcRegistryPosition, const VkOrderedDrawEvidence *);

#endif
