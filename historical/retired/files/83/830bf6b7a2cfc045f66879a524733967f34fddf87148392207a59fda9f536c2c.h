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
    RcRegistryNativeImageOrder initialization;
    int completed;
} VkImagePlane;

typedef struct {
    VkImagePlane plane;
    VkNativeImageHold *native;
    RcRegistryPosition output;
    uint64_t batch;
    int preserves;
} VkImagePlaneWrite;

typedef struct {
    const char *reason;
    RcInterval current;
    RcRegistryNativeImageFailure failure;
    view_t authored_view;
    int has_view, authored_format;
    VkFormat actual_format;
    VkImageAspectFlags actual_aspect;
    VkImageViewType actual_type;
    uint32_t actual_level, actual_layer, actual_layers, actual_samples;
    RcRegistryNativeRecording recording;
} VkPlaneLoadDiagnosis;

int vk_native_plane_acquire(VkNativeImageHold *, const tex_t *, const VkTexImage *, VkImagePlane *);
int vk_native_plane_find(const VkNativeMapping *, int authored_format, RcRegistryPosition, VkImagePlane *);
int vk_native_plane_find_checked(const VkNativeMapping *, int authored_format, RcRegistryPosition,
                                 RcRegistryNativeRecording, VkImagePlane *, RcRegistryNativeImageFailure *);
int vk_native_plane_dependency(const VkNativeMapping *, int authored_format, RcRegistryPosition, VkImagePlane *);
uint64_t vk_native_plane_dependency_epoch(void);
int vk_texture_plane_read_locked(int id, RcRegistryPosition, uint64_t fence, VkImagePlane *,
                                 view_t *, int *has_view);
int vk_native_plane_read_possible(void);
int vk_texture_plane_source_locked(int id);
int vk_texture_plane_dependency_locked(int id, RcRegistryPosition, VkImagePlane *);
const VkTexImage *vk_native_plane_recipe(VkNativeImageHold *, const VkImagePlane *);
const VkTexImage *vk_texture_plane_load(const tex_t *, const view_t *, int has_view, VkImageUsageFlags,
                                        RcRegistryPosition, uint64_t fence, VkImage expected, VkImagePlane *recorded,
                                        VkPlaneLoadDiagnosis *);
int vk_texture_plane_preserve_prepare(const tex_t *, const VkTexImage *, VkImageSubresourceRange,
                                      uint64_t fence, VkImagePlaneWrite *);
int vk_native_plane_has_recipe(const VkTexImage *);
typedef enum { VK_PLANE_LOAD_UNAVAILABLE, VK_PLANE_LOAD_CACHED, VK_PLANE_LOAD_PRESELECTED } VkPlaneLoadHint;
VkPlaneLoadHint vk_native_plane_load_hint(const VkTexImage *);
void vk_native_plane_load_issued(const VkImagePlane *, VkImageView, VkImageLayout, RcRegistryPosition, int cached);
int vk_native_plane_bounds(void);
typedef struct {
    VkImagePlaneWrite write;
    RcRegistryNativeAttachment prior;
    RcRegistryPosition completed_seed;
    uint64_t registration, topology;
} VkComputeStorageWrite;

typedef struct {
    VkImagePlane plane;
    RcRegistryNativeAttachment producer;
    uint64_t part, registration;
} VkComputeStorageRead;

int vk_native_compute_storage_read(VkImage, const VkNativeMapping *, RcRegistryPosition,
    RcRegistryNativeRecording, VkComputeStorageRead *);
int vk_native_compute_storage_ready(const VkImagePlaneWrite *, RcRegistryNativeAttachment *prior,
                                    RcRegistryPosition *completed_seed);
int vk_native_compute_storage_issued(const VkComputeStorageWrite *);
static inline int vk_native_compute_storage_prepaid_format(VkFormat format) {
    return format == VK_FORMAT_R8_UNORM || format == VK_FORMAT_R8G8B8A8_UNORM;
}
void vk_native_compute_storage_provision(const tex_t *, const VkTexImage *);
int vk_native_compute_storage_plane_acquire(VkNativeImageHold *, const tex_t *, const VkTexImage *, VkImagePlane *);
int vk_texture_compute_storage_read_selected_locked(int id, VkImage, VkFormat, RcRegistryPosition,
    uint64_t fence, VkComputeStorageRead *);
int vk_texture_compute_storage_prepare(int id, VkImage, VkFormat, VkImageSubresourceRange,
    uint64_t fence, VkComputeStorageWrite *);

int vk_texture_plane_storage_prepare(int id, VkImage image, VkImageSubresourceRange, uint64_t fence,
                                     VkImagePlaneWrite *);
int vk_native_plane_write(const VkImagePlaneWrite *);
int vk_texture_plane_copy_prepare(const tex_t *, const VkTexImage *, VkImageSubresourceRange,
    const VkImagePlane *source, int source_projected, int whole, uint64_t fence, VkImagePlaneWrite *, int *projected);
