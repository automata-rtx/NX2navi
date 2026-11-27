#pragma once
#include "vk_texture_lifetime.h"

typedef struct {
    RcRegistryPosition position;
    uint64_t owner, part, registration, serial, address, bytes, mapping, writer;
    VkImage image;
    VkImageView view;
    VkImageUsageFlags usage;
    VkFormat format;
    VkImageLayout layout;
    uint8_t bound, gpu_owned, direct_source;
    uint64_t authored_serial;
} VkDirectNativeSample;

// Called with the texture lock held, after the actual view and its source slot were selected in this operation.
// An opaque placement keeps the Vulkan owner and view. The receipt grants no authority to read guest bytes.
void vk_texture_direct_sample_locked(TextureImagePublication **, int id, VkImage, VkImageView, VkDirectNativeSample *);

typedef enum { VK_DIRECT_SOURCE_OTHER, VK_DIRECT_SOURCE_READY, VK_DIRECT_SOURCE_DEFERRED } VkDirectSourceStatus;
VkDirectSourceStatus vk_texture_direct_source_locked(int, VkImage depth_attachment,
                                                      const VkTexImage **, view_t *, int *);
int vk_texture_direct_depth_pair_locked(TextureImagePublication **, int id, VkImage,
                                        const VkTexImage *, const tex_t *, uint64_t owners[2]);
