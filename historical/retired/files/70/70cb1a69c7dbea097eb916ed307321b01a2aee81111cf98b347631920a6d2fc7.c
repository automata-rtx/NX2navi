#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { VK_POOL_TEX = 32768, VK_POOL_SAMP = 4096, INDIRECT_IMAGE_KINDS = 12,
    POOL_LOG = 32768, INDIRECT_REBASE_LIMIT = 16384 };
typedef uint64_t VkImageView;
typedef uint64_t VkImage;
typedef uint64_t VkSampler;
typedef struct { uint64_t pool; } VkTextureTableCut;
typedef struct { VkImage image; int ready; uint64_t required_upload; } VkTextureTableViewHold;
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
    uint64_t image_cursor, image_lineage;
    struct { uint64_t pool_id, version, policy; } lease;
} IndirectRoot;
#include "production_types.inc"
typedef struct { VkSampler sampler; VkImageView view; } IndirectSlotKey;
typedef struct { uint32_t index; } IndirectSlot;
static struct {
    IndirectRoot root[2];
    uint32_t current, rebase_entries[INDIRECT_REBASE_LIMIT];
    int defaults, sparse_seed_done;
    IndirectSeedWait seed_wait[2];
    uint64_t released_roots, seed_retries, seed_waiting;
    uint64_t seed_cells, seeds, refused_no_seed, refused_space, refused_journal, refused_full_plan;
    uint64_t rebased, rebase_records, rebase_slots;
} indirect_pool;
static struct { VkTextureTableViewHold *holds[4 * VK_POOL_TEX]; VkTextureTableCut *cut; int installed; } named_table;
static struct { VkImage image[4 * VK_POOL_TEX]; VkImageView view[4 * VK_POOL_TEX];
    uint64_t logn, unjournaled_images; uint64_t last[4 * VK_POOL_TEX]; uint32_t log[POOL_LOG]; } PL;
static struct { VkSampler samp; } Z = {33};
static unsigned releases, retains, patches, clones, sampler_patches;
static uint64_t submitted_upload = 11;
static TextureTableView maps[2][2][VK_POOL_TEX];

static uint64_t vk_texture_table_cut_pool(const VkTextureTableCut *cut) { return cut ? cut->pool : 0; }
static void vk_texture_table_cut_retain_locked(VkTextureTableCut *cut) { assert(cut); retains++; }
static uint32_t indirect_root_clone(uint32_t previous) {
    assert(previous == indirect_pool.current);
    unsigned next = previous == 1 ? 2 : 1;
    clones++;
    if (previous) memcpy(maps[next - 1], maps[previous - 1], sizeof maps[next - 1]);
    else memset(maps[next - 1], 0, sizeof maps[next - 1]);
    return next;
}
static void vk_upload_progress(uint64_t *submitted, uint64_t *completed) { *submitted = submitted_upload; *completed = 10; }
static int vk_texture_table_view_indirect_ready(const VkTextureTableViewHold *hold, VkImage image, uint64_t submitted) {
    return hold && hold->image == image && hold->ready && hold->required_upload <= submitted;
}
static void indirect_clear_family(uint32_t root, uint32_t family) {
    assert(root && root <= 2 && family < 3);
    if (family < 2) memset(maps[root - 1][family], 0, sizeof maps[0][0]);
}
static int indirect_view_matches(uint32_t root, uint32_t family, uint32_t id, TextureTableView view) {
    const TextureTableView old = maps[root - 1][family][id];
    return old.image == view.image && old.view == view.view && old.hold == view.hold;
}
static int indirect_patch_visible(uint32_t root, uint32_t family, uint32_t id, TextureTableView view, uint64_t submitted) {
    assert(root && root <= 2 && family < 2 && id < VK_POOL_TEX && submitted == submitted_upload);
    if (view.image && (!view.view || !vk_texture_table_view_indirect_ready(view.hold, view.image, submitted))) return 0;
    if (!indirect_view_matches(root, family, id, view)) patches++;
    maps[root - 1][family][id] = view;
    return 1;
}
static VkSampler vk_sampler_publication_cell_locked(const uint32_t *cell, Policy policy) { return *cell + policy.revision; }
static IndirectSlot *indirect_slot_get(uint32_t family, const IndirectSlotKey *key) {
    assert(family == 2 && key->sampler > 0);
    static IndirectSlot s = {1};
    return &s;
}
static int indirect_patch(uint32_t root, uint32_t family, uint32_t id, IndirectSlot *slot) {
    assert(root && root <= 2 && family == 2 && slot->index && id < VK_POOL_SAMP);
    sampler_patches++;
    return 1;
}
static VkImageView named_table_default(uint32_t kind) { return kind; }
static void indirect_slot_write(uint32_t family, uint32_t index, const IndirectSlotKey *key) {
    assert(family < 3 && !index && (key->view || key->sampler));
}
static void indirect_root_release(uint32_t root) { assert(root && root <= 2); releases++; }

