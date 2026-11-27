#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvn_hmap.h"

#define ROUTE_STAGE(...) ((void)0)
#define VK_NULL_HANDLE 0
#define VK_POOL_TEX 128
#define VK_POOL_KINDS 4
#define POOL_SETS 2
typedef uint64_t VkImage, VkImageView;
typedef struct {
    VkImage image;
    uint32_t format, type, aspect, level0, levels, layer0, layers, swz;
} ViewKey;
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { uint64_t backing, offset, size; } RcSourceRange;
typedef struct { unsigned id, publication; } VkTextureTableCut;
typedef struct { unsigned refs, retired; } VkTextureTableViewHold;
typedef struct { uint8_t at[VK_POOL_TEX]; uint64_t deadline[VK_POOL_TEX]; } VkPoolFrontier;
typedef struct { unsigned dummy; } TextureTableWatch;
typedef struct NamedTableBase NamedTableBase;

static struct {
    uint64_t proof_captures, proof_setup_ns, proof_capture_ns, proof_epoch_retries;
} table_reuse_census;
static VkTextureTableCut installed = {3, 21}, changed = {3, 22}, lost = {3, 25}, other_pool = {4, 21};
static RcRegistryPosition position = {5, 100};
static uint32_t texture_epoch = 7;
static uint64_t proof_serial = 8;
static int race;
static struct { VkImage image[VK_POOL_TEX * VK_POOL_KINDS]; VkImageView view[VK_POOL_TEX * VK_POOL_KINDS]; } PL;

static void vk_texture_table_view_hold_retain(VkTextureTableViewHold *hold) {
    assert(hold->refs);
    ++hold->refs;
}
static void vk_texture_table_view_hold_release(VkTextureTableViewHold *hold) { assert(hold->refs--); }
static int vk_texture_table_view_retired_locked(const VkTextureTableViewHold *hold) { return hold->retired; }
static int named_table_delta_trace_on(void) { return 1; }
static int table_reuse_census_on(void) { return 1; }
static uint64_t kern_now_ns(void) { static uint64_t now; return ++now; }
static uint32_t vk_texture_epoch(void) { return texture_epoch; }
static uint64_t vk_texture_table_cut_pool(const VkTextureTableCut *cut) { return cut->id; }
static int vk_texture_table_changes_locked(const VkTextureTableCut *old, const VkTextureTableCut *next,
                                            void (*visit)(uint32_t, void *), void *context) {
    if (old->id != next->id || old->publication + 1 != next->publication) return 0;
    visit(2, context);
    return 1;
}
static void table_reuse_mark(uint32_t id, void *opaque) {
    uint64_t *dirty = opaque;
    dirty[id / 64] |= UINT64_C(1) << (id % 64);
}
static uint64_t mem_mapping_serial(void) { return proof_serial; }
static uint64_t mem_protection_serial(void) { return proof_serial; }
static uint64_t vk_mem_dependency_serial(void) { return proof_serial; }
static void *rc_registry_runtime(void) { return NULL; }
static uint64_t rc_registry_authority_epoch(void *registry) { (void)registry; return proof_serial; }
static RcRegistryPosition vk_exec_resource_position(void) { return position; }
static void named_table_watch_refresh(RcRegistryPosition);
static VkImageView named_table_default(uint32_t kind) { return 900 + kind; }
static int rt_knob(const char *key, const char *fallback) { (void)key; return *fallback == '1'; }
static void rt_log(const char *format, ...) { (void)format; }
static void rt_fatal(const char *text) { fputs(text, stderr); abort(); }
static unsigned prefix_validations[VK_POOL_TEX];
static int vk_texture_table_prefix_view_locked(const VkTextureTableCut *cut, uint32_t id, uint64_t registration,
        VkImage image, const VkTextureTableViewHold *hold) {
    (void)cut; (void)registration; (void)image; (void)hold;
    ++prefix_validations[id];
    return id == 6;
}

static unsigned key_reads;
static const nvn_hmap *view_key_map;
static void *fixture_map_get(const nvn_hmap *map, const void *key) {
    key_reads += map == view_key_map;
    return nvn_hm_get(map, key);
}
#define nvn_hm_get fixture_map_get
typedef struct {
    VkImage image;
    VkImageView view;
    VkTextureTableViewHold *hold;
} TextureTableView;

