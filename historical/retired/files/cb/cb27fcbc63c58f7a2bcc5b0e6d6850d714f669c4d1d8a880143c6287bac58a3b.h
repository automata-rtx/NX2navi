#pragma once

#include "resource_core_backing.h"

typedef struct MemBackingCapture MemBackingCapture;

// The ordinary guest storage map owns identity. Vulkan imports retain only its affine interval metadata.
RcBackingResult mem_backing_capture(uint64_t address, uint64_t bytes, MemBackingCapture **);
const RcInterval *mem_backing_intervals(const MemBackingCapture *, uint32_t *count);
int mem_backing_current_range(const MemBackingCapture *, uint64_t address, uint64_t bytes);
RcBackingResult mem_backing_project(uint64_t address, uint64_t bytes, RcInterval *, uint32_t capacity,
                                   uint32_t *count);
void mem_backing_release(MemBackingCapture **);
