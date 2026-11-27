#pragma once

#include "resource_core_registry.h"
#include "texture_source.h"

typedef struct {
    RcRegistrySource source;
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
    uint32_t format, nvn_format, width, height, levels, view_base, view_levels;
    uint8_t material_path, feedback_bypassed, attachments, exact_block;
} VkCpuSampleRead;

int vk_cpu_sample_candidate_locked(int slot);
struct VkExec;
int vk_cpu_sample_feedback_disjoint_locked(int slot, const struct VkExec *);
VkTextureSampleStatus vk_cpu_sample_prepare_locked(int slot, VkTextureSample *, VkCpuSampleRead *);
int vk_cpu_sample_recordable_locked(const VkCpuSampleRead *);
void vk_cpu_sample_release_locked(VkCpuSampleRead *);
