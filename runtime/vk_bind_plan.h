// Immutable interpretation of a graphics pipeline's ordinary descriptor bindings. Resolved resources, cache
// validity and submission lifetimes remain the responsibility of vk_exec_draw.c bind_resources.
#pragma once
#include <stdint.h>
#include "vk.h"

enum {
    VK_BP_SUPPORT, VK_BP_USER_UBO, VK_BP_C0, VK_BP_C1, VK_BP_ZERO_UBO,
    VK_BP_SSBO, VK_BP_TEXTURE, VK_BP_IMAGE, VK_BP_TEXEL_ZERO
};
#define VK_BP_NO_SOURCE UINT32_MAX
#define VK_BP_MAX_BINDINGS 128u
#define VK_BP_MAX_DESCRIPTORS 1024u

typedef struct {
    uint32_t binding_first, binding_end;
    uint32_t descriptor_first, descriptor_count, bytes;
} VkBindPlanSet;

typedef struct {
    const VkPipeBinding *binding;
    uint32_t first_descriptor, count;
    uint8_t nvn_stage, resolve_class;
    int32_t slot;                       // first reflection slot; array element k uses slot + k
    uint32_t source_offset;            // byte offset in VkExec, or VK_BP_NO_SOURCE
    uint32_t source_stride;            // byte distance between consecutive array elements
} VkBindPlanEntry;

typedef struct {
    const VkPipeInfo *info;
    uint32_t n_sets, n_bindings, n_desc;
    int need_w;                        // a nonempty ordinary set has no update template
    int simple_uniforms;               // only scalar support/user UBO bindings; runtime snapshot checks still needed
    VkBindPlanSet sets[2];
    VkBindPlanEntry entries[];         // in exactly info->bindings order
} VkBindPlan;

// NULL leaves the original executor authoritative: unsupported stages/layouts, oversized counts or allocation
// failure. The plan borrows info, bindings and reflection for their existing pipeline lifetime. No Vulkan calls.
VkBindPlan *vk_bind_plan_create(const VkPipeInfo *info);
void vk_bind_plan_destroy(VkBindPlan *plan);