typedef struct {
    uint32_t id;
    uint64_t registration;
    RcSourceRange authored, resolved;
    RcRegistryPosition refresh_by;
    TextureTableView views[VK_POOL_KINDS];
    uint8_t resolved_view, retry, cold, reusable;
    uint32_t history_standins, history_format;
} TextureTableCell;

typedef struct {
    RcSourceRange authored, resolved;
    RcRegistryPosition refresh_by;
    uint64_t registration;
    uint32_t id, first_view, view_count;
    uint8_t retry, reusable;
} NamedTableBaseCell;

typedef struct {
    TextureTableView selected;
    uint32_t kind;
} NamedTableBaseView;

struct NamedTableBase {
    NamedTableBaseCell *cells;
    NamedTableBaseView *views;
    uint16_t *by_cell;
    uint64_t epoch, capture_ns;
    uint32_t refs, ncells, nviews, kinds;
    uint8_t trace_prefix, measure_prefix, proof_mode;
};

struct TextureTableRefresh {
    VkTextureTableCut *cut;
    TextureTableCell *cells;
    NamedTableBase *base;
    RcRegistryPosition position;
    uint32_t count, kinds, cold, failed_cell;
    uint64_t frame, plan_ns;
    uint64_t creation_deadline;
    uint64_t prefix_sample_ns, resolve_sample_ns;
    uint32_t prefix_all, prefix_partial, prefix_miss, prefix_samples, prefix_views, native_hold_calls;
    uint64_t prefix_capture_ns;
    uint8_t full, changed, wait_turn, failure, replay;
};

static struct {
    VkTextureTableCut *cut;
    TextureTableWatch watch;
    VkPoolFrontier frontier;
    RcRegistryPosition position;
    NamedTableBase *frozen;
    uint64_t projection_epoch;
    uint64_t sequence, set_sequence[POOL_SETS], physical_generation, set_generation[POOL_SETS];
    uint32_t kinds, epoch, live, backlog, retries;
    uint32_t native_by_kind[VK_POOL_KINDS];
    uint64_t sampled_retry_frame;
    uint8_t retry[VK_POOL_TEX];
    uint8_t reusable[VK_POOL_TEX];
    uint64_t pending[(VK_POOL_TEX + 63) / 64];
    uint64_t dirty[(VK_POOL_TEX + 63) / 64];
    uint64_t registrations[VK_POOL_TEX];
    RcSourceRange authored[VK_POOL_TEX], resolved[VK_POOL_TEX];
    VkTextureTableViewHold *holds[VK_POOL_TEX * VK_POOL_KINDS];
    int installed;
} named_table;


static void named_table_base_release(NamedTableBase *base) {
    if (!base || __atomic_sub_fetch(&base->refs, 1, __ATOMIC_ACQ_REL)) return;
    for (uint32_t i = 0; i < base->nviews; ++i) vk_texture_table_view_hold_release(base->views[i].selected.hold);
    free(base->by_cell);
    free(base->views);
    free(base->cells);
    free(base);
}


static int named_table_prefix_forward(RcRegistryPosition position) {
    return named_table.installed && named_table.epoch == vk_texture_epoch() &&
        position.scene == named_table.position.scene && position.ordinal >= named_table.position.ordinal;
}

static int named_table_prefix_changes(const VkTextureTableCut *cut, uint64_t *dirty) {
    for (uint32_t word = 0; word < (VK_POOL_TEX + 63) / 64; ++word)
        dirty[word] = named_table.dirty[word] | named_table.pending[word];
    return cut == named_table.cut || vk_texture_table_changes_locked(named_table.cut, cut, table_reuse_mark, dirty);
}

typedef struct {
    uint64_t mapping, protection, bytes, authority;
} NamedTableProofEpoch;

static NamedTableProofEpoch named_table_proof_epoch(void) {
    return (NamedTableProofEpoch){mem_mapping_serial(), mem_protection_serial(),
        vk_mem_dependency_serial(), rc_registry_authority_epoch(rc_registry_runtime())};
}

