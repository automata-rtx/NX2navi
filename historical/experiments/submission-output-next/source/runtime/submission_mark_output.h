#pragma once

// One lifetime of private GPU mark storage, from zeroing through natural harvest.
// All issued consumers count, including dispatches and operations outside the selected windows.
typedef struct {
    uint32_t selected, windows, by_window[2], eligible;
    uint64_t issued, guest, scene, op;
} SubmissionMarkScope;

typedef struct {
    uint64_t address, bytes, mapping, native_generation;
    unsigned format, view_type, aspect, first_level, levels, first_layer, layers, gpu_only;
} SubmissionMarkIdentity;

typedef struct {
    SubmissionMarkScope scope;
    uint64_t id, generation, started;
    uint32_t events, identities;
    unsigned kind, valid;
} SubmissionMarkHarvest;

enum { SUB_MARK_SET = 1, SUB_MARK_ROOT };
void submission_mark_issue(SubmissionMarkScope *, RcRegistryPosition, uint64_t fence, unsigned kind, int graphics);
SubmissionMarkHarvest submission_mark_harvest_begin(SubmissionMarkScope *, unsigned kind, uint64_t generation, int valid);
void submission_mark_harvest_end(const SubmissionMarkHarvest *);
void submission_mark_hit(SubmissionMarkHarvest *, unsigned cell, unsigned family, VkImage,
                         const SubmissionMarkIdentity *);
void submission_mark_indirect_identity_locked(SubmissionMarkIdentity *, const VkTextureTableCut *, unsigned cell,
                                              VkImage, const VkTextureTableViewHold *);
void submission_mark_set_apply_locked(SubmissionMarkHarvest *, const VkTextureTableCut *,
                                     const TextureImagePublication *, uint32_t kinds, const uint32_t *);