#include "production_journal.inc"
#include "production_prepare.inc"

static void stage(uint32_t family, uint32_t id, TextureTableView view, int journal) {
    uint32_t entry = family * VK_POOL_TEX + id;
    PL.image[entry] = view.image;
    PL.view[entry] = view.view;
    named_table.holds[entry] = view.hold;
    if (journal) {
        PL.last[entry] = PL.logn + 1;
        PL.log[PL.logn++ % POOL_LOG] = entry;
    }
}

static void publish(uint32_t root, VkTextureTableCut *cut) {
    assert(root);
    indirect_pool.current = root;
    indirect_pool.root[root - 1].image_cursor = PL.logn;
    indirect_pool.root[root - 1].image_lineage = PL.unjournaled_images;
    indirect_pool.sparse_seed_done = 1;
    memset(indirect_pool.seed_wait, 0, sizeof indirect_pool.seed_wait);
    named_table.cut = cut;
}

int main(void) {
    VkTextureTableCut a = {4}, b = {4}, c = {8}, d = {8};
    VkTextureTableViewHold native = {.image = 5, .ready = 1}, successor = {.image = 5, .ready = 1};
    VkTextureTableViewHold retired = {.image = 6, .ready = 0}, new_array = {.image = 8, .ready = 1};
    VkTextureTableViewHold blocked = {.image = 9, .ready = 1, .required_upload = 12};
    TextureTableView old = {5, 20, &native}, exact_new = {5, 20, &successor}, pending = {6, 21, &retired};
    TextureTableView array = {8, 22, &new_array}, empty = {0};
    TextureTableCell changed = {.id = 64, .views[2] = old};
    TextureTableRefresh plan = {.kinds = 1u << 2, .count = 1, .cells = &changed, .cut = &a, .changed = 1};
    NvnSamplerAuthored sampler = {.incarnation = 8, .revision = 9, .count = 2, .cells = {1, 2}};
    SamplerSelection selected = {.policy.revision = 2, .authored = &sampler};
    stage(2, 63, old, 0);
    stage(2, 64, pending, 0);
    stage(2, 80, (TextureTableView){9, 23, &blocked}, 0);
    named_table.cut = &a;
    named_table.installed = 1;
    assert(!indirect_prepare(&plan, &selected));
    assert(indirect_pool.seed_wait[0].reason == INDIRECT_SEED_VIEW && indirect_pool.seed_wait[0].kind == 2 &&
        indirect_pool.seed_wait[0].cell == 80 && indirect_pool.seed_cells == 1 && !indirect_pool.seeds);
    for (unsigned i = 0; i < 25; ++i) {
        plan.frame++;
        stage(1, 31, old, 1);
        assert(!indirect_prepare(&plan, &selected));
    }
    assert(indirect_pool.seed_cells == 1 && clones == 1 && releases == 1 && indirect_pool.seed_waiting == 25);
    submitted_upload = 12;
    uint32_t r0 = indirect_prepare(&plan, &selected);
    assert(r0 && indirect_pool.seeds == 1 && indirect_pool.seed_cells == 3 && sampler_patches == 2);
    assert(indirect_pool.seed_retries == 1 && clones == 2);
    stage(2, 64, old, 1);
    publish(r0, &a);

    // Direct draws carry a new texture cut and typed layout. Their owner-only replacement, and
    // the last change to a newly introduced array cell, must reach the successor without a rescan.
    stage(2, 63, pending, 1);
    stage(1, 27, pending, 1);
    stage(2, 63, exact_new, 1);
    stage(2, 64, pending, 1);
    stage(3, 63, array, 1);
    named_table.cut = &c;
    changed.views[2] = exact_new;
    plan.cut = &c;
    plan.kinds = INDIRECT_IMAGE_KINDS | (1u << 1);
    plan.changed = 1;
    uint32_t r1 = indirect_prepare(&plan, &selected);
    assert(r1 && r1 != r0 && indirect_pool.rebase_records == 5 && indirect_pool.rebase_slots == 2);
    assert(indirect_pool.seeds == 1 && indirect_pool.seed_cells == 3 && sampler_patches == 2);
    assert(maps[r0 - 1][0][63].hold == &native && !maps[r0 - 1][1][63].image);
    assert(maps[r1 - 1][0][63].hold == &successor && maps[r1 - 1][0][64].hold == &successor &&
        maps[r1 - 1][1][63].hold == &new_array);
    stage(2, 64, exact_new, 1);
    publish(r1, &c);

    // A metadata-only cut still owns its own marks. Its page/sampler payload can be shared.
    named_table.cut = &d;
    plan.cut = &d;
    plan.count = 0;
    unsigned no_mutation = patches;
    uint32_t r2 = indirect_prepare(&plan, &selected);
    assert(r2 && r2 != r1 && patches == no_mutation && sampler_patches == 2);
    assert(indirect_pool.root[r2 - 1].cut == &d && indirect_pool.root[r1 - 1].cut == &c);
    publish(r2, &d);

    // A journal row suppressed by the exact overlay must still replace a stale slot even when the
    // overlay equals the latest direct desired projection and says unchanged.
    stage(2, 64, old, 1);
    plan.count = 1;
    plan.changed = 0;
    changed.views[2] = old;
    uint32_t r3 = indirect_prepare(&plan, &selected);
    assert(r3 && r3 != r2 && maps[r3 - 1][0][64].hold == &native && maps[r2 - 1][0][64].hold == &successor);
    publish(r3, &d);

    // Full direct installs journal the removed family. The next sparse projection clears it, and
    // re-adding a family after this point cannot resurrect the old logical slot.
    plan.full = 1;
    assert(!indirect_prepare(&plan, &selected) && indirect_pool.refused_full_plan == 1);
    stage(3, 63, empty, 1);
    plan.full = 0;
    plan.count = 0;
    plan.kinds = 1u << 2;
    uint32_t r4 = indirect_prepare(&plan, &selected);
    assert(r4 && !maps[r4 - 1][1][63].image && maps[r3 - 1][1][63].image == array.image);
    publish(r4, &d);
    plan.kinds = INDIRECT_IMAGE_KINDS;
    uint32_t r5 = indirect_prepare(&plan, &selected);
    assert(r5 && !maps[r5 - 1][1][63].image);
    publish(r5, &d);

    // Losing direct history must decline without scanning or cloning. An actual full plan may
    // recover a complete base once, and a failed bootstrap cannot retry a full walk on every draw.
    PL.logn += INDIRECT_REBASE_LIMIT + 1;
    unsigned before = clones;
    uint64_t records = indirect_pool.rebase_records;
    assert(!indirect_prepare(&plan, &selected) && indirect_pool.refused_journal == 1);
    assert(clones == before && indirect_pool.rebase_records == records && indirect_pool.seeds == 1);
    plan.full = 1;
    plan.count = 1;
    changed.views[2] = pending;
    plan.cut = &b;
    assert(!indirect_prepare(&plan, &selected) && releases == 2);
    assert(!indirect_prepare(&plan, &selected) && clones == before + 1);
    assert(indirect_pool.seeds == 1 && retains == 6);
    // A capacity wait ignores unrelated writes and only retries a matching changed family on the next frame.
    IndirectSeedWait capacity = {.reason = INDIRECT_SEED_CAPACITY, .cursor = PL.logn, .frame = plan.frame,
        .pool = b.pool, .kinds = plan.kinds, .sampler = sampler.incarnation, .revision = sampler.revision,
        .policy = selected.policy.revision};
    stage(1, 32, old, 1);
    plan.frame++;
    assert(!indirect_seed_can_retry(&capacity, &plan, &selected, plan.kinds));
    stage(2, 32, old, 1);
    assert(!indirect_seed_can_retry(&capacity, &plan, &selected, plan.kinds));
    plan.frame++;
    assert(indirect_seed_can_retry(&capacity, &plan, &selected, plan.kinds));
    puts("PASS: initial blocked upload fails once and suppresses unchanged retries, exact upload progress seeds "
         "once, capacity waits ignore unrelated writes, and journal successors retain historical owner/cut semantics");
}
