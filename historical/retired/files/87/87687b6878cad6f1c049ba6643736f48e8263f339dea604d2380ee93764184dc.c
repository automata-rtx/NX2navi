#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvn_hmap.h"
#include "nvn_pool_index.h"

typedef struct VkNativeRetireWatch {
    struct VkNativeRetireWatch *next, *prev;
    unsigned *retired_count;
} VkNativeRetireWatch;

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

int vk_native_image_hold_retired(const VkNativeImageHold *hold) {
    return hold && (__atomic_load_n(&hold->retired, __ATOMIC_ACQUIRE) ||
                    __atomic_load_n(&hold->table_disused, __ATOMIC_ACQUIRE));
}

void vk_native_image_retire_watch(VkNativeImageHold *hold, VkNativeRetireWatch *watch, unsigned *retired_count) {
    native_image_lock();
    *watch = (VkNativeRetireWatch){.next = hold->retire_watches, .retired_count = retired_count};
    if (watch->next) watch->next->prev = watch;
    hold->retire_watches = watch;
    if (vk_native_image_hold_retired(hold)) __atomic_fetch_add(retired_count, 1u, __ATOMIC_RELEASE);
    plat_rmutex_unlock(&cmd_lock);
}

void vk_native_image_retire_unwatch(VkNativeImageHold *hold, VkNativeRetireWatch *watch) {
    native_image_lock();
    if (watch->next) watch->next->prev = watch->prev;
    if (watch->prev) watch->prev->next = watch->next;
    else hold->retire_watches = watch->next;
    if (vk_native_image_hold_retired(hold)) __atomic_fetch_sub(watch->retired_count, 1u, __ATOMIC_RELEASE);
    plat_rmutex_unlock(&cmd_lock);
}


static void native_image_retire_changed(VkNativeImageHold *hold, int before) {
    int after = vk_native_image_hold_retired(hold);
    if (before != after)
        for (VkNativeRetireWatch *watch = hold->retire_watches; watch; watch = watch->next)
            __atomic_fetch_add(watch->retired_count, after ? 1u : -1u, __ATOMIC_RELEASE);
}

void vk_native_image_table_disuse(VkImage image, int disused) {
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image);
    if (hold && hold->table_selected) {
        int before = vk_native_image_hold_retired(hold);
        __atomic_store_n(&hold->table_disused, (unsigned)disused, __ATOMIC_RELEASE);
        native_image_retire_changed(hold, before);
        if (disused && hold->uses) vk_exec_texture_publications_request_reclaim();
    }
    plat_rmutex_unlock(&cmd_lock);
}


static VkNativeImageHold *native_image_detach(VkImage image) {
    VkNativeImageHold **link = native_image_link(image);
    VkNativeImageHold *hold = *link;
    if (hold) {
        *link = hold->next;
        hold->next = NULL;
        int before = vk_native_image_hold_retired(hold);
        __atomic_store_n(&hold->retired, 1, __ATOMIC_RELEASE);
        native_image_retire_changed(hold, before);
        if (hold->table_selected && hold->uses) vk_exec_texture_publications_request_reclaim();
    }
    return hold;
}


static int texture_publication_watch_reserve(nvn_hmap *map) {
    if ((map->n + 1) * 4 <= map->cap * 3) return 1;
    // Reserve before calling nvn_hm_put so an optional index can decline cleanly under pressure.
    nvn_hmap grown = {.klen = sizeof(VkNativeImageHold *), .cap = map->cap ? map->cap * 2 : 64};
    grown.keys = malloc((size_t)grown.cap * grown.klen);
    grown.vals = calloc(grown.cap, sizeof *grown.vals);
    if (!grown.keys || !grown.vals) { free(grown.keys); free(grown.vals); return 0; }
    for (uint32_t i = 0; i < map->cap; ++i)
        if (map->vals[i]) nvn_hm_put(&grown, map->keys + (size_t)i * map->klen, map->vals[i]);
    free(map->keys);
    free(map->vals);
    *map = grown;
    return 1;
}

static void texture_publication_disable_native_watches(TextureImagePublication *publication) {
    nvn_hmap *map = &publication->native_watches;
    for (uint32_t i = 0; i < map->cap; ++i) {
        TexturePublicationNativeWatch *watch = map->vals[i];
        if (watch) {
            VkNativeImageHold *native;
            memcpy(&native, map->keys + (size_t)i * map->klen, sizeof native);
            vk_native_image_retire_unwatch(native, &watch->retirement);
            free(watch);
        }
    }
    free(map->keys);
    free(map->vals);
    *map = (nvn_hmap){0};
    publication->native_watches_disabled = 1;
}

