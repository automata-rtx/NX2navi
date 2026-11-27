#pragma once

// Used inside an open upload operation. A capacity refusal leaves its owned input intact.
void *vk_staging_conversion(VkDeviceSize, VkBuffer *, VmaAllocation *);
void vk_staging_conversion_finish(VkBuffer, VmaAllocation, VkDeviceSize, int recorded);