static int named_table_proof_epoch_current(NamedTableProofEpoch before) {
    const NamedTableProofEpoch now = named_table_proof_epoch();
    return before.mapping && before.protection && before.bytes && before.authority &&
        now.mapping == before.mapping && now.protection == before.protection &&
        now.bytes == before.bytes && now.authority == before.authority;
}

static NamedTableBase *named_table_base_capture_impl(const VkTextureTableCut *prefix, int proof_mode) {
    ROUTE_STAGE(route_capture, ROUTE_NAMED_CAPTURE);
    if (prefix && (!named_table.installed ||
        vk_texture_table_cut_pool(prefix) != vk_texture_table_cut_pool(named_table.cut))) return NULL;
    NamedTableBase *base = prefix ? NULL : named_table.frozen;
    if (!base) {
        const int measure = prefix && named_table_delta_trace_on();
        const uint64_t capture_start = measure ? kern_now_ns() : 0;
        const int census = proof_mode && table_reuse_census_on();
        const uint64_t proof_started = census ? kern_now_ns() : 0;
        uint64_t dirty[(VK_POOL_TEX + 63) / 64];
        const RcRegistryPosition at = proof_mode ? vk_exec_resource_position() : (RcRegistryPosition){0};
        proof_mode = named_table_prefix_forward(at) ? proof_mode : 0;
        const NamedTableProofEpoch proof_epoch = proof_mode ? named_table_proof_epoch() : (NamedTableProofEpoch){0};
        if (proof_mode) {
            named_table_watch_refresh(at);
            if (!named_table_prefix_changes(prefix, dirty)) proof_mode = 0;
        }
        if (census) {
            ++table_reuse_census.proof_captures;
            table_reuse_census.proof_setup_ns += kern_now_ns() - proof_started;
        }
        base = calloc(1, sizeof *base);
        if (!base) rt_fatal("vk: retaining named texture table projection");
        base->refs = 1;
        base->epoch = named_table.projection_epoch;
        base->kinds = named_table.kinds;
        base->measure_prefix = measure;
        base->proof_mode = (uint8_t)proof_mode;
        if (prefix && rt_knob("TEXTURE_TABLE_PREFIX_INDEX", "1")) {
            _Static_assert(VK_POOL_TEX <= UINT16_MAX, "named prefix index capacity");
            base->by_cell = calloc(VK_POOL_TEX, sizeof *base->by_cell);
            if (base->by_cell) base->trace_prefix = rt_knob("TEXTURE_TABLE_TRACE", "0") != 0;
        }
        uint32_t views = 0;
        for (uint32_t kind = 0; kind < VK_POOL_KINDS; ++kind) views += named_table.native_by_kind[kind];
        if (named_table.live) base->cells = calloc(named_table.live, sizeof *base->cells);
        if (views) base->views = calloc(views, sizeof *base->views);
        if ((named_table.live && !base->cells) || (views && !base->views))
            rt_fatal("vk: retaining named texture table members");
        for (uint32_t id = 0; id < VK_POOL_TEX; ++id) {
            if (!named_table.registrations[id]) continue;
            NamedTableBaseCell *cell = &base->cells[base->ncells++];
            *cell = (NamedTableBaseCell){.id = id, .registration = named_table.registrations[id],
                .authored = named_table.authored[id], .resolved = named_table.resolved[id],
                .retry = named_table.retry[id], .first_view = base->nviews,
                .reusable = named_table.reusable[id]};
            if (named_table.frontier.at[id])
                cell->refresh_by = (RcRegistryPosition){named_table.position.scene, named_table.frontier.deadline[id]};
            if (prefix) {
                cell->reusable = proof_mode && cell->reusable &&
                    !(dirty[id / 64] & (UINT64_C(1) << (id % 64)));
                for (uint32_t pending = named_table.kinds; cell->reusable && pending; pending &= pending - 1) {
                    uint32_t kind = (uint32_t)__builtin_ctz(pending);
                    uint32_t entry = kind * VK_POOL_TEX + id;
                    if (PL.image[entry] && (!named_table.holds[entry] ||
                            vk_texture_table_view_retired_locked(named_table.holds[entry]))) cell->reusable = 0;
                }
            }
            VkImage checked_image = VK_NULL_HANDLE;
            VkTextureTableViewHold *checked_hold = NULL;
            int checked_valid = 0;
            for (uint32_t pending = named_table.kinds; pending; pending &= pending - 1) {
                uint32_t kind = (uint32_t)__builtin_ctz(pending);
                uint32_t entry = kind * VK_POOL_TEX + id;
                VkImage image = PL.image[entry];
                VkTextureTableViewHold *hold = named_table.holds[entry];
                if (!image || !hold) continue;
                if (prefix && !(cell->reusable && proof_mode == 2)) {
                    // Different typed views can name the same retained material and physical image.
                    if (image != checked_image || hold != checked_hold) {
                        checked_valid = vk_texture_table_prefix_view_locked(prefix, id, cell->registration, image, hold);
                        checked_image = image;
                        checked_hold = hold;
                    }
                    if (!checked_valid) continue;
                }
                if (base->nviews == views) rt_fatal("vk: inconsistent named texture table view count");
                NamedTableBaseView *view = &base->views[base->nviews++];
                *view = (NamedTableBaseView){{image, PL.view[entry], hold}, kind};
                vk_texture_table_view_hold_retain(hold);
                cell->view_count++;
            }
            if (prefix && !cell->view_count && !cell->reusable) base->ncells--;
            else if (base->by_cell) base->by_cell[id] = (uint16_t)base->ncells;
        }
        if (prefix) {
            if (census) table_reuse_census.proof_capture_ns += kern_now_ns() - proof_started;
            if (proof_mode && !named_table_proof_epoch_current(proof_epoch)) {
                if (census) ++table_reuse_census.proof_epoch_retries;
                named_table_base_release(base);
                return named_table_base_capture_impl(prefix, 0);
            }
            if (measure) base->capture_ns = kern_now_ns() - capture_start;
            if (base->ncells) return base;
            named_table_base_release(base);
            return NULL;
        }
        named_table.frozen = base;
    }
    __atomic_add_fetch(&base->refs, 1, __ATOMIC_RELAXED);
    return base;
}


