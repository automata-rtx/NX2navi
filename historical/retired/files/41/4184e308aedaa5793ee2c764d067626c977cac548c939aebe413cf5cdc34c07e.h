#pragma once

// The recorder owns this transfer-source staging allocation until its actual part retires.
uint8_t *vk_regular_transfer_scratch(VkExec *, uint64_t bytes, VkBuffer *, VkDeviceSize *, void **storage);
// Published material storage carries the actual selected source through the same transfer part.
uint64_t vk_texture_transfer_material_use(const VkTexImage *, uint64_t fence);
