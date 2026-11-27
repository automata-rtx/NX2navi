#pragma once

enum { FOCUSED_SAMPLER_CELL = 3 };
typedef struct {
    const dpool_t *pool;
    VkDescriptorSet set;
    VkSampler sampler;
    uint64_t scene, ordinal, fence, handed, completed, generation, life, recycled_fence, recycle_completed;
    unsigned index;
} FocusedSamplerIssue;

void focused_sampler_arm(const dpool_t *pool);
const FocusedSamplerIssue *focused_sampler_issues(unsigned *count);
uint64_t vk_sync_handed_final_fence(void);
