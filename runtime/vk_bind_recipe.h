// Fixed resource decisions for a pipeline. Instances and their resolved resources belong to a recording context.
#pragma once
#include "vk_exec.h"

enum {
    VK_BR_SUPPORT, VK_BR_UBO, VK_BR_SSBO, VK_BR_TEXTURE, VK_BR_IMAGE, VK_BR_TEXEL, VK_BR_KINDS
};
enum { VK_BR_ALWAYS, VK_BR_UNIFORM, VK_BR_CONSTANT, VK_BR_STORAGE, VK_BR_SAMPLED, VK_BR_ZERO };
enum { VK_BR_GROUP_BUFFER, VK_BR_GROUP_TEXTURE, VK_BR_GROUPS };
#define VK_BR_NO_SOURCE UINT32_MAX
#define VK_BR_MAX_BINDINGS 128u
#define VK_BR_MAX_DESC 1024u

typedef struct {
    uint32_t source;                     // byte offset in VkExec, or VK_BR_NO_SOURCE
    int32_t slot;
    uint8_t reuse;                       // validity contract, not a promise that a result is reusable
} VkBindRecipeInput;
typedef struct {
    const VkPipeBinding *binding;
    uint32_t first, count;
    uint8_t kind, stage, set, stable;     // stable ops may be skipped only under their set's resource proof
} VkBindRecipeOp;

static inline unsigned vk_bind_recipe_group(const VkBindRecipeOp *op) {
    return op->kind == VK_BR_TEXTURE ? VK_BR_GROUP_TEXTURE : VK_BR_GROUP_BUFFER;
}
typedef struct {
    uint32_t lo, hi, first, count, stable_groups;
} VkBindRecipeSet;
typedef struct VkBindRecipe {
    const VkPipeInfo *info;
    uint32_t n_sets, n_ops, n_desc;
    int need_w, stage_override;
    VkBindRecipeSet sets[2];
    VkBindRecipeOp op[VK_BR_MAX_BINDINGS];
    VkBindRecipeInput input[];
} VkBindRecipe;

// stage_override is 0 normally, or the task/mesh NVN stage whose fallback executes a compute module.
// All resource kinds have a recipe; an ordered resource has VK_BR_ALWAYS instead of rejecting its whole pipeline.
VkBindRecipe *vk_bind_recipe_create(const VkPipeInfo *info, int stage_override);
