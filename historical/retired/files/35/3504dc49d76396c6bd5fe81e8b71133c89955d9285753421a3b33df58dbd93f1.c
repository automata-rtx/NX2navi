#include <assert.h>
#include <stdint.h>
#include <stdio.h>

enum { VK_POOL_TEX = 32768, VK_POOL_SAMP = 4096, INDIRECT_IMAGE_KINDS = 12 };
typedef uint64_t VkImageView;
typedef uint64_t VkImage;
typedef uint64_t VkSampler;
typedef struct { uint64_t pool; } VkTextureTableCut;
typedef struct { uint64_t upload_sequence; } TextureMaterialInstance;
typedef struct { struct { TextureMaterialInstance *instance; } use; } Material;
typedef struct { VkImage native; Material *material; } VkTextureTableViewHold;
typedef struct { VkImage image; VkImageView view; VkTextureTableViewHold *hold; } TextureTableView;
typedef struct { uint32_t id, history_standins; TextureTableView views[4]; } TextureTableCell;
typedef struct {
    int full, changed, replay;
    uint32_t kinds, count;
    uint64_t frame;
    VkTextureTableCut *cut;
    TextureTableCell *cells;
} TextureTableRefresh;
typedef struct { uint64_t incarnation, revision; uint32_t count, cells[2]; } NvnSamplerAuthored;
typedef struct { uint64_t revision; } Policy;
typedef struct { Policy policy; NvnSamplerAuthored *authored; } SamplerSelection;
typedef struct {
    VkTextureTableCut *cut;
    uint32_t kinds;
    uint64_t projection;
    struct { uint64_t pool_id, version, policy; } lease;
} IndirectRoot;
typedef struct { VkSampler sampler; VkImageView view; } IndirectSlotKey;
typedef struct { uint32_t index; } IndirectSlot;
static struct {
    IndirectRoot root[2];
    uint32_t current;
    int defaults;
    uint64_t seed_frame, seed_cells, seeds, refused_no_seed, refused_space;
} indirect_pool;
static struct { VkTextureTableViewHold *holds[4 * VK_POOL_TEX]; VkTextureTableCut *cut;
    uint64_t projection_epoch; int installed; } named_table;
static struct { VkImage image[4 * VK_POOL_TEX]; VkImageView view[4 * VK_POOL_TEX]; } PL;
static struct { VkSampler samp; } Z = {33};
static unsigned releases, retained, patch_seen[3 * VK_POOL_TEX];
static VkImage logical[2 * VK_POOL_TEX];
static uint32_t slot_writes;

static int vk_native_image_hold_matches(VkImage held, VkImage image) { return held && held == image; }
#include "production_owner.inc"

static uint64_t vk_texture_table_cut_pool(const VkTextureTableCut *cut) { return cut ? cut->pool : 0; }
static void vk_texture_table_cut_retain_locked(VkTextureTableCut *cut) { assert(cut); retained++; }
static uint32_t indirect_root_clone(uint32_t previous) {
    assert(previous == indirect_pool.current);
    return 2;
}
static void vk_upload_progress(uint64_t *submitted, uint64_t *completed) { *submitted = 11; *completed = 10; }
static void indirect_clear_family(uint32_t root, uint32_t family) { assert(root == 2 && family < 3); }
static int indirect_patch_visible(uint32_t root, uint32_t family, uint32_t logical_id, TextureTableView view,
                                  uint64_t submitted) {
    assert(root == 2 && family < 2 && logical_id < VK_POOL_TEX);
    uint32_t index = family * VK_POOL_TEX + logical_id;
    assert(++patch_seen[index] == 1);
    if (view.image && (!view.view || !vk_texture_table_view_indirect_ready(view.hold, view.image, submitted))) return 0;
    logical[index] = view.image;
    return 1;
}
static VkSampler vk_sampler_publication_cell_locked(const uint32_t *cell, Policy policy) { return *cell + policy.revision; }
static IndirectSlot *indirect_slot_get(uint32_t family, const IndirectSlotKey *key) {
    assert(family == 2 && key->sampler > 0);
    static IndirectSlot s = {1};
    return &s;
}
static int indirect_patch(uint32_t root, uint32_t family, uint32_t id, IndirectSlot *slot) {
    assert(root == 2 && family == 2 && slot->index && id < VK_POOL_SAMP);
    return 1;
}
static VkImageView named_table_default(uint32_t kind) { return kind; }
static void indirect_slot_write(uint32_t family, uint32_t index, const IndirectSlotKey *key) {
    assert(family < 3 && !index && (key->view || key->sampler));
    slot_writes++;
}
static void indirect_root_release(uint32_t root) { assert(root == 2); releases++; }

#include "production_seed.inc"

int main(void) {
    VkTextureTableCut old = {4}, fresh = {4};
    TextureMaterialInstance unpublished = {.upload_sequence = 12};
    Material later = {.use.instance = &unpublished};
    VkTextureTableViewHold native = {.native = 5}, replaced = {.native = 6, .material = &later};
    TextureTableCell changed = {.id = 64, .views[2] = {.image = 5, .view = 20, .hold = &native}};
    TextureTableRefresh plan = {.kinds = INDIRECT_IMAGE_KINDS | 1, .count = 1, .cells = &changed,
        .cut = &fresh, .frame = 70, .changed = 1};
    NvnSamplerAuthored sampler = {.incarnation = 8, .revision = 9, .count = 2, .cells = {1, 2}};
    SamplerSelection selected = {.policy.revision = 2, .authored = &sampler};
    const uint32_t base = 2 * VK_POOL_TEX;
    PL.image[base + 63] = 5, PL.view[base + 63] = 20, named_table.holds[base + 63] = &native;
    PL.image[base + 64] = 6, PL.view[base + 64] = 21, named_table.holds[base + 64] = &replaced;
    named_table.cut = &old, named_table.installed = 1;
    assert(vk_texture_table_view_indirect_ready(&native, 5, 11));
    assert(!vk_texture_table_view_indirect_ready(&native, 6, 11));
    assert(!vk_texture_table_view_indirect_ready(&replaced, 6, 11));
    assert(vk_texture_table_view_indirect_ready(&replaced, 6, 12));
    assert(indirect_prepare(&plan, &selected) == 2);
    assert(patch_seen[63] == 1 && patch_seen[64] == 1 && logical[63] == 5 && logical[64] == 5);
    assert(indirect_pool.root[1].cut == &fresh && indirect_pool.root[1].kinds == INDIRECT_IMAGE_KINDS);
    assert(indirect_pool.root[1].lease.pool_id == 8 && indirect_pool.root[1].lease.version == 9 &&
        indirect_pool.root[1].lease.policy == 2);
    assert(indirect_pool.seeds == 1 && indirect_pool.seed_cells == 1 && !releases && retained == 1 && slot_writes == 3);
    assert(!indirect_prepare(&plan, &selected) && indirect_pool.refused_no_seed == 1);
    puts("PASS: production sparse seed retains exact native owner and sampler cut, skips superseded unsubmitted "
         "view, overlays current cut, rejects wrong owner/pending uploads, caps reseeds");
}
