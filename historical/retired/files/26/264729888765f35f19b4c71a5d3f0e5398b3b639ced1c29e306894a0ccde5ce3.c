#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ROUTE_STAGE(...) ((void)0)
#define VK_POOL_TEX 128
#define VK_POOL_KINDS 3
#define POOL_SETS 2
typedef uint64_t VkImage, VkImageView;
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
static int vk_texture_table_prefix_view_locked(const VkTextureTableCut *cut, uint32_t id, uint64_t registration,
        VkImage image, const VkTextureTableViewHold *hold) {
    (void)cut; (void)registration; (void)image; (void)hold;
    return id == 6;
}

/* RUNTIME SOURCE */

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

int main(void) {
    VkTextureTableViewHold leases[8] = {0};
    named_table.installed = 1;
    named_table.cut = &installed;
    named_table.epoch = 7;
    named_table.position = (RcRegistryPosition){5, 90};
    named_table.kinds = 3;
    named_table.projection_epoch = 11;
    named_table.native_by_kind[0] = 6;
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
    named_table.pending[0] = UINT64_C(1) << 3;
    named_table.frontier.at[4] = 1;
    named_table.frontier.deadline[4] = 100;
    named_table.frontier.at[1] = 1;
    named_table.frontier.deadline[1] = 110;
    leases[5].retired = 1;
    NamedTableBase *base = named_table_base_capture_impl(&changed, 2);
    assert(base && base->proof_mode == 2 && base->epoch == 11 && base->ncells == 3);
    assert(has(base, 1) && has(base, 7) && !has(base, 2) && !has(base, 3) && !has(base, 4) && !has(base, 5));
    assert(named_table_prefix_cell(base, 6) && !has(base, 6));
    const NamedTableBaseCell *old = named_table_prefix_cell(base, 1);
    assert(leases[1].refs == 2 && leases[6].refs == 2);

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
    puts("Prefix view proof, invalidation, typed defaults, deadline carry and hold lifetime passed");
    return 0;
}
