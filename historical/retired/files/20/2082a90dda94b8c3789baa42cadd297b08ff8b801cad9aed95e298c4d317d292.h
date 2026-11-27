#pragma once

#include "nvn_texture_pool_publication.h"
#include "vk_cpu_sample.h"
#include "vk_native_custody.h"

typedef struct VkTextureTableCut VkTextureTableCut;
typedef struct TextureImagePublication TextureImagePublication;
struct VkExec;
typedef struct {
    VkTextureSample sample;
    VkCpuSampleRead cpu;
    uint64_t registration;
    RcSourceRange authored, resolved;
    RcRegistryPosition refresh_by;
    uint8_t ordinary;
} VkTextureTableSample;
enum { VK_TEXTURE_TABLE_ABSENT = VK_CPU_SAMPLE_CANCELED + 1 };

// Authored registration only. Callers hold the texture lock and bind selected provider/view leases separately.
VkTextureTableCut *vk_texture_table_cut_locked(const dpool_t *pool_token);
void vk_texture_table_cut_release_locked(VkTextureTableCut *);
uint64_t vk_texture_table_cut_publication(const VkTextureTableCut *);
uint64_t vk_texture_table_cut_pool(const VkTextureTableCut *);
int vk_texture_table_cut_current_locked(const VkTextureTableCut *);
int vk_texture_table_changes_locked(const VkTextureTableCut *old, const VkTextureTableCut *next,
                                    void (*visit)(uint32_t, void *), void *context);
// Candidate cells include later definitions in an older cut. Resolve each cell once at the exact cut.
void vk_texture_table_members_locked(const VkTextureTableCut *, void (*visit)(uint32_t, void *), void *context);
int vk_texture_table_require_entry_locked(const VkTextureTableCut *, uint32_t cell);
int vk_texture_table_sample_locked(const VkTextureTableCut *, uint32_t cell, uint16_t expected_type,
                                    const struct VkExec *, int require_entry, VkTextureTableSample *);
uint64_t vk_texture_table_source_serial_locked(void);
int vk_texture_table_source_changes_locked(uint64_t *cursor, void (*visit)(uint64_t, void *), void *context);
int vk_texture_table_view_retired_locked(VkImage, VkNativeImageHold *);
// Transfers a captured physical-only view owner to a set already protected by the combined-set lease.
void vk_texture_publication_update_native(TextureImagePublication *, uint32_t entry, VkImage, VkNativeImageHold *);
