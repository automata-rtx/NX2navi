#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvn_hmap.h"
#include "nvn_pool_index.h"

/* NATIVE_WATCH */
typedef struct PoolRec PoolRec;
typedef struct VkNativeImageHold VkNativeImageHold;
typedef uint64_t VkImage;
typedef struct { uint64_t id; } RcRegistryWrite;
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { uint64_t fence; } RcRegistryNativeImageOrder;
typedef struct { uint64_t version; } VkPlacedLayout;
typedef struct { uint64_t frontier; } RcRegistryOpaqueFrontier;
typedef struct { uint64_t image; RcRegistryWrite owner; } RcRegistryImageBinding;
typedef struct { uint64_t offset, size, memory; } VkNativePlacement;
struct PoolRec { pidx placed_planes; int placed_planes_disabled; VkNativeImageHold *bound_images; };
struct VkNativeImageHold {
    uint64_t image;
    unsigned retired, table_disused, table_selected, uses;
    VkNativeRetireWatch *retire_watches;
    VkNativeImageHold *next;
    VkNativeImageHold *pool_next;
    PoolRec *pool_placement;
    struct { VkNativePlacement placement; } fact;
    struct { RcRegistryWrite owner; RcRegistryPosition output; RcRegistryNativeImageOrder initialization; } plane;
    VkPlacedLayout placed_layout;
    RcRegistryOpaqueFrontier placed_frontier;
};
typedef struct TextureUseNode {
    struct { struct { unsigned queued; } *instance; } use;
    struct TextureUseNode *next;
} TextureUseNode;
typedef struct {
    nvn_hmap native_watches;
    unsigned retired_native, native_watches_disabled, entry_capacity;
    struct { VkNativeImageHold *native; } entries[2];
    TextureUseNode *head;
} TextureImagePublication;
typedef struct { VkNativeRetireWatch retirement; unsigned entries; } TexturePublicationNativeWatch;
static unsigned cmd_lock, reclaim_requests;
static VkNativeImageHold *live;
static void native_image_lock(void) { assert(!cmd_lock++); }
static void plat_rmutex_unlock(unsigned *lock) { assert(*lock == 1); --*lock; }
static VkNativeImageHold **native_image_link(uint64_t image) { assert(live && live->image == image); return &live; }
static void vk_exec_texture_publications_request_reclaim(void) { ++reclaim_requests; }
static void lock(void) {}
static void unlock(void) {}
static void rt_fatal(const char *text) { fprintf(stderr, "%s\n", text); abort(); }

/* NATIVE_QUERY */
/* NATIVE_NOTIFY */
/* NATIVE_DETACH */
/* NATIVE_PUBLICATION */
/* NATIVE_RETIRED */

static unsigned affect[1024], invalidated[1024];
static void placed_lifecycle_lost(VkNativeImageHold *peer, const VkNativeImageHold *writer, const char *reason,
                                 RcRegistryPosition at, uint64_t part) {
    assert(at.scene && part && reason && writer->image);
    ++affect[peer->image];
}
static void *rc_registry_runtime(void) { return NULL; }
static void rc_registry_native_attachment_discard(void *registry, RcRegistryImageBinding binding) {
    (void)registry;
    assert(binding.owner.id);
    ++invalidated[binding.image];
}
static void rc_registry_image_hold_unordered(void *registry, uint64_t image, const RcRegistryWrite *owner, int n) {
    (void)registry;
    assert(owner->id && n == 1 && invalidated[image]);
}
/* PLANE_INDEX */
/* PLANE_WRITE */

enum { FRZ_SHIFT = 21, PAGE = 4096, PLAT_PROT_RW = 2, PLAT_PROT_READ = 1 };
static uint64_t fake_map = 10, fake_prot = 8, readonly;
static int os_queries;
static uint64_t mem_mapping_region(uint32_t region) { return fake_map ^ ((uint64_t)region << 10); }
static uint64_t mem_protection_region(uint32_t region) { return fake_prot + region; }
static int plat_mem_state(uint64_t a, uint64_t limit, uint64_t *end) {
    ++os_queries;
    *end = limit;
    if (readonly && a < readonly && limit > readonly) *end = readonly;
    return readonly && a >= readonly ? PLAT_PROT_READ : PLAT_PROT_RW;
}
/* WRITABLE_BEFORE */
/* WRITABLE_AFTER */

