// Scoped, opt-in progress receipts for required readonly pool input recovery.
#pragma once
#include "resource_core_registry.h"

typedef struct {
    RcRegistryPosition read;
    uint64_t program;
    uint32_t opcode;
    int stage, set, binding;
    const char *route;
} VkPoolFallbackTrace;

extern _Thread_local const VkPoolFallbackTrace *vk_pool_fallback_trace;
void vk_pool_fallback_event(const char *step, int finished, int result, uint64_t value, uint64_t bytes, const char *gate);

#define VK_POOL_FALLBACK_EVENT(step, finished, result, value, bytes, gate) do { \
    if (vk_pool_fallback_trace) vk_pool_fallback_event(step, finished, result, value, bytes, gate); \
} while (0)
