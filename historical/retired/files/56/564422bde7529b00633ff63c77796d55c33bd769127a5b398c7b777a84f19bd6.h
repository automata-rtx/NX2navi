#pragma once

#include "nvn_texture_pool_publication.h"
#include "vk_cpu_sample.h"
#include "vk_native_custody.h"

typedef struct VkTextureTableCut VkTextureTableCut;
typedef struct VkTextureTableViewHold VkTextureTableViewHold;
typedef struct TextureImagePublication TextureImagePublication;
typedef struct {
    VkTexImage image;
    uintptr_t winner;
} VkTextureTableNativeProof;
typedef struct {
    uint64_t topology;
    int mapped;
} VkTextureTableNativeMapping;
struct VkExec;
typedef struct {
    VkTextureSample sample;
    uint64_t registration, serial, chosen_mapping;
    RcSourceRange authored, resolved;
    RcRegistryPosition refresh_by;
    uintptr_t exact_native;
    uint32_t format, target, admission;
    uint8_t ordinary, cold, outcome, gpu, reusable;
} VkTextureTableSample;

enum {
    VK_TEXTURE_TABLE_MATERIAL, VK_TEXTURE_TABLE_UNREGISTERED, VK_TEXTURE_TABLE_UNSUPPORTED,
    VK_TEXTURE_TABLE_UNMAPPED, VK_TEXTURE_TABLE_DISUSED, VK_TEXTURE_TABLE_BUDGET,
    VK_TEXTURE_TABLE_NATIVE_MISSING, VK_TEXTURE_TABLE_MISSING_VIEW, VK_TEXTURE_TABLE_WRONG_KIND,
    VK_TEXTURE_TABLE_NO_HOLD, VK_TEXTURE_TABLE_WAIT_TURN, VK_TEXTURE_TABLE_UPLOAD_RETRY, VK_TEXTURE_TABLE_CAPACITY,
    VK_TEXTURE_TABLE_HISTORY_UNAVAILABLE,
};

// Authored registration only. Callers hold the texture lock and bind selected provider/view leases separately.
VkTextureTableCut *vk_texture_table_cut_locked(const dpool_t *pool_token);
void vk_texture_table_cut_release_locked(VkTextureTableCut *);
void vk_texture_table_cut_retain_locked(VkTextureTableCut *);
uint64_t vk_texture_table_cut_publication(const VkTextureTableCut *);
uint64_t vk_texture_table_cut_pool(const VkTextureTableCut *);
int vk_texture_table_cut_current_locked(const VkTextureTableCut *);
int vk_texture_table_changes_locked(const VkTextureTableCut *old, const VkTextureTableCut *next,
                                    void (*visit)(uint32_t, void *), void *context);
int vk_texture_table_live_changes_locked(const VkTextureTableCut *, void (*visit)(uint32_t, void *), void *context);
// Candidate cells include later definitions in an older cut. Resolve each cell once at the exact cut.
void vk_texture_table_members_locked(const VkTextureTableCut *, void (*visit)(uint32_t, void *), void *context);
int vk_texture_table_sample_locked(const VkTextureTableCut *, uint32_t cell, uint64_t creation_deadline, uint64_t refused_registration,
                                    VkTextureTableSample *);
int vk_texture_table_native_capture_locked(const VkTextureTableCut *, uint32_t cell, VkImage, uintptr_t winner,
                                           VkTextureTableNativeProof *);
int vk_texture_table_native_mapping_locked(const VkTextureTableCut *, uint32_t cell, VkTextureTableNativeMapping *);
int vk_texture_table_native_current_locked(const VkTextureTableCut *, uint32_t cell, const VkTextureTableNativeProof *,
                                           const VkTextureTableViewHold *);
int vk_texture_table_prefix_view_locked(const VkTextureTableCut *, uint32_t cell, uint64_t registration,
                                       VkImage, const VkTextureTableViewHold *);
uint64_t vk_texture_table_source_serial_locked(void);
int vk_texture_table_source_changes_locked(uint64_t *cursor, void (*visit)(uint64_t, void *), void *context);
VkTextureTableViewHold *vk_texture_table_view_hold_locked(VkImage);
void vk_texture_table_view_hold_retain(VkTextureTableViewHold *);
void vk_texture_table_view_hold_release(VkTextureTableViewHold *);
// The caller holds the texture lock across the selected view update.
void vk_texture_table_view_hold_release_locked(VkTextureTableViewHold *);
int vk_texture_table_view_retired_locked(VkTextureTableViewHold *);
int vk_texture_table_view_indirect_ready(const VkTextureTableViewHold *, VkImage, uint64_t upload_submitted);
void vk_texture_table_apply_indirect_mark_locked(const VkTextureTableCut *, uint32_t cell, VkImage,
                                                 const VkTextureTableViewHold *);
void vk_texture_table_apply_marks_locked(const VkTextureTableCut *, const TextureImagePublication *,
                                         uint32_t kinds, const uint32_t *marks);
// The desired named projection owns the exact selected view while the descriptor set acquires its own use.
void vk_texture_publication_update_table(TextureImagePublication *, uint32_t entry, VkImage, const VkTextureTableViewHold *);
