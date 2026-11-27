#pragma once

// Read-only evidence at existing descriptor and attachment/transfer issue points.
typedef struct {
    VkImageView view;
    VkImageLayout layout;
    VkAttachmentLoadOp load;
    VkAttachmentStoreOp store;
    VkRect2D render;
} VkDepthAuditAttachment;

typedef struct {
    tex_t authored;
    VkImage image;
    VkImageView view;
    VkFormat format;
    VkImageLayout layout;
    VkImageSubresourceRange sub;
    VkRect2D box;
    VkExtent2D native_extent;
    VkTransferPlaneFact fact;
    RcInterval map;
    unsigned origin_known, map_method, map_result;
} DepthAuditOperand;

typedef struct {
    RcRegistryPosition cut;
    DepthAuditOperand sample, attachment;
    uint64_t handle, registration, held_owners[2];
    uint32_t stage, set, binding, member;
    unsigned follow_only;
} DepthAuditDraw;

int vk_depth_audit_on(void);
int vk_texture_depth_audit_slot_locked(int, VkImage, tex_t *, uint64_t *registration, VkExtent2D *native_extent);
uint64_t vk_texture_depth_audit_part_locked(uint64_t fence);
void vk_depth_audit_pass(const VkExec *, const VkRenderingAttachmentInfo *, VkRect2D);
void vk_depth_audit_later(const VkExec *, const char *kind, const tex_t *, VkImage, VkImageView,
                         VkFormat, VkImageLayout, VkImageSubresourceRange, VkRect2D, VkExtent2D native_extent,
                         int content_qualified, int whole);
