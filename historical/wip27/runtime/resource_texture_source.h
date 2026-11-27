// CPU-source proof adaptation. Ordered proofs describe a read position; exact prepared versions own their bytes
// independently. A proof for an earlier draw is never a current-source shortcut for a later draw.
#pragma once
#include "resource_core_registry.h"
typedef struct {
    RcRegistryObservation legacy;
    RcRegistryReadObservation ordered;
} TextureSourceAuthority;
static inline RcRegistryResult texture_authority_observe(RcRegistry *r, RcRegistryHandle source,
    uint64_t scope, RcRegistryPosition position, TextureSourceAuthority *out) {
    *out = (TextureSourceAuthority){0};
    return rc_registry_position_valid(position) ? rc_registry_observe_at(r, source, scope, position, &out->ordered) :
        rc_registry_observe(r, source, scope, &out->legacy);
}
static inline int texture_authority_current(RcRegistry *r, const TextureSourceAuthority *a,
                                            RcRegistryPosition position) {
    if (rc_registry_position_valid(a->ordered.position))
        return !rc_registry_position_compare(position, a->ordered.position) &&
            rc_registry_read_observation_current(r, &a->ordered);
    return rc_registry_observation_current(r, &a->legacy);
}
// Retaining the cutoff of bytes already uploaded does not grant another read or publish a current resource.
// The next source observation must acquire permission again before it can reuse this byte provenance.
static inline int texture_authority_content_current(RcRegistry *r, const TextureSourceAuthority *a) {
    if (!rc_registry_position_valid(a->ordered.position)) return rc_registry_content_current(r, &a->legacy);
    RcRegistryObservation content = {.handle = a->ordered.handle, .range = a->ordered.range,
        .content_revision = a->ordered.content_revision, .guard = a->ordered.guard};
    return rc_registry_content_current(r, &content);
}
static inline int texture_authority_same(const TextureSourceAuthority *a, const TextureSourceAuthority *b) {
    // Both observation modes capture the record's content revision under the registry lock. A maintenance read
    // and an ordered draw can retain the same memory cutoff without uploading again merely because their
    // permission differs. The caller must obtain and validate a new observation in its current mode; this
    // comparison preserves byte provenance only and cannot authorize a read through an unresolved producer.
    int ao = rc_registry_position_valid(a->ordered.position), bo = rc_registry_position_valid(b->ordered.position);
    RcRegistryHandle ah = ao ? a->ordered.handle : a->legacy.handle;
    RcRegistryHandle bh = bo ? b->ordered.handle : b->legacy.handle;
    uint64_t ar = ao ? a->ordered.content_revision : a->legacy.content_revision;
    uint64_t br = bo ? b->ordered.content_revision : b->legacy.content_revision;
    uint64_t ag = ao ? a->ordered.guard : a->legacy.guard, bg = bo ? b->ordered.guard : b->legacy.guard;
    RcSourceRange ra = ao ? a->ordered.range : a->legacy.range, rb = bo ? b->ordered.range : b->legacy.range;
    return ah.id && ah.id == bh.id && ah.index == bh.index && ar && ar == br && ag && ag == bg &&
        rc_range_valid(ra) && rc_range_equal(ra, rb);
}
