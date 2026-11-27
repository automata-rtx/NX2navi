#pragma once
#include "resource_core_backing.h"
typedef struct ResourceRawReadback ResourceRawReadback;

typedef enum {
    REGULAR_MIRROR_NONE, REGULAR_MIRROR_UNMAPPED, REGULAR_MIRROR_NONAFFINE, REGULAR_MIRROR_COPY_PENDING,
    REGULAR_MIRROR_HISTORY_GAP, REGULAR_MIRROR_READY,
} VkRegularMirrorOrigin;

typedef struct {
    void *owner;
    VkRegularBufferStorage storage_kind;
    VkDescriptorBufferInfo descriptor;
    uint64_t address, allocation, incarnation;
    uint64_t origin_queue, source_generation, program;
    RcInterval interval;
    RcRegistryPosition at;
    VkRegularMirrorOrigin mirror_origin;
    int ordered_result, initialized;
} VkRegularDeviceRead;

typedef enum {
    REGULAR_DEVICE_VERTEX,
    REGULAR_DEVICE_DISPATCH_INDIRECT,
    REGULAR_DEVICE_DRAW_INDIRECT,
    REGULAR_DEVICE_READONLY_STORAGE,
    REGULAR_DEVICE_COPY_SOURCE,
    REGULAR_DEVICE_COPY_DESTINATION,
    REGULAR_DEVICE_FILL,
    REGULAR_DEVICE_SHADER_STORAGE,
} VkRegularDeviceRole;

// The selected native carrier must be the one the ordinary recording has already chosen.
int vk_regular_device_read(uint64_t address, uint64_t bytes, const VkMemSpan *selected,
                           RcRegistryPosition at, VkRegularDeviceRead *);
void vk_regular_device_owner_retain(void *, VkRegularBufferStorage);
void vk_regular_device_owner_release(void *, VkRegularBufferStorage);


// Direct host projection witnesses the current original raw address and actual coherent import.
int vk_regular_raw_readback(uint64_t address, uint64_t bytes, const VkMemSpan *, ResourceRawReadback *);
