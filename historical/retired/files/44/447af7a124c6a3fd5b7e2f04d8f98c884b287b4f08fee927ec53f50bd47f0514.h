#pragma once

#include "nvn_obj.h"
#include "vk.h"

typedef struct {
    uint64_t incarnation, registrations, global_registrations, unknown_registrations;
    uint32_t births, finalized, pending, declared_slots, overflow;
} SamplerPoolOriginObservation;

typedef struct {
    VkShaderStageFlags stage;
    uint32_t bytes, artifact;
    uint8_t digest[32];
} SamplerPoolModuleObservation;

int sampler_pool_observer_on(void);
SamplerPoolOriginObservation sampler_pool_observer_origin(const dpool_t *pool);
SamplerPoolModuleObservation sampler_pool_observer_pipeline_module(VkPipeline pipeline);
int sampler_pool_observer_dump_module(const SamplerPoolModuleObservation *, char hex_digest[65]);
