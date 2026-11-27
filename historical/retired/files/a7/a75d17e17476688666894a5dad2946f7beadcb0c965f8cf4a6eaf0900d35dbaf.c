#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define VK_POOL_TEX 128
#define VK_IMAGE_VIEW_TYPE_3D 4
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { uint64_t publication; unsigned pool; } VkTextureTableCut;
typedef struct { unsigned proof_mode, epoch, kinds; } NamedTableBase;
typedef struct { RcRegistryPosition position; uint32_t kinds; } TextureTableRefresh;

static struct {
    const VkTextureTableCut *cut;
    unsigned installed, epoch, projection_epoch;
    RcRegistryPosition position;
    uint64_t dirty[2], pending[2];
} named_table;
static uint64_t installed_to_original[2], original_to_live[2];
static int installed_journal = 1, live_journal = 1;

static uint32_t vk_texture_epoch(void) { return 7; }
static int rc_registry_position_compare(RcRegistryPosition a, RcRegistryPosition b) {
    if (a.scene != b.scene) return a.scene < b.scene ? -1 : 1;
    return a.ordinal < b.ordinal ? -1 : a.ordinal > b.ordinal;
}
static int pool_kind_type(int kind) { static const int dimensions[] = {1, 3, 4, 5}; return dimensions[(kind >> 1) & 3]; }
static int res_view_type(int kind) { return kind; }
static void table_reuse_mark(uint32_t cell, void *opaque) {
    uint64_t *mask = opaque;
    mask[cell / 64] |= UINT64_C(1) << (cell % 64);
}
static int contains(const uint64_t *mask, uint32_t cell) { return (mask[cell / 64] >> (cell % 64)) & 1; }
static int vk_texture_table_changes_locked(const VkTextureTableCut *installed, const VkTextureTableCut *original,
        void (*visit)(uint32_t, void *), void *context) {
    if (!installed_journal || installed->pool != original->pool) return 0;
    for (uint32_t cell = 0; cell < VK_POOL_TEX; ++cell)
        if (contains(installed_to_original, cell)) visit(cell, context);
    return 1;
}
static int vk_texture_table_live_changes_locked(const VkTextureTableCut *original,
        void (*visit)(uint32_t, void *), void *context) {
    if (!live_journal || !original->publication) return 0;
    for (uint32_t cell = 0; cell < VK_POOL_TEX; ++cell)
        if (contains(original_to_live, cell)) visit(cell, context);
    return 1;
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


static int named_table_continuation_scope(const NamedTableBase *prefix, const TextureTableRefresh *refresh,
                                         RcRegistryPosition original) {
    if (!prefix || prefix->proof_mode != 2 || prefix->epoch != named_table.projection_epoch ||
        prefix->kinds != refresh->kinds || !named_table_prefix_forward(refresh->position) ||
        rc_registry_position_compare(refresh->position, original)) return 0;
    // A flat texture under a 3D binding can require an operation-scoped copy, including
    // when a previously absent copy becomes admissible without a registration change.
    for (uint32_t pending = refresh->kinds; pending; pending &= pending - 1) {
        const int kind = __builtin_ctz(pending);
        if (res_view_type(pool_kind_type(kind)) == VK_IMAGE_VIEW_TYPE_3D) return 0;
    }
    return 1;
}

static int named_table_continuation_work(const VkTextureTableCut *original, uint64_t *work) {
    // The first journal was installed -> original. Add cells whose live name changed after the
    // original cut; only these can require the retained prefix proof in preference to live resolution.
    return vk_texture_table_live_changes_locked(original, table_reuse_mark, work);
}



static uint32_t rng = 72247;
static uint32_t random_word(void) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

typedef struct { uint32_t registration, image, owner; } Cell;
static int same(Cell a, Cell b) { return a.registration == b.registration && a.image == b.image && a.owner == b.owner; }

int main(void) {
    const VkTextureTableCut installed = {455, 1}, original_cut = {460, 1}, other_pool = {460, 2};
    const RcRegistryPosition original = {4, 30};
    const NamedTableBase prefix = {2, 11, 0xc};
    TextureTableRefresh refresh = {original, 0xc};
    named_table.cut = &installed;
    named_table.installed = 1;
    named_table.epoch = 7;
    named_table.projection_epoch = 11;
    named_table.position = (RcRegistryPosition){4, 19};
    assert(named_table_continuation_scope(&prefix, &refresh, original));
    refresh.kinds = 0x3c;
    assert(!named_table_continuation_scope(&prefix, &refresh, original));
    const NamedTableBase volume = {2, 11, 0x3c};
    assert(!named_table_continuation_scope(&volume, &refresh, original));
    refresh.kinds = 0xc;
    ++refresh.position.ordinal;
    assert(!named_table_continuation_scope(&prefix, &refresh, original));
    refresh.position = original;
    ++named_table.projection_epoch;
    assert(!named_table_continuation_scope(&prefix, &refresh, original));
    --named_table.projection_epoch;
    --named_table.epoch;
    assert(!named_table_continuation_scope(&prefix, &refresh, original));
    ++named_table.epoch;
    uint64_t work[2];
    assert(!named_table_prefix_changes(&other_pool, work));
    installed_journal = 0;
    assert(!named_table_prefix_changes(&original_cut, work));
    installed_journal = 1;
    live_journal = 0;
    assert(!named_table_continuation_work(&original_cut, work));
    live_journal = 1;

    uint64_t delta_visits = 0, full_visits = 0;
    unsigned changes_before = 0, changes_after = 0, dirty_sources = 0, pending = 0, historical_holds = 0;
    for (unsigned round = 0; round < 4096; ++round) {
        Cell prior[VK_POOL_TEX], expected[VK_POOL_TEX], result[VK_POOL_TEX];
        memset(installed_to_original, 0, sizeof installed_to_original);
        memset(original_to_live, 0, sizeof original_to_live);
        memset(named_table.dirty, 0, sizeof named_table.dirty);
        memset(named_table.pending, 0, sizeof named_table.pending);
        for (uint32_t cell = 0; cell < VK_POOL_TEX; ++cell) {
            uint32_t flags = random_word();
            prior[cell] = (Cell){1 + cell, 2 + cell, 3 + cell};
            Cell original_view = prior[cell];
            if ((flags & 31) == 1) {
                table_reuse_mark(cell, installed_to_original);
                ++changes_before;
                original_view = (Cell){512 + cell, 768 + cell, 1024 + cell};
            }
            if (((flags >> 5) & 31) == 1) {
                table_reuse_mark(cell, original_to_live);
                ++changes_after;
                // A replaced live cell can use only the held original view. Otherwise original
                // selection uses its historical typed default, never the new live registration.
                if (flags & 1024) ++historical_holds;
                else original_view = (Cell){.registration = original_view.registration};
            } else if (((flags >> 11) & 31) == 1) {
                table_reuse_mark(cell, named_table.dirty);
                ++dirty_sources;
                original_view.owner += 2048;
            }
            if (((flags >> 16) & 31) == 1) {
                table_reuse_mark(cell, named_table.pending);
                ++pending;
                original_view.owner += 4096;
            }
            expected[cell] = original_view;
            ++full_visits;
        }
        assert(named_table_prefix_changes(&original_cut, work));
        assert(named_table_continuation_work(&original_cut, work));
        memcpy(result, prior, sizeof result);
        for (uint32_t cell = 0; cell < VK_POOL_TEX; ++cell) {
            if (contains(work, cell)) {
                result[cell] = expected[cell];
                ++delta_visits;
            }
            assert(same(result[cell], expected[cell]));
        }
    }
    assert(changes_before && changes_after && dirty_sources && pending && historical_holds);
    assert(delta_visits < full_visits / 4);
    printf("Original registration, image and owner agree with full oracle over %llu cells and 4096 cuts. "
           "Delta visited %llu cells, amid before/after registrations, source writes, pending work and retained historical owners.\n",
           (unsigned long long)full_visits, (unsigned long long)delta_visits);
    puts("Projection movement, shape and 3D, original position, epoch and both journal-loss cases refused the direct path.");
    return 0;
}