static void retirement(void) {
    TextureImagePublication first = {0}, second = {0};
    VkNativeImageHold same = {.image = 3, .table_selected = 1, .uses = 9}, other = {.retired = 1};
    live = &same;
    texture_publication_native_watch(&first, &same);
    texture_publication_native_watch(&first, &same);
    texture_publication_native_watch(&second, &same);
    assert(!vk_texture_publication_has_retired(&first) && !vk_texture_publication_has_retired(&second));
    vk_native_image_table_disuse(same.image, 1);
    assert(first.retired_native == 1 && second.retired_native == 1);
    vk_native_image_table_disuse(same.image, 1);
    assert(first.retired_native == 1 && second.retired_native == 1);
    texture_publication_native_unwatch(&first, &same);
    assert(vk_texture_publication_has_retired(&first) && first.retired_native == 1);
    texture_publication_native_watch(&first, &other);
    assert(first.retired_native == 2);
    vk_native_image_table_disuse(same.image, 0);
    assert(first.retired_native == 1 && second.retired_native == 0);
    native_image_lock();
    assert(native_image_detach(same.image) == &same && !live);
    plat_rmutex_unlock(&cmd_lock);
    assert(reclaim_requests == 3);
    texture_publication_native_unwatch(&first, &same);
    texture_publication_native_unwatch(&first, &other);
    assert(!vk_texture_publication_has_retired(&first) && vk_texture_publication_has_retired(&second));
    second.entries[1].native = &same;
    second.entry_capacity = 2;
    texture_publication_disable_native_watches(&second);
    assert(!second.retired_native && !same.retire_watches && !other.retire_watches);
    assert(vk_texture_publication_has_retired(&second));
    texture_publication_native_unwatch(&second, &same);
    second.entries[1].native = NULL;
    assert(!vk_texture_publication_has_retired(&second) && !same.retire_watches && !other.retire_watches);
    free(first.native_watches.keys); free(first.native_watches.vals);
    free(second.native_watches.keys); free(second.native_watches.vals);
    puts("Native retirement: exact cross-bank publication, duplicate slots, reversible disuse, retirement and removal.");
}

static void aliases(void) {
    enum { BINDS = 1000 };
    VkNativeImageHold *images = calloc(BINDS, sizeof *images);
    assert(images);
    PoolRec pool = {0};
    for (unsigned i = 0; i < BINDS; ++i) {
        images[i].image = i + 1;
        images[i].fact.placement = (VkNativePlacement){.offset = i * 16, .size = 16, .memory = 7};
        images[i].pool_next = pool.bound_images;
        pool.bound_images = &images[i];
        images[i].pool_placement = &pool;
    }
    const unsigned members[] = {0, 31, 32, 33, 34, 63};
    images[31].fact.placement.size = 32;
    images[34].fact.placement.offset = 33 * 16 - 1;
    images[34].fact.placement.memory = 8;
    for (unsigned j = 0; j < sizeof members / sizeof *members; ++j) {
        VkNativeImageHold *p = &images[members[j]];
        p->plane.owner.id = p->image + 2;
        p->plane.output.scene = 1;
        placed_plane_index_add(p);
    }
    const RcRegistryPosition at = {1, 1};
    placed_overlap_written(&images[32], 0, NULL, at, 1);
    const unsigned reference = 31 + 1;
    assert(affect[reference] == 1 && !images[31].plane.output.scene && !affect[33] && !affect[34]);
    assert(images[32].plane.output.scene && images[33].plane.output.scene && images[34].plane.output.scene);
    unsigned indexed[1024];
    memcpy(indexed, affect, sizeof indexed);
    memset(affect, 0, sizeof affect);
    pool.placed_planes_disabled = 1;
    placed_overlap_written(&images[32], 0, NULL, at, 1);
    assert(!memcmp(indexed, affect, sizeof affect));
    pool.placed_planes_disabled = 0;
    placed_plane_index_remove(&images[31]);
    images[31].plane.owner.id = 0;
    memset(affect, 0, sizeof affect);
    placed_overlap_written(&images[32], 1, "discard", at, 1);
    assert(!affect[reference] && affect[33] == 1 && !images[32].plane.output.scene);
    assert(pool.placed_planes.n == 5);
    free(pool.placed_planes.e); free(pool.placed_planes.maxhi); free(images);
    puts("Physical overlap: indexed six active planes among 1000 binds; nested, adjacent, other memory, self, removal and legacy fallback matched.");
}

static void writable(void) {
    const uint64_t base = 64ull << FRZ_SHIFT;
    const uint64_t other = 96ull << FRZ_SHIFT;
    const uint64_t span = 1ull << FRZ_SHIFT;
    for (int i = 63; i >= 0; --i) {
        const uint64_t offset = 16 * PAGE * i / 4;
        assert(old_writable(base + offset, base + offset + 16, base + span, 1));
        assert(old_writable(other + offset, other + offset + 16, other + span, 1));
    }
    const int before = os_queries;
    os_queries = 0;
    for (int i = 63; i >= 0; --i) {
        const uint64_t offset = 16 * PAGE * i / 4;
        assert(cpu_result_native_writable(base + offset, base + offset + 16, base, base + span, 1));
        assert(cpu_result_native_writable(other + offset, other + offset + 16, other, other + span, 1));
    }
    assert(os_queries == 2 && before == 128);
    printf("CPU writable receipt: %d to %d OS lookups across 128 colliding, descending queries.\n", before, os_queries);
    readonly = base + PAGE;
    ++fake_prot;
    assert(!cpu_result_native_writable(readonly, readonly + 16, base, base + span, 1));
    unsigned probed = os_queries;
    assert(cpu_result_native_writable(base, base + 16, base, base + span, 1));
    assert(os_queries > probed);
    ++fake_map;
    probed = os_queries;
    assert(cpu_result_native_writable(base, base + 16, base, base + span, 1));
    assert(os_queries > probed);
    probed = os_queries;
    assert(!cpu_result_native_writable(readonly, readonly + 16, base, base + span, 0));
    assert(os_queries == 1 + probed);
    assert(!cpu_result_native_writable(base + span - 8, base + span + 8, base, base + 2 * span, 1));
}

int main(void) { retirement(); aliases(); writable(); return 0; }
