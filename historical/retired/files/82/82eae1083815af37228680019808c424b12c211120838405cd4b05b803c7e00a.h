// Exact backing coordinates for an independently placed native image plane.
#pragma once

typedef struct {
    RcInterval interval;
    RcRegistryWrite owner;
    VkTexImage recipe;
    uint64_t birth, topology;
    int authored_format;
    RcRegistryPosition output;
    uint64_t batch;
    int completed;
} VkImagePlane;

typedef struct {
    VkImagePlane plane;
    VkNativeImageHold *native;
    RcRegistryPosition output;
    uint64_t batch;
    int preserves;
} VkImagePlaneWrite;

int vk_native_plane_acquire(VkNativeImageHold *, const tex_t *, const VkTexImage *, VkImagePlane *);
int vk_native_plane_find(const VkNativeMapping *, int authored_format, RcRegistryPosition, VkImagePlane *);
int vk_texture_plane_read_locked(int id, RcRegistryPosition, uint64_t fence, VkImagePlane *,
                                 view_t *, int *has_view);
int vk_native_plane_read_possible(void);
int vk_texture_plane_source_locked(int id);
const VkTexImage *vk_native_plane_recipe(VkNativeImageHold *, const VkImagePlane *);
const VkTexImage *vk_texture_plane_load(const tex_t *, const view_t *, int has_view, VkImageUsageFlags,
                                        RcRegistryPosition, uint64_t fence);
int vk_texture_plane_preserve_prepare(const tex_t *, const VkTexImage *, VkImageSubresourceRange,
                                      uint64_t fence, VkImagePlaneWrite *);
int vk_native_plane_has_recipe(const VkTexImage *);
void vk_native_plane_load_issued(const VkTexImage *, VkImageView, VkImageLayout, RcRegistryPosition);
int vk_native_plane_bounds(void);
int vk_texture_plane_storage_prepare(int id, VkImage image, VkImageSubresourceRange, uint64_t fence,
                                     VkImagePlaneWrite *);
int vk_native_plane_write(const VkImagePlaneWrite *);
void vk_native_plane_revoke(VkImage);
void vk_native_plane_finish(VkNativeImageHold *, uint64_t batch, int handed);
int vk_texture_plane_clear_prepare(const tex_t *, const VkTexImage *, VkImageSubresourceRange,
                                   uint64_t fence, VkImagePlaneWrite *);
int vk_texture_plane_issued(const VkImagePlaneWrite *, unsigned opcode);
void vk_texture_retain_effect_part(uint64_t fence);