static void texture_publication_native_watch(TextureImagePublication *publication, VkNativeImageHold *native) {
    if (publication->native_watches_disabled) return;
    TexturePublicationNativeWatch *watch = nvn_hm_get(&publication->native_watches, &native);
    if (!watch) {
        watch = malloc(sizeof *watch);
        if (!watch || !texture_publication_watch_reserve(&publication->native_watches)) {
            free(watch);
            texture_publication_disable_native_watches(publication);
            return;
        }
        watch->entries = 0;
        vk_native_image_retire_watch(native, &watch->retirement, &publication->retired_native);
        nvn_hm_put(&publication->native_watches, &native, watch);
    }
    ++watch->entries;
}

static void texture_publication_native_unwatch(TextureImagePublication *publication, VkNativeImageHold *native) {
    if (publication->native_watches_disabled) return;
    TexturePublicationNativeWatch *watch = nvn_hm_get(&publication->native_watches, &native);
    if (!watch || !watch->entries) rt_fatal("vk: indexed publication lost its native retirement watch");
    if (--watch->entries) return;
    vk_native_image_retire_unwatch(native, &watch->retirement);
    nvn_hm_del(&publication->native_watches, &native);
    free(watch);
}


int vk_texture_publication_has_retired(TextureImagePublication *publication) {
    if (!publication) return 0;
    lock();
    int retired = __atomic_load_n(&publication->retired_native, __ATOMIC_ACQUIRE) != 0;
    for (TextureUseNode *p = publication->head; !retired && p; p = p->next)
        if (p->use.instance->queued) { retired = 1; break; }
    if (publication->native_watches_disabled)
        for (uint32_t i = 0; !retired && i < publication->entry_capacity; ++i)
            retired = vk_native_image_hold_retired(publication->entries[i].native);
    unlock();
    return retired;
}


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
static void placed_plane_index_add(VkNativeImageHold *hold) {
    PoolRec *pool = hold->pool_placement;
    if (!pool || pool->placed_planes_disabled) return;
    const VkNativePlacement *placement = &hold->fact.placement;
    const pidx_ent range = {.lo = placement->offset, .hi = placement->offset + placement->size,
                            .buf = hold, .key = hold};
    if (pidx_insert(&pool->placed_planes, &range)) return;
    pool->placed_planes_disabled = 1;
    free(pool->placed_planes.e);
    free(pool->placed_planes.maxhi);
    pool->placed_planes = (pidx){0};
}

static void placed_plane_index_remove(const VkNativeImageHold *hold) {
    PoolRec *pool = hold->pool_placement;
    if (pool && !pool->placed_planes_disabled && !pidx_remove(&pool->placed_planes, hold, NULL))
        rt_fatal("vk: placed plane lost its physical overlap entry");
}


static int placed_overlap(const VkNativePlacement *a, const VkNativePlacement *b) {
    return a->size && b->size && a->memory == b->memory &&
        a->offset < b->offset + b->size && b->offset < a->offset + a->size;
}

static void placed_peer_written(VkNativeImageHold *peer, const VkNativeImageHold *writer, int include_self,
                                const char *reason, RcRegistryPosition at, uint64_t part) {
    if ((!include_self && peer == writer) || !peer->plane.owner.id ||
        !placed_overlap(&writer->fact.placement, &peer->fact.placement)) return;
    const RcRegistryImageBinding binding = {(uint64_t)(uintptr_t)peer->image, peer->plane.owner};
    placed_lifecycle_lost(peer, writer, peer == writer ? reason : "physical-alias-write", at, part);
    rc_registry_native_attachment_discard(rc_registry_runtime(), binding);
    rc_registry_image_hold_unordered(rc_registry_runtime(), binding.image, &peer->plane.owner, 1);
    peer->plane.output = (RcRegistryPosition){0};
    peer->plane.initialization = (RcRegistryNativeImageOrder){0};
    peer->placed_layout = (VkPlacedLayout){0};
    peer->placed_frontier = (RcRegistryOpaqueFrontier){0};
}

