#pragma once

// Used inside an open upload operation. A capacity refusal leaves its owned input intact.
void *vk_staging_conversion(VkDeviceSize, VkBuffer *, VkDeviceSize *, int arena);