int vk_native_plane_copy_issued(const VkImagePlaneWrite *);
int vk_native_placed_plane_prepare(VkNativeImageHold *, const tex_t *, const VkTexImage *, VkImagePlane *);
int vk_native_placed_seed(const VkImagePlaneWrite *);
typedef struct {
    RcRegistryNativeImageOrder at;
    int completed;
} VkPlacedLayout;
int vk_native_placed_layout_current(VkNativeImageHold *, const VkTexImage *, VkPlacedLayout *);
int vk_native_placed_layout_issued(const VkImagePlaneWrite *);
const char *vk_native_placed_attachment_issued(const VkImagePlaneWrite *, VkPlacedLayout);
const char *vk_texture_placed_attachment_written(const tex_t *, const VkTexImage *, uint64_t fence, uint64_t *part);
void vk_native_placed_unknown_draw_write(VkImage, const char *reason, uint64_t part);
int vk_texture_placed_discard(const tex_t *, const VkTexImage *, uint64_t fence);
int vk_native_plane_opaque_copy_issued(const VkImagePlaneWrite *);
int vk_native_placed_transfer_version(VkNativeImageHold *, const VkTexImage *, RcRegistryPosition,
    RcRegistryNativeAttachment *, const VkTexImage **opaque, VkImagePlane *);
const VkTexImage *vk_native_placed_transfer_read(VkNativeImageHold *, const VkTexImage *, RcRegistryPosition,
    uint64_t version, int already_queued, VkImagePlane *, int *opaque);
const VkTexImage *vk_texture_placed_transfer_load(const tex_t *, const VkTexImage *, RcRegistryPosition, uint64_t fence,
    VkImagePlane *, RcRegistryNativeAttachment *, uint64_t *read_part, int allow_opaque);

typedef struct {
    VkTexImage destination;
    VkImagePlane plane;
    VkDeviceMemory source_memory, destination_memory;
    uint64_t source_offset, source_bytes, destination_offset, destination_bytes;
} VkTransferCustodyPair;
int vk_native_transfer_custody_pair(VkNativeImageHold *, const VkTexImage *, const VkImagePlane *, VkTransferCustodyPair *);
int vk_texture_transfer_custody_pair(const tex_t *, const VkTexImage *, const VkImagePlane *, uint64_t,
    uint64_t, VkTransferCustodyPair *);
void vk_texture_transfer_custody_written(const VkTexImage *, VkImage);

void vk_native_placed_unknown_write_reason(VkImage, const char *);
#define vk_native_placed_unknown_write(image) vk_native_placed_unknown_write_reason((image), __func__)
int vk_native_placed_overlap(VkImage, VkImage);


typedef struct {
    VkDeviceMemory memory;
    VkDeviceSize offset, size;
    uint64_t birth, owner, plane_part;
    unsigned initialization;
    RcRegistryPosition initial_position, plane_output, last_effect;
    int plane_completed, physical_completed;
    RcRegistryPosition physical_seed, physical_output;
    uint64_t physical_version, physical_part;
    unsigned fate;
} VkTransferPlaneFact;
void vk_native_transfer_fact(VkImage, RcRegistryPosition, RcRegistryNativeRecording, VkTransferPlaneFact *);
void vk_texture_transfer_fact(VkImage, RcRegistryPosition, uint64_t fence, VkTransferPlaneFact *);
void vk_native_plane_revoke(VkImage);
int vk_native_plane_attachment_read(VkNativeImageHold *, const VkTexImage *, RcRegistryPosition,
                                   RcRegistryNativeRecording, VkImagePlane *, RcRegistryNativeAttachment *);
void vk_native_plane_attachment_update(VkImage, RcRegistryPosition, RcRegistryNativeRecording);
void vk_native_plane_attachment_discard(VkImage);
const VkTexImage *vk_texture_attachment_load(const tex_t *, const VkTexImage *, RcRegistryPosition,
    uint64_t fence, VkImagePlane *, RcRegistryNativeAttachment *, uint64_t *read_part);
void vk_texture_attachment_written(VkImage, uint64_t fence, int retained);
void vk_texture_attachment_storage_written(VkImage, uint64_t address);
void vk_native_plane_attachment_load_issued(const VkImagePlane *, const RcRegistryNativeAttachment *,
    VkImageView, VkImageLayout, RcRegistryPosition, uint64_t batch);
void vk_native_plane_finish(VkNativeImageHold *, uint64_t batch, int handed);
int vk_texture_plane_clear_prepare(const tex_t *, const VkTexImage *, VkImageSubresourceRange,
                                   uint64_t fence, VkImagePlaneWrite *);
int vk_texture_plane_issued(const VkImagePlaneWrite *, unsigned opcode);
uint64_t vk_texture_retain_effect_part(uint64_t fence);
void vk_native_plane_watch_seed(const VkImagePlaneWrite *, unsigned opcode);
unsigned vk_native_plane_watch_target(uint64_t address, VkImage image, RcRegistryPosition);
void vk_native_plane_watch_load(unsigned, RcRegistryPosition, uint64_t serial, VkImage image, VkImageView,
                                const VkPlaneLoadDiagnosis *);
void vk_native_plane_watch_finish(void);
