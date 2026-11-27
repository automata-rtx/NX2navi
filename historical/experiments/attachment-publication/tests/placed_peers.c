#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { uint64_t id; } RcRegistryWrite;
typedef struct { uint64_t image; RcRegistryWrite hold; } RcRegistryImageBinding;
typedef struct { uint64_t token; } RcRegistryNativeImageOrder, VkPlacedLayout, RcRegistryOpaqueFrontier;
typedef struct { uint64_t memory, offset, size; } VkNativePlacement;
typedef struct VkNativeImageHold VkNativeImageHold;
typedef struct { VkNativeImageHold *bound_images; uint64_t bound_images_revision; } PoolRec;
struct VkNativeImageHold {
    uint64_t image;
    struct { uint64_t generation; VkNativePlacement placement; } fact;
    struct { RcRegistryWrite owner; RcRegistryPosition output; RcRegistryNativeImageOrder initialization; } plane;
    VkPlacedLayout placed_layout;
    RcRegistryOpaqueFrontier placed_frontier;
    PoolRec *pool_placement;
    VkNativeImageHold *pool_next;
};

static int route_cadence_on;
static struct { uint64_t frames; } gfx_counters;
static uint64_t inspected, ids[640];
static uint32_t issued, discarded, unordered;
static int allocation_blocked;
static unsigned allocation_calls;
static void *tested_realloc(void *p, size_t size) {
    ++allocation_calls;
    return allocation_blocked ? NULL : realloc(p, size);
}
static void rt_log(const char *fmt, ...) { (void)fmt; }
static int *rc_registry_runtime(void) { return NULL; }
static void placed_lifecycle_lost(VkNativeImageHold *peer, const VkNativeImageHold *writer,
                                  const char *reason, RcRegistryPosition at, uint64_t part) {
    assert(at.scene == 9 && at.ordinal == 7 && part == 8);
    assert(!strcmp(reason, peer == writer ? "self" : "physical-alias-write"));
    ids[issued++] = peer->image;
}
static void rc_registry_native_attachment_discard(int *registry, RcRegistryImageBinding binding) {
    (void)registry;
    assert(binding.image && binding.hold.id && discarded < issued && ids[discarded] == binding.image);
    ++discarded;
}
static void rc_registry_image_hold_unordered(int *registry, uint64_t image, RcRegistryWrite *hold, uint32_t count) {
    (void)registry;
    assert(count == 1 && hold->id && unordered < issued && ids[unordered] == image);
    ++unordered;
}
static int measured_overlap(const VkNativePlacement *a, const VkNativePlacement *b);

#include "placed_peers_impl.h"

static int measured_overlap(const VkNativePlacement *a, const VkNativePlacement *b) {
    ++inspected;
    return placed_overlap(a, b);
}

enum { HOLDERS = 640 };
static VkNativeImageHold holders[HOLDERS], original[HOLDERS], candidate[HOLDERS];
static PoolRec pool;
static void add(unsigned slot, uint64_t offset, uint64_t size, int owned) {
    holders[slot] = (VkNativeImageHold){
        .image = slot + 1, .fact = {slot + 1, {1, offset, size}}, .plane = {.owner = {owned}}, .pool_placement = &pool,
        .pool_next = pool.bound_images,
    };
    pool.bound_images = &holders[slot];
    placed_peers_changed(&pool);
}

static uint64_t compare(unsigned writer, int self, unsigned callbacks, uint64_t *prior_queries) {
    memcpy(original, holders, sizeof holders);
    issued = discarded = unordered = 0;
    inspected = 0;
    const RcRegistryPosition output = {9, 7};
    placed_overlap_written(&holders[writer], self, "self", output, 8);
    assert(issued == callbacks && discarded == callbacks && unordered == callbacks);
    const uint64_t checks = inspected;
    uint64_t expected[HOLDERS];
    memcpy(expected, ids, issued * sizeof ids[0]);
    memcpy(candidate, holders, sizeof holders);
    memcpy(holders, original, sizeof holders);
    issued = discarded = unordered = 0;
    inspected = 0;
    original_overlap_written(&holders[writer], self, "self", output, 8);
    assert(issued == callbacks && discarded == callbacks && unordered == callbacks);
    assert(!memcmp(expected, ids, callbacks * sizeof ids[0]));
    for (unsigned i = 0; i < HOLDERS; ++i)
        assert(holders[i].plane.output.scene == candidate[i].plane.output.scene &&
               holders[i].plane.initialization.token == candidate[i].plane.initialization.token &&
               holders[i].placed_layout.token == candidate[i].placed_layout.token &&
               holders[i].placed_frontier.token == candidate[i].placed_frontier.token);
    if (prior_queries) *prior_queries = inspected;
    return checks;
}

