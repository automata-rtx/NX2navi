#ifndef NAMED_POOL_WORKER_REUSE_KEY_H
#define NAMED_POOL_WORKER_REUSE_KEY_H

#include <stdint.h>

typedef struct {
    uint64_t mapping, protection, bytes, topology, images, authority, content, schedule;
} NamedPoolReuseEpoch;

typedef struct {
    NamedPoolReuseEpoch epoch;
    uint64_t fence, scene, ordinal, next_scene, next_ordinal;
    uint64_t projection, observation, pool, authored, generation, image_cursor, image_lineage;
    uint64_t sampler_pool, sampler_version, sampler_policy;
    uint32_t root, kinds, texture_epoch;
} NamedPoolReuseKey;

static inline int named_pool_sources_equal(NamedPoolReuseEpoch a, NamedPoolReuseEpoch b) {
    return a.mapping && a.protection && a.bytes && a.topology && a.images &&
           a.mapping == b.mapping && a.protection == b.protection && a.bytes == b.bytes &&
           a.topology == b.topology && a.images == b.images;
}

static inline int named_pool_epoch_equal(NamedPoolReuseEpoch a, NamedPoolReuseEpoch b) {
    return named_pool_sources_equal(a, b) && a.authority && a.authority == b.authority &&
           a.content == b.content && a.schedule == b.schedule;
}

/* Publication numbers describe live, owned objects. The caller holds both table and pool ownership. */
static inline int named_pool_key_matches(const NamedPoolReuseKey *sealed, const NamedPoolReuseKey *live) {
    return sealed->root && live->root == sealed->root && sealed->generation &&
           live->generation == sealed->generation && sealed->projection && live->projection == sealed->projection &&
           sealed->observation && sealed->observation != UINT64_MAX && live->observation == sealed->observation &&
           sealed->authored && live->authored == sealed->authored && sealed->pool && live->pool == sealed->pool &&
           sealed->fence && live->fence == sealed->fence && sealed->scene && live->scene == sealed->scene &&
           live->ordinal >= sealed->ordinal && live->texture_epoch == sealed->texture_epoch &&
           live->kinds == sealed->kinds && live->image_cursor == sealed->image_cursor &&
           live->image_lineage == sealed->image_lineage && sealed->sampler_pool &&
           live->sampler_pool == sealed->sampler_pool && live->sampler_version == sealed->sampler_version &&
           live->sampler_policy == sealed->sampler_policy &&
           (!sealed->next_scene || live->scene < sealed->next_scene ||
            (live->scene == sealed->next_scene && live->ordinal < sealed->next_ordinal)) &&
           named_pool_sources_equal(sealed->epoch, live->epoch);
}

#endif