static const NamedTableBaseCell *named_table_prefix_cell(const NamedTableBase *base, uint32_t id) {
    if (base->by_cell) {
        uint16_t index = base->by_cell[id];
        return index ? &base->cells[index - 1] : NULL;
    }
    uint32_t lo = 0, hi = base->ncells;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (base->cells[mid].id < id) lo = mid + 1;
        else hi = mid;
    }
    if (lo == base->ncells || base->cells[lo].id != id) return NULL;
    return &base->cells[lo];
}

static uint32_t named_table_apply_prefix(const NamedTableBase *base, const NamedTableBaseCell *old,
                                        RcRegistryPosition at, uint32_t kinds, TextureTableCell *cell,
                                        uint32_t proved_kinds, int carry) {
    if (!old) return 0;
    uint32_t retained = 0;
    for (uint32_t i = 0; i < old->view_count; i++) {
        const NamedTableBaseView *view = &base->views[old->first_view + i];
        if (!(kinds & (1u << view->kind))) continue;
        TextureTableView *current = &cell->views[view->kind];
        *current = view->selected;
        vk_texture_table_view_hold_retain(current->hold);
        retained |= 1u << view->kind;
    }
    for (uint32_t pending = proved_kinds & ~retained; pending; pending &= pending - 1) {
        uint32_t kind = (uint32_t)__builtin_ctz(pending);
        cell->views[kind].view = named_table_default(kind);
    }
    retained |= proved_kinds;
    if (!retained) return 0;
    cell->registration = old->registration;
    cell->authored = old->authored;
    cell->resolved = old->resolved;
    if (carry && retained == kinds) {
        cell->reusable = 1;
        cell->refresh_by = old->refresh_by;
    } else if (at.ordinal < UINT64_MAX) {
        cell->refresh_by = (RcRegistryPosition){at.scene, at.ordinal + 1};
    }
    if (base->by_cell ? base->trace_prefix : rt_knob("TEXTURE_TABLE_TRACE", "0"))
        rt_log("resource-core texture-table prefix-retained cell=%u registration=%llu scene=%llu ordinal=%llu",
               cell->id, (unsigned long long)cell->registration,
               (unsigned long long)at.scene, (unsigned long long)at.ordinal);
    return retained;
}


