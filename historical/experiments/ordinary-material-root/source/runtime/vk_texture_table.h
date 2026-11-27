#pragma once

#include "nvn_texture_pool_publication.h"
#include "vk_cpu_sample.h"
#include "vk_native_custody.h"

typedef struct VkTextureTableCut VkTextureTableCut;
typedef struct VkTextureTableViewHold VkTextureTableViewHold;
typedef struct TextureImagePublication TextureImagePublication;
struct VkExec;
struct Tex;
enum { VK_TABLE_SELECTION_NONE, VK_TABLE_SELECTION_NATIVE, VK_TABLE_SELECTION_FINALIZED_EMPTY,
       VK_TABLE_SELECTION_DISUSED, VK_TABLE_SELECTION_UNMAPPED, VK_TABLE_SELECTION_ORDINARY };
typedef struct {
    uint64_t serial;
    const struct Tex *resident;
    uint64_t source_bytes;
    uint8_t kind;
} VkTableSelection;
// Scratch for a single exact-address visit under the texture lock. Each member still owns its
// registration and its installed views independently.
typedef struct {
    const tex_t *descriptor;
    struct Tex *resident;
    const VkNativeImageHold *owner;
    VkImage image;
    uint64_t topology, generation, refresh_serial;
    uint32_t shared;
    uint8_t finalized;
} VkTextureTableAddressBatch;
typedef struct {
    nvn_texdesc descriptor;
    RcSourceRange authored, resolved;
    const struct Tex *resident;
    const VkNativeImageHold *owner;
    VkImage image;
    VkNativePlacement placement;
    uint64_t generation, topology;
    uint8_t finalized, has_layout, layout[8];
} VkTableNativeGroupKey;
typedef struct {
    VkTextureSample sample;
    VkTableSelection selection;
    uint64_t registration, serial, chosen_mapping;
    RcSourceRange authored, resolved;
    RcRegistryPosition refresh_by;
    uint32_t format, target, admission;
    uint8_t ordinary, cold, outcome, gpu, reusable, compatibility_window, operation_only;
} VkTextureTableSample;

enum {
    VK_TABLE_NATIVE_ACCEPTED, VK_TABLE_NATIVE_DIRTY, VK_TABLE_NATIVE_REGISTRATION,
    VK_TABLE_NATIVE_VIEW, VK_TABLE_NATIVE_BACKING, VK_TABLE_NATIVE_WINNER,
    VK_TABLE_NATIVE_RANGE, VK_TABLE_NATIVE_STATE, VK_TABLE_NATIVE_CUSTODY,
    VK_TABLE_NATIVE_RESIDENT, VK_TABLE_NATIVE_ORDER, VK_TABLE_NATIVE_FEEDBACK,
    VK_TABLE_NATIVE_RESULTS,
};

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
enum { VT_ORD_SCOPE, VT_ORD_REGISTRATION, VT_ORD_WINNER, VT_ORD_LIFETIME, VT_ORD_BYTES,
       VT_ORD_PERMISSION, VT_ORD_SCHEDULE, VT_ORD_RACE, VT_ORD_ACCEPT_GLOBAL,
       VT_ORD_ACCEPT_RANGE, VT_ORD_RESULT_COUNT };
int vk_texture_table_ordinary_receipt_mode(void);
int vk_texture_table_ordinary_read_locked(const VkTextureTableCut *, uint32_t cell, uint64_t registration,
    VkTableSelection *, RcSourceRange, VkImage, const VkTextureTableViewHold *, RcRegistryPosition *, int shadow);
int vk_texture_table_changes_locked(const VkTextureTableCut *old, const VkTextureTableCut *next,
                                    void (*visit)(uint32_t, void *), void *context);
int vk_texture_table_live_changes_locked(const VkTextureTableCut *, void (*visit)(uint32_t, void *), void *context);
// Candidate cells include later definitions in an older cut. Resolve each cell once at the exact cut.
void vk_texture_table_members_locked(const VkTextureTableCut *, void (*visit)(uint32_t, void *), void *context);
int vk_texture_table_sample_locked(const VkTextureTableCut *, uint32_t cell, uint64_t creation_deadline, uint64_t refused_registration,
                                    VkTextureTableSample *);
int vk_texture_table_prefix_view_locked(const VkTextureTableCut *, uint32_t cell, uint64_t registration,
                                       VkImage, const VkTextureTableViewHold *);
int vk_texture_table_selection_unchanged_locked(const VkTextureTableCut *, uint32_t cell,
        uint64_t registration, VkTableSelection, RcSourceRange resolved, VkImage, const VkTextureTableViewHold *,
        VkTextureTableAddressBatch *, uint64_t *refreshed_serial, unsigned *refusal);
int vk_texture_table_native_group_key_locked(const VkTextureTableCut *, uint32_t cell, uint64_t registration,
        VkTableSelection, RcSourceRange authored, RcSourceRange resolved, VkImage, const VkTextureTableViewHold *,
        VkTableNativeGroupKey *);
int vk_texture_table_native_group_key_equal(const VkTableNativeGroupKey *, const VkTableNativeGroupKey *);
int vk_texture_table_native_group_prove_locked(const VkTextureTableCut *, uint32_t cell, uint64_t registration,
        const VkTableNativeGroupKey *, uint64_t topology, uint64_t *serial);
void vk_texture_source_read_counts_locked(uint64_t *reads, uint64_t *reused);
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
