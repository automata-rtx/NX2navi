#pragma once
#include "resource_core_registry.h"
#include "resource_core_backing.h"
#include "vk_native_effects.h"
#include "vk_native_output.h"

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

#include "vk_native_image_plane.h"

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
    VkNativeImageHold *hold;
    VkImage image;
    RcInterval interval;
    VkTexImage recipe;
    uint64_t batch, owner, content_epoch, registration, requested_serial, selected_serial;
    uint32_t width, height;
} VkNativeOutputTarget;

typedef struct {
    VkNativeOutputTarget target;
    VkNativeOutputCoverage coverage;
    RcRegistryPosition position;
    VkDescriptorBufferInfo packet;
    VkImageView view;
    uint64_t program, fence, batch;
    int32_t words[4];
} VkNativeOutputVersion;

int vk_texture_native_output_target_locked(int id, VkImage image, VkNativeOutputTarget *);
int vk_texture_plane_output_prepare(const VkNativeOutputTarget *, RcRegistryPosition, VkImagePlaneWrite *);
int vk_texture_native_output_prepare(VkNativeOutputVersion *);
void vk_texture_native_output_issued(const VkNativeOutputVersion *);
int vk_texture_native_output_read_locked(int id, RcRegistryPosition read, uint64_t fence,
    VkNativeOutputVersion *, view_t *, int *, VkNativeEffectResult *);
int vk_native_output_read_possible(void);
void vk_native_image_output_complete(const VkNativeOutputVersion *);
int vk_native_image_output_completed(VkNativeImageHold *, RcRegistryPosition, uint64_t batch, VkNativeOutputVersion *);
int vk_native_output_watch(RcInterval, RcRegistryPosition, VkImage, uint64_t owner, uint64_t batch);
void vk_native_output_revoke(VkImage, RcRegistryPosition);
VkNativeEffectResult vk_native_output_candidate(RcInterval, RcRegistryPosition, RcRegistryPosition *writer,
    VkImage *, uint64_t *owner, uint64_t *batch);
void vk_native_image_output_place(VkImage, const VkNativePlacement *);
enum {
    VK_NATIVE_OUTPUT_STORAGE, VK_NATIVE_OUTPUT_ATTACHMENT, VK_NATIVE_OUTPUT_TARGET_BOOKKEEPING,
    VK_NATIVE_OUTPUT_TRANSFER, VK_NATIVE_OUTPUT_UPLOAD, VK_NATIVE_OUTPUT_EFFECTS
};
typedef struct {
    RcRegistryPosition cuts[VK_NATIVE_OUTPUT_EFFECTS];
    uint64_t counts[VK_NATIVE_OUTPUT_EFFECTS], duplicate[VK_NATIVE_OUTPUT_EFFECTS];
    RcRegistryPosition completed;
    uint64_t completed_batch;
    int completed_full;
} VkNativeOutputTrace;
void vk_native_image_output_effect(VkImage, RcRegistryPosition, unsigned kind);
int vk_native_image_output_trace(VkImage, VkNativeOutputTrace *);

typedef struct {
    uint64_t generation, output_content_epoch;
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
// Success retains the actual pool allocation. Failure lets the caller create independent native storage.
int vk_native_pool_image_bind(const tex_t *, const VkMemSpan *, VkImage, const VkMemoryRequirements *,
                              VkNativePlacement *);

int vk_native_image_busy(VkImage image);
void vk_native_image_table_disuse(VkImage image, int disused);
void vk_native_image_init(VkImage image, VkNativeImageInit init, RcRegistryPosition at,
                          uint64_t fence, uint64_t upload);
void vk_native_image_effect(VkImage image, RcRegistryPosition at);
VkNativeImageHold *vk_native_image_acquire(VkImage image);
// Caller has selected the live image/view under the texture lock. No pixel authority is implied.
VkNativeImageHold *vk_native_image_hold_selected(VkImage image);
VkNativeImageHold *vk_native_image_hold_selected_generation(VkImage image, uint64_t *generation);
int vk_native_image_hold_matches(const VkNativeImageHold *hold, VkImage image);
void vk_native_image_retain(VkNativeImageHold *hold);
int vk_native_image_hold_retired(const VkNativeImageHold *hold);
typedef struct VkNativeRetireWatch {
    struct VkNativeRetireWatch *next, *prev;
    unsigned *retired_count;
} VkNativeRetireWatch;
// The caller retains the image through detach. The counter is changed under the native owner lock.
void vk_native_image_retire_watch(VkNativeImageHold *hold, VkNativeRetireWatch *watch, unsigned *retired_count);
void vk_native_image_retire_unwatch(VkNativeImageHold *hold, VkNativeRetireWatch *watch);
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

// Metadata for the first blocker of the original proof. This is independent of binding selection.
typedef struct {
    RcRegistryPosition writer, blocked;
    RcSourceRange affected;
    VkImage writer_image, affected_image;
    uint64_t writer_batch, block_batch;
    unsigned opcode, roles, slot;
    int record_seen, emitted, actual_same_image;
    VkNativeEffectResult reason;
} VkNativeOutputReason;
int vk_native_output_reason_read(RcInterval, RcRegistryPosition, VkNativeOutputReason *);
int vk_native_output_reason_record_needed(RcRegistryPosition);
void vk_native_output_reason_record(RcRegistryPosition, uint64_t batch, int emitted);
uint64_t vk_texture_output_observe_part(uint64_t fence);