typedef struct ViewNode { struct ViewNode *next, *prev; ViewKey k; VkImageView view; } ViewNode;
static nvn_hmap view_of;                 // ViewKey -> ViewNode
static nvn_hmap views_by_image;          // VkImage -> its first ViewNode

static ViewNode *view_cache_lookup(const ViewKey *key, const ViewNode *near) {
    if (near && near->k.image == key->image) {
        // A named cell frequently asks for two adjacent cached views of this image under one lock.
        if (near->prev && !memcmp(&near->prev->k, key, sizeof *key)) return near->prev;
        if (near->next && !memcmp(&near->next->k, key, sizeof *key)) return near->next;
    }
    return nvn_hm_get(&view_of, key);
}

static ViewNode *view_cache_insert(ViewKey key, VkImageView view) {
    ViewNode *node = malloc(sizeof *node);
    if (!node) rt_fatal("vk: out of memory");
    ViewNode *head = nvn_hm_get(&views_by_image, &key.image);
    *node = (ViewNode){.next = head, .k = key, .view = view};
    if (head) head->prev = node;
    nvn_hm_put(&views_by_image, &key.image, node);
    nvn_hm_put(&view_of, &key, node);
    return node;
}


#undef nvn_hm_get

static void named_table_watch_refresh(RcRegistryPosition at) {
    for (uint32_t id = 0; id < VK_POOL_TEX; ++id)
        if (named_table.frontier.at[id] && named_table.frontier.deadline[id] <= at.ordinal)
            table_reuse_mark(id, named_table.dirty);
    if (race) ++proof_serial;
}

static int has(const NamedTableBase *base, uint32_t id) {
    const NamedTableBaseCell *cell = named_table_prefix_cell(base, id);
    return cell && cell->reusable;
}

enum {
    VK_TEXTURE_SAMPLE_READY = 1, VK_TEXTURE_SAMPLE_DEFERRED, VK_TEXTURE_SAMPLE_UNAVAILABLE,
    VK_TEXTURE_TABLE_BUDGET, VK_TEXTURE_TABLE_CAPACITY, VK_TEXTURE_TABLE_NATIVE_MISSING,
    VK_TEXTURE_TABLE_UPLOAD_RETRY, VK_TEXTURE_TABLE_NO_HOLD, VK_TEXTURE_TABLE_MISSING_VIEW,
    VK_TEXTURE_TABLE_WRONG_KIND, VK_TEXTURE_TABLE_HISTORY_UNAVAILABLE, VK_IMAGE_VIEW_TYPE_3D = 2,
};
typedef struct { VkImage image; } VkTexImage;
typedef struct { int dummy; } VkExec, view_t;
typedef struct {
    struct { const VkTexImage *image; view_t view; int has_view; } sample;
    uint64_t registration;
    RcSourceRange authored, resolved;
    RcRegistryPosition refresh_by;
    uint32_t format;
    int cold, outcome, reusable;
} VkTextureTableSample;
static VkTextureTableViewHold material_hold, volume_hold;
static VkTexImage material_sample = {300};
static int flat3d_pool_consuming;
static unsigned hold_acquisitions;
static int vk_texture_table_sample_locked(const VkTextureTableCut *cut, uint32_t id, uint64_t deadline,
                                           uint64_t refused, VkTextureTableSample *out) {
    (void)cut; (void)id; (void)deadline; (void)refused;
    *out = (VkTextureTableSample){.sample.image = &material_sample, .registration = 70, .reusable = 1};
    return VK_TEXTURE_SAMPLE_READY;
}
static void named_table_reason(const VkTextureTableCut *cut, const TextureTableCell *cell,
                              const VkTextureTableSample *sample, uint8_t reason, int kind) {
    (void)cut; (void)cell; (void)sample; (void)reason; (void)kind;
}
static uint16_t pool_kind_type(int kind) { return (uint16_t)kind; }
static uint16_t res_view_type(uint16_t type) { return type; }
static VkImageView get_view_actual_with_hint(VkExec *ex, const VkTexImage *image, const view_t *view,
                                             int has_view, uint16_t type, int storage, VkImage *actual,
                                             int required, ViewNode **hint) {
    (void)ex; (void)view; (void)has_view; (void)storage; (void)required;
    assert((hint == NULL) == (type == VK_IMAGE_VIEW_TYPE_3D));
    *actual = type == VK_IMAGE_VIEW_TYPE_3D ? 400 : image->image;
    return 3000 + type;
}
static int vk_texture_deferred(void) { return 0; }
static VkTextureTableViewHold *vk_texture_table_view_hold_locked(VkImage image) {
    assert(image == 300 || image == 400);
    VkTextureTableViewHold *hold = image == 300 ? &material_hold : &volume_hold;
    ++hold_acquisitions;
    ++hold->refs;
    return hold;
}

