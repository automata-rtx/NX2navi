#pragma once

#include "nvn_sampler_publication.h"

typedef struct {
    uint64_t revision;
    float lod_bias, aniso;
} VkSamplerPublicationPolicy;

typedef struct {
    uint32_t users;
    uint64_t generation, pool_id, version, policy;
} VkSamplerSetLease;

VkSamplerPublicationPolicy vk_sampler_publication_policy_locked(void);
VkSampler vk_sampler_publication_cell_locked(const NvnSamplerCell *cell, VkSamplerPublicationPolicy policy);
uint64_t vk_sampler_publication_use(TextureImagePublication *images, VkSamplerSetLease *lease, int sealed_images);

int vk_sampler_publication_trace(void);
