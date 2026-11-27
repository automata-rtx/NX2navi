#pragma once
#include "resource_core_registry.h"
#include "resource_core_backing.h"

typedef struct VkNativeImageHold VkNativeImageHold;

typedef struct {
    RcInterval interval;
    uint64_t window, texture_serial_cut, virtual_offset;
    const pool_t *virtual_pool, *physical_pool;
    uint32_t virtual_flags, physical_flags;
    VkDeviceMemory pool_memory;
    VkDeviceSize pool_offset, pool_size;
} VkNativeMapping;

typedef struct {
    VkNativeMapping original;
    VkDeviceMemory memory;
    VkDeviceSize offset, size, alignment;
} VkNativePlacement;

static inline int vk_native_mapping_equal(const VkNativeMapping *a, const VkNativeMapping *b) {
    return a->interval.mapping && a->interval.mapping == b->interval.mapping &&
        a->window == b->window && a->interval.address == b->interval.address &&
        rc_range_equal(a->interval.range, b->interval.range);
}

// Compare the original texture object and full guest extent with the current virtual window.
// The returned value describes topology only. The private native allocation has a separate lifetime.
int vk_native_mapping_capture(const tex_t *, VkNativeMapping *);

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
    VkNativePlacement placement;
    VkNativeImageIssue guest_clear, producer_clear;
} VkNativeImageFact;

void vk_native_image_begin(VkImage image);
void vk_native_image_place(VkImage image, const VkNativePlacement *placement);
int vk_native_image_busy(VkImage image);
void vk_native_image_init(VkImage image, VkNativeImageInit init, RcRegistryPosition at,
                          uint64_t fence, uint64_t upload);
void vk_native_image_effect(VkImage image, RcRegistryPosition at);
VkNativeImageHold *vk_native_image_acquire(VkImage image);
VkNativeImageHold *vk_native_image_acquire_mapping(VkImage image, const VkNativeMapping *mapping);
void vk_native_image_release(VkNativeImageHold *hold);
int vk_native_image_fact(VkNativeImageHold *hold, VkNativeImageFact *fact,
                         const VkNativeImageIssue *writer);
void vk_native_image_guest_clear(VkNativeImageHold *, const VkNativeImageIssue *);
void vk_defer_image_owned_view(VkImage image, VkImageView view);

// Called with the texture lock held at the actual packed descriptor, using its selected native image.
VkNativeImageHold *vk_texture_native_use_locked(int id, VkImage image, uint64_t *registration,
                                                uint64_t *serial, uint64_t *batch);
void vk_texture_native_clear(const tex_t *texture, VkImage image, uint64_t fence, RcRegistryPosition at);
