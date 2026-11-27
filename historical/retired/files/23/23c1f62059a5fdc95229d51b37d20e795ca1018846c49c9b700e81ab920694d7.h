// Explicit preparation boundary for CPU-provided sampled textures. All calls require the texture lock.
#pragma once
#include "vk.h"
#include "resource_core_registry.h"

typedef enum {
    VK_TEXTURE_SAMPLE_READY,
    VK_TEXTURE_SAMPLE_PREPARE,
    VK_TEXTURE_SAMPLE_FALLBACK,
    VK_TEXTURE_SAMPLE_DEFERRED,
    VK_TEXTURE_SAMPLE_UNAVAILABLE
} VkTextureSampleStatus;

typedef struct {
    const VkTexImage *image;
    view_t view;
    int has_view;
} VkTextureSample;

// Query never allocates, uploads, revives an entry or changes its lifetime. A ready result remains valid only
// while the caller holds the texture lock; recording use is explicit and must precede releasing that lock.
VkTextureSampleStatus vk_texture_sample_query_locked(int id, VkTextureSample *out);
// Preparation may allocate/upload/revive. Cold eligible slots enter this path; unrelated resource classes use
// FALLBACK. Deferred work preserves the replay's existing ordered retry signal and is never published as ready.
VkTextureSampleStatus vk_texture_sample_prepare_locked(int id, VkTextureSample *out);
void vk_texture_sample_use_locked(const VkTextureSample *sample);
// Validate a retained descriptor at the current logical read position. This is a source/instance check, not a
// lifetime acquisition; the descriptor owner must already retain the expected image through its submitted use.
// Source-dependent compatibility resources retain the caller's registration, epoch and authority guards.
int vk_texture_binding_current_locked(int id, VkImage expected);
// A successful receipt permits unchanged outer guards to reuse before the returned read-phase boundary of the
// next writer or sealed declaration prefix. A zero next_write.scene means no current-source boundary. Retain the originating read position and mapping/protection
// serials when aggregating; the writer's own read phase must recheck its writable aliases.
// Positive results distinguish an exact physical binding from one whose readiness depends on guest-source
// authority. Both retain registration/lifetime guards; SOURCE needs ordered registry-write invalidation. LEGACY
// additionally requires the legacy authority epoch even within its single-operation interval.
enum { VK_TEXTURE_BINDING_DIRECT = 1, VK_TEXTURE_BINDING_SOURCE = 2, VK_TEXTURE_BINDING_LEGACY = 4 };
int vk_texture_binding_receipt_locked(int id, VkImage expected, RcRegistryPosition *next_write);
// Bindless aggregate only: requires source/schedule notifications, topology epoch races, an open-position gate,
// and native descriptor ownership. The returned actual producer edge does not authorize a source capture.
int vk_texture_binding_schedule_locked(int id, VkImage expected, RcRegistryPosition *next_read);
