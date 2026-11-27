#pragma once
#include "resource_core_vma.h"

typedef struct {
    RcVmaDependency dependency;
    VkResult result;
    int required;
} VkConversionRefusal;

typedef struct { uint64_t upload, fence; } VkConversionPrior;

// Used inside an open upload operation. A capacity refusal leaves its owned input intact.
void *vk_staging_conversion(VkDeviceSize, VkBuffer *, VmaAllocation *, VkConversionRefusal *);
void vk_staging_conversion_finish(VkBuffer, VmaAllocation, VkDeviceSize, int recorded);
uint64_t vk_sync_handed_final_fence(void);
VkConversionPrior vk_conversion_prior(const RcVmaDependency *, uint64_t original_fence);
int vk_astc_record_conversion(VkCommandBuffer, VkBuffer, VkDeviceSize, const VkAstcRegion *, int,
                             uint32_t, uint32_t, int, int, VkImage, VkImageAspectFlags, VkConversionRefusal *);
