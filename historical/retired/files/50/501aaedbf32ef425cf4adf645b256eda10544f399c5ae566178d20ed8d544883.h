#pragma once
#include "resource_core_registry.h"

typedef struct VkNativeImageHold VkNativeImageHold;

typedef enum {
    VK_NATIVE_INIT_UNKNOWN,
    VK_NATIVE_INIT_ZERO_CLEAR,
    VK_NATIVE_INIT_BUFFER_COPY,
    VK_NATIVE_INIT_IMAGE_COPY,
} VkNativeImageInit;

typedef struct {
    RcRegistryPosition position;
    uint64_t fence, batch, program;
    VkImageView view;
    uint32_t binding;
} VkNativeImageIssue;

typedef struct {
    uint64_t generation;
    VkNativeImageInit init;
    RcRegistryPosition init_position;
    uint64_t init_fence, init_upload;
    RcRegistryPosition last_effect;
    VkNativeImageIssue producer;
} VkNativeImageFact;

void vk_native_image_begin(VkImage image);
int vk_native_image_busy(VkImage image);
void vk_native_image_init(VkImage image, VkNativeImageInit init, RcRegistryPosition at,
                          uint64_t fence, uint64_t upload);
void vk_native_image_effect(VkImage image, RcRegistryPosition at);
VkNativeImageHold *vk_native_image_acquire(VkImage image);
void vk_native_image_release(VkNativeImageHold *hold);
int vk_native_image_fact(VkNativeImageHold *hold, VkNativeImageFact *fact,
                         const VkNativeImageIssue *writer);
void vk_defer_image_owned_view(VkImage image, VkImageView view);

// Called with the texture lock held at the actual packed descriptor, using its selected native image.
VkNativeImageHold *vk_texture_native_use_locked(int id, VkImage image, uint64_t *registration,
                                                uint64_t *serial, uint64_t *batch);
