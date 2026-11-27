#pragma once

#include "vk.h"

typedef struct {
    uintptr_t origin;
    uint64_t pool_base, topology, backing_offset;
    const char *kind;
} VkPoolImageBufferOrigin;

int vk_pool_image_domain_observer_on(void);
VkPoolImageBufferOrigin vk_pool_image_buffer_origin(uint64_t address, VkDescriptorBufferInfo descriptor);

