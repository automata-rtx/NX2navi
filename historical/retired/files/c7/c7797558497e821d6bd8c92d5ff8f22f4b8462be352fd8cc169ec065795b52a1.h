#pragma once

typedef enum {
    BUDGET_GPA_HOST, BUDGET_GPA_TABLE, BUDGET_GPA_ZERO, BUDGET_GPA_SCRATCH,
    BUDGET_ZERO_BUFFER, BUDGET_SINK_BUFFER, BUDGET_SAMPLED_STANDIN, BUDGET_STORAGE_STANDIN,
    BUDGET_BC_STANDIN, BUDGET_FALLBACK_SCRATCH, BUDGET_TONE_MAP, BUDGET_BREADCRUMBS,
    BUDGET_CONCRETE_COUNT
} VkConcreteBudgetRole;

typedef enum {
    BUDGET_MATERIALIZED, BUDGET_RELEASED, BUDGET_PENDING
} VkConcreteBudgetPhase;

void vk_concrete_budget_note(VkConcreteBudgetRole, VkConcreteBudgetPhase, uint64_t);
uint64_t vk_concrete_budget_size(VmaAllocation);
void vk_concrete_budget_buffer_destroy(VkConcreteBudgetRole, VmaAllocator, VkBuffer, VmaAllocation);
void vk_concrete_budget_image_destroy(VkConcreteBudgetRole, VmaAllocator, VkImage, VmaAllocation);

static inline void vk_concrete_budget_native(VkConcreteBudgetRole role, VmaAllocation allocation) {
    vk_concrete_budget_note(role, BUDGET_MATERIALIZED, vk_concrete_budget_size(allocation));
}
