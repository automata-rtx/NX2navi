#pragma once

#include "resource_core_vma.h"

static inline VkResult present_allocate_image(VmaAllocator allocator, const VkImageCreateInfo *image,
    const VmaAllocationCreateInfo *allocation, VkImage *out, VmaAllocation *memory, VmaAllocationInfo *info) {
    const RcVmaRequest request = {.producer = RC_BUDGET_OTHER};
    return resource_core_vma_create_image(&request, allocator, image, allocation, out, memory, info, NULL);
}

static inline VkResult present_allocate_buffer(VmaAllocator allocator, const VkBufferCreateInfo *buffer,
    const VmaAllocationCreateInfo *allocation, VkBuffer *out, VmaAllocation *memory, VmaAllocationInfo *info) {
    const RcVmaRequest request = {.producer = RC_BUDGET_OTHER};
    return resource_core_vma_create_buffer(&request, allocator, buffer, allocation, out, memory, info, NULL);
}
