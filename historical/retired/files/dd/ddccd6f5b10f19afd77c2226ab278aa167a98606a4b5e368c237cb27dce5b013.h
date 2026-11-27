#pragma once

typedef struct {
    uint64_t material;
    uintptr_t provider;
    uint32_t format, provider_format, recipe_format;
    unsigned target_encoding;
} FocusedMaterial;

FocusedMaterial focused_material_info(const tex_t *texture, VkImage image);