static int named_table_resolve(const VkTextureTableCut *cut, VkExec *ex, uint32_t kinds, TextureTableCell *cell,
                               uint64_t creation_deadline, uint64_t refused_registration, uint32_t retained,
                               uint32_t *native_hold_calls) {
    if (retained == kinds) {
        cell->resolved_view = 1;
        return VK_TEXTURE_SAMPLE_READY;
    }
    VkTextureTableSample sample;
    int status = vk_texture_table_sample_locked(cut, cell->id, creation_deadline, refused_registration, &sample);
    cell->registration = sample.registration;
    cell->authored = sample.authored;
    if (!retained) {
        cell->resolved = sample.resolved;
        cell->refresh_by = sample.refresh_by;
    }
    cell->retry = 0;
    cell->cold = 0;
    cell->history_standins = 0;
    cell->reusable = !retained && sample.reusable;
    named_table_reason(cut, cell, &sample, sample.outcome, -1);
    if (status != VK_TEXTURE_SAMPLE_READY) return status;
    if (sample.outcome == VK_TEXTURE_TABLE_BUDGET || sample.outcome == VK_TEXTURE_TABLE_CAPACITY ||
            sample.outcome == VK_TEXTURE_TABLE_NATIVE_MISSING ||
            sample.outcome == VK_TEXTURE_TABLE_UPLOAD_RETRY)
        cell->retry = sample.outcome;
    VkTextureTableViewHold *sample_hold = NULL;
    ViewNode *sample_view = NULL;
    for (uint32_t pending = kinds & ~retained; pending; pending &= pending - 1) {
        uint32_t kind = (uint32_t)__builtin_ctz(pending);
        uint16_t type = pool_kind_type((int)kind);
        const int volume = res_view_type(type) == VK_IMAGE_VIEW_TYPE_3D;
        if (volume) {
            cell->reusable = 0;
            sample_hold = NULL;
            sample_view = NULL;
        }
        TextureTableView *selected = &cell->views[kind];
        if (sample.sample.image) {
            selected->view = get_view_actual_with_hint(ex, sample.sample.image, &sample.sample.view, sample.sample.has_view,
                type, 0, &selected->image, flat3d_pool_consuming, volume ? NULL : &sample_view);
            if (vk_texture_deferred()) return VK_TEXTURE_SAMPLE_DEFERRED;
            if (selected->view) {
                const int shares_image = !volume && selected->image == sample.sample.image->image;
                if (shares_image && sample_hold) {
                    selected->hold = sample_hold;
                    vk_texture_table_view_hold_retain(selected->hold);
                } else {
                    if (native_hold_calls) ++*native_hold_calls;
                    selected->hold = vk_texture_table_view_hold_locked(selected->image);
                    if (shares_image) sample_hold = selected->hold;
                }
                if (!selected->hold) {
                    named_table_reason(cut, cell, &sample, VK_TEXTURE_TABLE_NO_HOLD, (int)kind);
                    return VK_TEXTURE_SAMPLE_UNAVAILABLE;
                }
                cell->cold |= sample.cold;
                // Flat 3D is an operation-scoped GPU copy rather than another typed view of this image.
                if (selected->image != sample.sample.image->image) {
                    cell->reusable = 0;
                    RcRegistryPosition position = vk_exec_resource_position();
                    if (position.ordinal == UINT64_MAX) return VK_TEXTURE_SAMPLE_UNAVAILABLE;
                    cell->refresh_by = (RcRegistryPosition){position.scene, position.ordinal + 1};
                }
            } else {
                uint8_t missing = selected->image ? VK_TEXTURE_TABLE_MISSING_VIEW : VK_TEXTURE_TABLE_WRONG_KIND;
                if (missing == VK_TEXTURE_TABLE_MISSING_VIEW) cell->reusable = 0;
                named_table_reason(cut, cell, &sample, missing, (int)kind);
                if (missing == VK_TEXTURE_TABLE_MISSING_VIEW) cell->retry = missing;
            }
        }
        if (!selected->view) {
            *selected = (TextureTableView){.view = named_table_default(kind)};
            if (sample.outcome == VK_TEXTURE_TABLE_HISTORY_UNAVAILABLE) {
                cell->history_standins |= 1u << kind;
                cell->history_format = sample.format;
            }
        }
    }
    cell->resolved_view = 1;
    return VK_TEXTURE_SAMPLE_READY;
}



