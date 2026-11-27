#pragma once
#include "resource_core_registry.h"

enum { VK_NATIVE_EFFECT_EXTENTS = 8 };

typedef struct {
    RcSourceRange range;
    VkImage image; // Advisory selected output for an exact direct image descriptor. Zero identifies a raw write.
    uint32_t slot; // One-based original storage binding slot. Zero is a non-descriptor output.
    uint64_t address, mapping;
    RcRegistryWriterKind kind;
    unsigned observed_roles;
} VkNativeEffectExtent;

enum { VK_NATIVE_EFFECT_ORIGINS = 12 };
typedef struct {
    uint64_t address, bytes;
    VkImage image;
    uint32_t slot;
    RcRegistryWriterKind kind;
    unsigned role;
} VkNativeEffectOrigin;

typedef struct {
    VkNativeEffectOrigin items[VK_NATIVE_EFFECT_ORIGINS];
    uint32_t count;
    int overflow;
} VkNativeEffectOrigins;

typedef struct {
    VkNativeEffectOrigins *origins;
    uint64_t topology;
    VkNativeEffectExtent extents[VK_NATIVE_EFFECT_EXTENTS];
    uint32_t count;
    int unknown;
    uint32_t observed_opcode;
} VkNativeEffectSet;

typedef enum {
    VK_NATIVE_EFFECT_READY, VK_NATIVE_EFFECT_UNSEALED, VK_NATIVE_EFFECT_TOPOLOGY,
    VK_NATIVE_EFFECT_UNKNOWN, VK_NATIVE_EFFECT_CONFLICT, VK_NATIVE_EFFECT_NO_EXACT_WRITER,
} VkNativeEffectResult;

uint64_t vk_native_effect_topology(void);
int vk_native_effect_topology_current(uint64_t topology);
void vk_native_effect_note(VkNativeEffectSet *, uint64_t addr, uint64_t size, VkImage image, uint32_t slot);
void vk_native_effect_note_typed(VkNativeEffectSet *, uint64_t addr, uint64_t size, VkImage image, uint32_t slot,
                                 RcRegistryWriterKind, unsigned observed_role);
void vk_native_effect_note_observed(VkNativeEffectSet *, uint64_t addr, uint64_t size,
                                    VkImage image, uint32_t slot, unsigned observed_role);
enum {
    VN_OUT_OBS_STORAGE_IMAGE = 1, VN_OUT_OBS_IMAGE = 2, VN_OUT_OBS_BUFFER = 4,
    VN_OUT_OBS_GPA = 8, VN_OUT_OBS_OPAQUE = 16,
};
void vk_native_effect_begin(uint64_t scene);
void vk_native_effect_publish(RcRegistryPosition output, const VkNativeEffectSet *);
void vk_native_effect_publish_state(RcRegistryPosition first, uint32_t count, uint32_t opcode);
void vk_native_effect_unordered(RcRegistryPosition at);
int vk_native_effect_plane_check(RcInterval, RcRegistryPosition);
const char *vk_native_effect_plane_decline(RcInterval, RcRegistryPosition);
VkNativeEffectResult vk_native_effect_writer_check(RcSourceRange target, RcRegistryPosition output,
    VkImage image, uint32_t storage_slot);
VkNativeEffectResult vk_native_effect_check(RcSourceRange target, RcRegistryPosition initialized,
    RcRegistryPosition last_output, RcRegistryPosition writer, VkImage writer_image, uint32_t writer_slot);

// Remove candidate backing ranges touched between two original reads in the same recorder.
uint64_t vk_native_effect_buffer_window(RcRegistryPosition, RcRegistryPosition, uint64_t topology,
    const RcSourceRange *ranges, uint64_t candidates);
