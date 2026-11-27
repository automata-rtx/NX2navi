#pragma once

// The recorder owns this transfer-source staging allocation until its actual part retires.
uint8_t *vk_regular_transfer_scratch(VkExec *, uint64_t bytes, VkBuffer *, VkDeviceSize *, void **storage);
// Published material storage carries the actual selected source through the same transfer part.
typedef struct {
    VkImage image;
    uint64_t part, owner, serial, writer_fence;
    const char *origin, *reason;
} VkTransferImageRead;
// The selected image and any ready material stay live in this actual recording part.
VkTransferImageRead vk_texture_transfer_image_use(const VkTexImage *, uint64_t fence);
int resource_effects_buffer_prepare_image_readback(uint64_t address, uint64_t bytes, ResourceRawReadback *);
