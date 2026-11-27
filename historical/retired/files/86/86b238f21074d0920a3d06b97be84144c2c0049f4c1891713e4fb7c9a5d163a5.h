#pragma once
#include <stdint.h>

typedef enum {
    VK_FALLBACK_WRITER_SCOPE,
    VK_FALLBACK_STORAGE_PREDECESSOR,
    VK_FALLBACK_IMAGE_COPY_CUSTODY,
    VK_FALLBACK_HISTORICAL_VIEW,
    VK_FALLBACK_UNPROVEN_IMAGE_COVERAGE,
    VK_FALLBACK_KIND_COUNT
} VkFallbackKind;

typedef struct {
    VkFallbackKind kind;
    uint64_t program;
    uint32_t operation, format, width, height, depth, set, binding, cell, reason;
} VkFallbackSite;

void vk_fallback_report_note(VkFallbackSite, uint64_t scene, uint64_t ordinal);
