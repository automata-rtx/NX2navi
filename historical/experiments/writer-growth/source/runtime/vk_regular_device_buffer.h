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
    RcRegistryGraphicsStamp origin;
    uint64_t source_generation, program;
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
    REGULAR_DEVICE_UNIFORM,
    REGULAR_DEVICE_INDEX,
    REGULAR_DEVICE_MESH_COUNT,
    REGULAR_DEVICE_ROLE_COUNT,
} VkRegularDeviceRole;

// The selected native carrier must be the one the ordinary recording has already chosen.
int vk_regular_device_read(uint64_t address, uint64_t bytes, const VkMemSpan *selected,
                           RcRegistryPosition at, VkRegularDeviceRead *);
int vk_regular_device_bind_input(uint64_t address, uint64_t bytes, const VkMemSpan *selected,
                                 RcRegistryPosition at, VkRegularDeviceRead *);
void vk_regular_device_owner_retain(void *, VkRegularBufferStorage);
void vk_regular_device_owner_release(void *, VkRegularBufferStorage);


// Direct host projection witnesses the current original raw address and actual coherent import.
int vk_regular_raw_readback(uint64_t address, uint64_t bytes, const VkMemSpan *, ResourceRawReadback *);


// An inline sub-range update can retain the exact synchronized mirror that the following
// original uniform binding already names. The receipt does not project that mirror to raw bytes.
typedef struct {
    VkRegularDeviceRead carrier;
    RcRegistryPosition output;
    uint64_t mapping_cutoff, command, part;
    int memory_class;
} VkRegularInlineUpdate;

uint64_t vk_regular_buffer_current_part(uint64_t fence);
int vk_regular_inline_uniform_read(const VkRegularInlineUpdate *, uint64_t address, uint64_t bytes,
                                   uint64_t alignment, RcRegistryPosition, VkRegularDeviceRead *);