int main(void) {
    VkTextureTableViewHold leases[8] = {0};
    named_table.installed = 1;
    named_table.cut = &installed;
    named_table.epoch = 7;
    named_table.position = (RcRegistryPosition){5, 90};
    named_table.kinds = 3;
    named_table.projection_epoch = 11;
    named_table.native_by_kind[0] = 6;
    named_table.native_by_kind[1] = 1;
    named_table.live = 7;
    for (unsigned id = 1; id <= 7; ++id) {
        named_table.registrations[id] = 1000 + id;
        named_table.authored[id] = named_table.resolved[id] = (RcSourceRange){1, id * 128, 128};
        named_table.reusable[id] = id != 6;
        if (id == 7) continue;
        leases[id].refs = 1;
        named_table.holds[id] = &leases[id];
        PL.image[id] = 100 + id;
        PL.view[id] = 10000 + id;
    }
    PL.image[VK_POOL_TEX + 6] = PL.image[6];
    PL.view[VK_POOL_TEX + 6] = 40000;
    named_table.holds[VK_POOL_TEX + 6] = &leases[6];
    named_table.pending[0] = UINT64_C(1) << 3;
    named_table.frontier.at[4] = 1;
    named_table.frontier.deadline[4] = 100;
    named_table.frontier.at[1] = 1;
    named_table.frontier.deadline[1] = 110;
    leases[5].retired = 1;
    NamedTableBase *base = named_table_base_capture_impl(&changed, 2);
    assert(base && base->proof_mode == 2 && base->epoch == 11 && base->ncells == 3);
    assert(has(base, 1) && has(base, 7) && !has(base, 2) && !has(base, 3) && !has(base, 4) && !has(base, 5));
    assert(named_table_prefix_cell(base, 6)->view_count == 2 && !has(base, 6));
    assert(prefix_validations[6] == 1);
    const NamedTableBaseCell *old = named_table_prefix_cell(base, 1);
    assert(leases[1].refs == 2 && leases[6].refs == 3);

    TextureTableCell applied = {.id = 1}, stale = {.id = 1}, grown = {.id = 1}, defaults = {.id = 7};
    assert(named_table_apply_prefix(base, old, position, 3, &applied, 3, 1) == 3);
    assert(applied.registration == 1001 && applied.views[0].image == 101 && applied.views[0].view == 10001);
    assert(applied.views[0].hold == &leases[1] && applied.views[1].view == 901 && !applied.views[1].hold);
    assert(applied.reusable && applied.refresh_by.scene == 5 && applied.refresh_by.ordinal == 110);
    assert(named_table_apply_prefix(base, old, position, 3, &stale, 3, 0) == 3);
    assert(!stale.reusable && stale.refresh_by.ordinal == 101 && stale.views[0].hold == applied.views[0].hold);
    assert(named_table_apply_prefix(base, old, position, 7, &grown, 3, 0) == 3);
    assert(grown.views[0].hold == applied.views[0].hold && grown.views[1].view == 901 && !grown.views[2].view);
    assert(!grown.reusable && grown.refresh_by.ordinal == 101);
    assert(named_table_apply_prefix(base, named_table_prefix_cell(base, 7), position, 3, &defaults, 3, 1) == 3);
    assert(defaults.views[0].view == 900 && defaults.views[1].view == 901);
    vk_texture_table_view_hold_release(applied.views[0].hold);
    vk_texture_table_view_hold_release(stale.views[0].hold);
    vk_texture_table_view_hold_release(grown.views[0].hold);
    named_table_base_release(base);
    assert(leases[1].refs == 1 && leases[6].refs == 1);

    base = named_table_base_capture_impl(&changed, 1);
    assert(base && has(base, 1) && !named_table_prefix_cell(base, 1)->view_count);
    named_table_base_release(base);
    base = named_table_base_capture_impl(&lost, 2);
    assert(base && !base->proof_mode && base->ncells == 1 && named_table_prefix_cell(base, 6));
    named_table_base_release(base);
    assert(!named_table_base_capture_impl(&other_pool, 2));
    position.ordinal = 89;
    base = named_table_base_capture_impl(&changed, 2);
    assert(base && !base->proof_mode && !has(base, 1));
    named_table_base_release(base);
    position.ordinal = 100;
    ++texture_epoch;
    base = named_table_base_capture_impl(&changed, 2);
    assert(base && !base->proof_mode && !has(base, 1));
    named_table_base_release(base);
    --texture_epoch;
    race = 1;
    base = named_table_base_capture_impl(&changed, 2);
    assert(base && !base->proof_mode && table_reuse_census.proof_epoch_retries == 1);
    named_table_base_release(base);
    assert(leases[1].refs == 1 && leases[6].refs == 1);

    nvn_hm_init(&view_of, sizeof(ViewKey));
    nvn_hm_init(&views_by_image, sizeof(VkImage));
    view_key_map = &view_of;
    const ViewKey a = {11, 2, 0, 1, 0, 1, 0, 1, 9}, b = {11, 2, 1, 1, 0, 1, 0, 1, 9};
    ViewKey different = b;
    different.swz = 10;
    ViewKey other = b;
    other.image = 22;
    ViewNode *first = view_cache_insert(a, 111), *second = view_cache_insert(b, 112);
    ViewNode *different_swizzle = view_cache_insert(different, 113), *other_image = view_cache_insert(other, 114);
    assert(view_cache_lookup(&a, NULL) == first && key_reads == 1);
    assert(view_cache_lookup(&b, first) == second && key_reads == 1);
    assert(view_cache_lookup(&a, second) == first && key_reads == 1);
    assert(view_cache_lookup(&different, first) == different_swizzle && key_reads == 2);
    assert(view_cache_lookup(&other, first) == other_image && key_reads == 3);
    free(first);
    free(second);
    free(different_swizzle);
    free(other_image);
    free(view_of.keys);
    free(view_of.vals);
    free(views_by_image.keys);
    free(views_by_image.vals);

    uint32_t acquisitions = 0;
    TextureTableCell typed = {.id = 1};
    assert(named_table_resolve(&installed, NULL, 3, &typed, 0, 0, 0, &acquisitions) == VK_TEXTURE_SAMPLE_READY);
    assert(acquisitions == 1 && hold_acquisitions == 1 && material_hold.refs == 2);
    assert(typed.views[0].hold == &material_hold && typed.views[1].hold == &material_hold && typed.reusable);
    vk_texture_table_view_hold_release(typed.views[0].hold);
    vk_texture_table_view_hold_release(typed.views[1].hold);
    assert(!material_hold.refs);
    TextureTableCell volumes = {.id = 1};
    assert(named_table_resolve(&installed, NULL, 15, &volumes, 0, 0, 0, &acquisitions) == VK_TEXTURE_SAMPLE_READY);
    assert(acquisitions == 4 && hold_acquisitions == 4 && material_hold.refs == 3 && volume_hold.refs == 1);
    assert(volumes.views[2].hold == &volume_hold && volumes.views[3].hold == &material_hold && !volumes.reusable);
    for (unsigned k = 0; k < VK_POOL_KINDS; ++k) vk_texture_table_view_hold_release(volumes.views[k].hold);
    assert(!material_hold.refs && !volume_hold.refs);
    puts("Prefix proof and retained owner tests passed. A two-kind owner validated once, and a neighboring exact view needed zero key-map reads; different recipe and image used the normal key lookup.");
    puts("Two sampled kinds took one native acquisition and retained two uses. A volume resets sharing and takes its independent owner.");
    return 0;
}

