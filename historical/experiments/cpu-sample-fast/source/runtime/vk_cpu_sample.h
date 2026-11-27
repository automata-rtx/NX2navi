#pragma once

#include "resource_core_registry.h"
#include "texture_source.h"

typedef struct {
    RcRegistrySource source;
    struct VkCpuSampleRetryHold *retry_hold;
    RcRegistryReadVersion version;
    RcRegistryPosition position;
    TextureSourceStamp observation, cutoff;
    VkImage image;
    VkImageView view;
    VkBuffer backing_buffer;
    uint64_t backing_offset;
    uint64_t address, size, block, registration, serial, mapping, protection;
    uint64_t instance, upload, scope;
    int slot;
    uint32_t format, nvn_format, width, height, depth, levels, layers;
    uint32_t view_base, view_levels, view_layer, view_layers;
    uint8_t material_path, feedback_bypassed, attachments, exact_block;
    uint8_t segmented, volume;
    uint8_t astc_policy, astc_width, astc_height, astc_srgb, conversion, replayed;
    VkTexImage exact_image;
} VkCpuSampleRead;

int vk_cpu_sample_candidate_locked(int slot);
static inline int vk_cpu_sample_direct_type(uint16_t type) { return type == 3 || type == (3 | 0x100) || type == 4; }

enum { VK_VOLUME_COMPAT, VK_VOLUME_CPU, VK_VOLUME_NATIVE, VK_VOLUME_DERIVED };
typedef struct {
    RcRegistryPosition produced;
    uint64_t serial, owner, input, bytes, writer, revision;
    uint32_t layer, nvn_format;
    uint8_t kind, mirrored, gpu_owned, bound;
} VkTextureVolumeOrigin;

VkTextureVolumeOrigin vk_texture_volume_bind_locked(const VkTexImage *source, const VkTexImage *selected,
                                                    uint32_t layer, int retain);
struct VkExec;
// A positive feedback selection supplies the same locked lookup to preparation. A selection containing
// no entry is valid: both maps were consulted. The object never owns or retains a texture.
struct Tex;
typedef struct {
    struct Tex *entry, *alias;
    uint64_t membership;
    int slot;
    uint16_t type;
} VkCpuSampleSelection;

int vk_cpu_sample_feedback_select_locked(int slot, uint16_t type, const struct VkExec *, VkCpuSampleSelection *);
int vk_cpu_sample_feedback_reuse_locked(int slot, uint16_t type, const struct VkExec *, const VkCpuSampleSelection *);
int vk_cpu_sample_feedback_disjoint_locked(int slot, uint16_t type, const struct VkExec *);
int vk_cpu_sample_registration_ineligible_locked(int slot);
void vk_cpu_sample_note_converted_locked(int slot, const VkTexImage *, VkImage, VkImageView, VkImageViewType,
                                         const view_t *);
// Stored outside the shared texture sample status enum because only a direct original read can cancel.
enum { VK_CPU_SAMPLE_CANCELED = VK_TEXTURE_SAMPLE_UNAVAILABLE + 1 };
int vk_cpu_sample_prepare_locked(int slot, VkTextureSample *, VkCpuSampleRead *);
int vk_cpu_sample_prepare_selected_locked(int slot, const VkCpuSampleSelection *, VkTextureSample *,
                                          VkCpuSampleRead *);
void vk_exec_cpu_sample_retry_end(struct VkExec *);
// Each element begins with its read receipt. The texture lock must cover the entire span.
int vk_cpu_sample_recordable_span_locked(const void *reads, uint32_t count, size_t stride);
int vk_cpu_sample_retry_pin_locked(VkCpuSampleRead *);
int vk_cpu_sample_retry_record_locked(const VkCpuSampleRead *);
void vk_cpu_sample_release_locked(VkCpuSampleRead *);
