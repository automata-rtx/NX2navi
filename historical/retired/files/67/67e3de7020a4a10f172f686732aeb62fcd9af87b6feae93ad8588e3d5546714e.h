#pragma once
#include "resource_core_registry.h"
#include "resource_core_backing.h"
#include "vk_native_effects.h"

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

typedef enum {
    VK_NATIVE_MAP_OK, VK_NATIVE_MAP_FLAGS, VK_NATIVE_MAP_TEXTURE, VK_NATIVE_MAP_WINDOW,
    VK_NATIVE_MAP_SERIAL, VK_NATIVE_MAP_OFFSET, VK_NATIVE_MAP_HOLE, VK_NATIVE_MAP_SPAN,
    VK_NATIVE_MAP_PHYSICAL, VK_NATIVE_MAP_PRIVATE, VK_NATIVE_MAP_CHANGED, VK_NATIVE_MAP_RESULTS
} VkNativeMappingResult;

typedef struct {
    VkNativeMappingResult result;
    const pool_t *pool;
    uint32_t flags;
    uint64_t owner, serial, address, offset, size;
} VkNativeMappingQualification;

// Compare the original texture object and full guest extent with the current virtual window.
// The returned value describes topology only. The private native allocation has a separate lifetime.
VkNativeMappingResult vk_native_mapping_probe(const tex_t *, VkNativeMapping *);
static inline int vk_native_mapping_capture(const tex_t *texture, VkNativeMapping *mapping) {
    return vk_native_mapping_probe(texture, mapping) == VK_NATIVE_MAP_OK;
}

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
    VkTexImage content_image;
    uint64_t content_serial;
    uint32_t content_slot;
} VkNativeImageFact;

void vk_native_image_begin(VkImage image);
void vk_native_image_place(VkImage image, const VkNativePlacement *placement);
int vk_native_image_busy(VkImage image);
void vk_native_image_init(VkImage image, VkNativeImageInit init, RcRegistryPosition at,
                          uint64_t fence, uint64_t upload);
void vk_native_image_effect(VkImage image, RcRegistryPosition at);
VkNativeImageHold *vk_native_image_acquire(VkImage image);
VkNativeImageHold *vk_native_image_acquire_mapping(VkImage image, const VkNativeMapping *mapping,
                                                  VkNativeMappingQualification *qualification);
void vk_native_image_release(VkNativeImageHold *hold);
int vk_native_image_fact(VkNativeImageHold *hold, VkNativeImageFact *fact,
                         const VkNativeImageIssue *writer);
void vk_native_image_guest_clear(VkNativeImageHold *, const VkNativeImageIssue *);
int vk_native_image_publish_content(VkNativeImageHold *, const VkNativeImageIssue *, const VkTexImage *,
                                    uint64_t serial, uint32_t slot);
void vk_defer_image_owned_view(VkImage image, VkImageView view);

// Called with the texture lock held at the actual packed descriptor, using its selected native image.
VkNativeImageHold *vk_texture_native_use_locked(int id, VkImage image, uint64_t *registration,
                                                uint64_t *serial, uint64_t *batch,
                                                VkNativeMappingQualification *qualification);
void vk_texture_native_clear(const tex_t *texture, VkImage image, uint64_t fence, RcRegistryPosition at);
int vk_texture_native_content_active_locked(uint64_t fence);
int vk_texture_native_content_select_locked(int id, RcRegistryPosition read, uint64_t fence,
                                            VkNativeImageFact *, view_t *, int *has_view, VkNativeEffectResult *);
