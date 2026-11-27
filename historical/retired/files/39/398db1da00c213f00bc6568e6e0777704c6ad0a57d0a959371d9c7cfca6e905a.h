#pragma once

typedef struct {
    RcRegistryPosition read;
    uint64_t program, handle;
    VkImage image;
    VkImageView view;
    VkFormat format;
    VkImageLayout layout;
    VkImageAspectFlags aspect;
    uint32_t level, levels, layer, layers;
    unsigned opcode, binding, slot;
} FocusedComputeIssue;

void focused_compute_issue_arm(VkImage image, uint64_t reader, uint64_t first, uint64_t following);
const FocusedComputeIssue *focused_compute_issue_get(unsigned *count);