static void placed_overlap_written(const VkNativeImageHold *writer, int include_self, const char *reason,
                                   RcRegistryPosition at, uint64_t part) {
    const PoolRec *pool = writer->pool_placement;
    if (pool->placed_planes_disabled) {
        for (VkNativeImageHold *peer = pool->bound_images; peer; peer = peer->pool_next)
            placed_peer_written(peer, writer, include_self, reason, at, part);
        return;
    }
    const VkNativePlacement *actual = &writer->fact.placement;
    if (!actual->size) return;
    const pidx *index = &pool->placed_planes;
    for (int i = pidx_upper(index, actual->offset + actual->size - 1) - 1;
         i >= 0 && index->maxhi[i] > actual->offset; --i)
        if (index->e[i].hi > actual->offset)
            placed_peer_written(index->e[i].buf, writer, include_self, reason, at, part);
}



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
typedef struct {
    uint64_t lo, hi, mapping, protection;
} OldRun;

// Under frz_lock. Each receipt covers only an actually queried writable native run inside one ordinary
// guest mapping region. Mapping and protection mutations have independent version stamps.
enum { CPU_RESULT_WRITABLE_RUNS = 32 };
static OldRun old_receipts[CPU_RESULT_WRITABLE_RUNS];

static int old_writable(uint64_t address, uint64_t end, uint64_t mapped_end, int ordinary) {
    const uint32_t region = (uint32_t)(address >> FRZ_SHIFT);
    if (!ordinary || (end - 1) >> FRZ_SHIFT != region) {
        uint64_t native_end;
        return plat_mem_state(address, end, &native_end) == PLAT_PROT_RW && native_end >= end;
    }
    const uint64_t mapping_now = mem_mapping_region(region);
    const uint64_t protection_now = mem_protection_region(region);
    if (!mapping_now || !protection_now) return 0;
    OldRun *known = &old_receipts[region % CPU_RESULT_WRITABLE_RUNS];
    if (address >= known->lo && end <= known->hi && known->mapping == mapping_now &&
        known->protection == protection_now) return 1;

    const uint64_t region_end = ((uint64_t)region + 1) << FRZ_SHIFT;
    const uint64_t limit = mapped_end < region_end ? mapped_end : region_end;
    const uint64_t lo = address & ~(PAGE - 1);
    uint64_t native_end;
    if (plat_mem_state(lo, limit, &native_end) != PLAT_PROT_RW || native_end < end) return 0;
    *known = (OldRun){lo, native_end, mapping_now, protection_now};
    return 1;
}


typedef struct {
    uint64_t lo, hi, mapping, protection;
} CpuResultWritableRun;

// Under frz_lock. Each receipt covers only an actually queried writable native run inside one ordinary
// guest mapping region. Mapping and protection mutations have independent version stamps.
enum { CPU_RESULT_WRITABLE_SETS = 16, CPU_RESULT_WRITABLE_WAYS = 2 };
static CpuResultWritableRun cpu_result_writable[CPU_RESULT_WRITABLE_SETS][CPU_RESULT_WRITABLE_WAYS];

static int cpu_result_native_writable(uint64_t address, uint64_t end, uint64_t mapped_base,
                                      uint64_t mapped_end, int ordinary) {
    const uint32_t region = (uint32_t)(address >> FRZ_SHIFT);
    if (!ordinary || (end - 1) >> FRZ_SHIFT != region) {
        uint64_t native_end;
        return plat_mem_state(address, end, &native_end) == PLAT_PROT_RW && native_end >= end;
    }
    const uint64_t mapping_now = mem_mapping_region(region);
    const uint64_t protection_now = mem_protection_region(region);
    if (!mapping_now || !protection_now) return 0;
    CpuResultWritableRun *set = cpu_result_writable[(region ^ (region >> 4)) % CPU_RESULT_WRITABLE_SETS];
    for (int i = 0; i < CPU_RESULT_WRITABLE_WAYS; ++i) {
        const CpuResultWritableRun known = set[i];
        if (address >= known.lo && end <= known.hi && known.mapping == mapping_now &&
            known.protection == protection_now) {
            if (i) set[1] = set[0], set[0] = known;
            return 1;
        }
    }

    const uint64_t region_end = ((uint64_t)region + 1) << FRZ_SHIFT;
    const uint64_t limit = mapped_end < region_end ? mapped_end : region_end;
    const uint64_t region_start = (uint64_t)region << FRZ_SHIFT;
    uint64_t lo = mapped_base > region_start ? mapped_base : region_start;
    const uint64_t page = address & ~(PAGE - 1);
    uint64_t native_end;
    if (plat_mem_state(lo, limit, &native_end) != PLAT_PROT_RW || native_end < end) {
        if (lo == page || plat_mem_state(page, limit, &native_end) != PLAT_PROT_RW || native_end < end) return 0;
        lo = page;
    }
    set[1] = set[0];
    set[0] = (CpuResultWritableRun){lo, native_end, mapping_now, protection_now};
    return 1;
}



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
