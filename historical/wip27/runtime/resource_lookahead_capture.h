#ifndef RESOURCE_LOOKAHEAD_CAPTURE_H
#define RESOURCE_LOOKAHEAD_CAPTURE_H

#include "vk.h"
#include "resource_core_registry.h"

int vk_lookahead_capture_on(void);
void vk_lookahead_module(VkShaderModule, const VkShaderModuleCreateInfo *);
void vk_lookahead_pipeline(VkPipeline, const VkPipelineShaderStageCreateInfo *, uint32_t);
void vk_lookahead_link(VkPipeline, const VkPipeline *, uint32_t);
void vk_lookahead_image_birth(VkImage);
void vk_lookahead_image_write(VkImage, uint64_t, uint64_t, uint32_t, RcRegistryPosition);
uint32_t vk_lookahead_slot_class_locked(int, VkImage, uint64_t *, uint64_t *);
void vk_lookahead_finish(void);

#endif