int main(void) {
    add(0, 0, 50, 1);
    for (unsigned i = 1; i < 160; ++i) add(i, 64 * i, 16, 1);
    add(160, 8, 8, 0);
    compare(0, 0, 0, NULL);
    // Owner activation is only a logical transition. The peer must already exist in the physical receipt.
    holders[160].plane.owner.id = 777;
    holders[160].placed_layout.token = 99;
    uint64_t old;
    assert(!compare(0, 0, 1, &old) && old == 160);
    uint64_t comparisons = old;
    for (unsigned i = 0; i < 99; ++i) {
        assert(!compare(0, 0, 1, &old));
        comparisons += old;
    }

    // Existing add, replacement, and unlink each invalidate a cached physical result.
    add(161, 4, 8, 1);
    assert(compare(0, 0, 2, NULL));
    assert(!compare(0, 0, 2, NULL));
    holders[161].fact.placement.offset = 4096;
    placed_peers_changed(&pool);
    assert(compare(0, 0, 1, NULL));
    pool.bound_images = holders[161].pool_next;
    placed_peers_changed(&pool);
    memset(&holders[161], 0, sizeof holders[161]);
    assert(compare(0, 0, 1, NULL));
    assert(!compare(0, 0, 1, NULL));
    assert(!compare(0, 1, 2, NULL));  // Original self-invalidation callback and order.

    for (unsigned i = 161; i < 171; ++i) add(i, 1, 20, 1);
    assert(compare(0, 0, 11, NULL));
    assert(!compare(0, 0, 11, NULL));
    assert(!compare(0, 1, 12, NULL));
    add(171, 400000, 50, 1);
    holders[171].fact.generation = holders[0].fact.generation + PLACED_PEER_CACHE_SLOTS;
    assert(compare(171, 0, 0, NULL));
    assert(!compare(171, 0, 0, NULL));
    assert(compare(0, 0, 11, NULL));  // Direct-map collision can only evict the proof.
    assert(!compare(0, 0, 11, NULL));

    // Cache 241 actual peers, and keep late owner activation and callback order after reuse.
    for (unsigned i = 172; i < 401; ++i) add(i, 3, 16, 1);
    add(401, 4, 10, 0);
    assert(compare(0, 0, 240, NULL));
    assert(!compare(0, 0, 240, &old));
    const uint64_t wide_avoided = old;
    holders[401].plane.owner.id = 10000;
    assert(!compare(0, 0, 241, NULL));
    assert(!compare(0, 1, 242, NULL));
    for (unsigned i = 402; i < 417; ++i) add(i, 6, 16, 1);
    assert(compare(0, 0, 256, NULL));
    assert(compare(0, 0, 256, NULL));  // Above the 256-entry bound, including self.
    for (unsigned i = 416; i > 401; --i) {
        pool.bound_images = holders[i].pool_next;
        placed_peers_changed(&pool);
    }
    assert(compare(0, 0, 241, NULL));
    assert(!compare(0, 0, 241, NULL));

    PlacedPeerCache *cache = &placed_peer_cache[holders[0].fact.generation % PLACED_PEER_CACHE_SLOTS];
    free(cache->large);
    *cache = (PlacedPeerCache){0};
    allocation_blocked = 1;
    unsigned attempts = allocation_calls;
    assert(compare(0, 0, 241, NULL) && allocation_calls == attempts + 1);
    assert(compare(0, 1, 242, NULL) && allocation_calls == attempts + 1);
    allocation_blocked = 0;
    placed_peers_changed(&pool);
    assert(compare(0, 0, 241, NULL));
    assert(!compare(0, 0, 241, NULL));

    pool.bound_images_revision = UINT64_MAX - 1;
    placed_peers_changed(&pool);
    assert(compare(171, 0, 0, NULL));
    assert(compare(171, 0, 0, NULL));
    printf("Equivalent per-peer effects and order, including dynamic owner activation, generation change, "
           "unlink, collision, allocation failure, and saturation. %llu physical comparisons to zero on 100 "
           "small hits; %llu to zero on a 241-peer hit.\n",
           (unsigned long long)comparisons, (unsigned long long)wide_avoided);
    for (unsigned i = 0; i < PLACED_PEER_CACHE_SLOTS; ++i) free(placed_peer_cache[i].large);
}
