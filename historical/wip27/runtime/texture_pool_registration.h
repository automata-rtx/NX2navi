// Texture table adapters serialize these calls together with their original pool and registration changes.
#pragma once

#include <stdlib.h>
#include <string.h>
#include "resource_core_registry.h"

// This declaration is private to the authored image table. It uses the registry's existing history horizon.
RcRegistryResult rc_registry_retire_registration(RcRegistry *, uint64_t key, uint64_t object);

enum { IMAGE_TABLE_CELL_BITS = 20, IMAGE_TABLE_CHANGES = 65536 };

typedef struct ImageTableRegistration {
    struct ImageTableRegistration *retired_next;
    struct ImageTableRegistration *object_next, *object_previous;
    RcRegistryHandle handle;
    uint64_t publication, pool, mapping, finalized;
    uint32_t cell;
    tex_t descriptor;
    view_t view;
    uint8_t has_view, wanted;
} ImageTableRegistration;

typedef struct {
    uint64_t pool;
    uint32_t cell;
} ImageTableChange;

typedef struct {
    RcRegistry *registry;
    ImageTableRegistration *retired_head, *retired_tail;
    uint32_t retired;
    uint64_t publication;
    ImageTableChange *changes;
    void (*dispose)(ImageTableRegistration *);
} ImageTableRegistrations;

typedef struct {
    RcRegistryScope horizon;
    uint64_t publication;
} ImageTableRegistrationCut;

static uint64_t image_table_registration_key(uint64_t pool, uint32_t cell) {
    if (!pool || pool > (UINT64_MAX >> (IMAGE_TABLE_CELL_BITS + 1)) || cell >= (1u << IMAGE_TABLE_CELL_BITS))
        return 0;
    return pool << (IMAGE_TABLE_CELL_BITS + 1) | (uint64_t)(cell + 1);
}

static int image_table_registrations_init(ImageTableRegistrations *store, RcRegistryConfig config) {
    RcRegistry *registry = rc_registry_create(config);
    ImageTableChange *changes = registry ? calloc(IMAGE_TABLE_CHANGES, sizeof *changes) : NULL;
    if (!changes) {
        rc_registry_destroy(registry);
        return 0;
    }
    *store = (ImageTableRegistrations){.registry = registry, .publication = 1, .changes = changes};
    return 1;
}

static void image_table_registration_collect(ImageTableRegistrations *store, uint32_t bound) {
    rc_registry_collect(store->registry, bound);
    if (bound > store->retired) bound = store->retired;
    while (bound--) {
        ImageTableRegistration *record = store->retired_head;
        store->retired_head = record->retired_next;
        if (!store->retired_head) store->retired_tail = NULL;
        record->retired_next = NULL;
        RcRegistryRecord retained;
        if (rc_registry_get(store->registry, record->handle, &retained) == RC_REGISTRY_STALE) {
            if (store->dispose) store->dispose(record);
            free(record);
            store->retired--;
        } else {
            if (store->retired_tail) store->retired_tail->retired_next = record;
            else store->retired_head = record;
            store->retired_tail = record;
        }
    }
}

static int image_table_registrations_finish(ImageTableRegistrations *store) {
    RcRegistryStats stats = rc_registry_stats(store->registry);
    if (stats.live_descriptors || stats.scopes || stats.captures) return 0;
    image_table_registration_collect(store, store->retired);
    if (store->retired) return 0;
    rc_registry_destroy(store->registry);
    free(store->changes);
    *store = (ImageTableRegistrations){0};
    return 1;
}

static void image_table_registration_retire(ImageTableRegistrations *store, ImageTableRegistration *record) {
    if (!record) return;
    if (store->retired_tail) store->retired_tail->retired_next = record;
    else store->retired_head = record;
    store->retired_tail = record;
    store->retired++;
    image_table_registration_collect(store, 32);
}

static RcRegistryResult image_table_registration_cut(ImageTableRegistrations *store, ImageTableRegistrationCut *cut) {
    *cut = (ImageTableRegistrationCut){0};
    RcRegistryResult result = rc_registry_scope_begin(store->registry, &cut->horizon);
    if (result == RC_REGISTRY_OK) cut->publication = store->publication;
    return result;
}

static RcRegistryResult image_table_registration_release(ImageTableRegistrations *store, ImageTableRegistrationCut *cut) {
    RcRegistryResult result = rc_registry_scope_end(store->registry, cut->horizon);
    if (result == RC_REGISTRY_OK) {
        *cut = (ImageTableRegistrationCut){0};
        image_table_registration_collect(store, 64);
    }
    return result;
}

static ImageTableRegistration *image_table_registration_find(const ImageTableRegistrations *store,
        uint64_t pool, uint32_t cell, const ImageTableRegistrationCut *cut) {
    RcRegistryRecord record;
    uint64_t key = image_table_registration_key(pool, cell);
    if (!key || (cut && !cut->horizon.id) || rc_registry_resolve(store->registry, key,
            cut ? cut->horizon : (RcRegistryScope){0}, &record) != RC_REGISTRY_OK) return NULL;
    return (ImageTableRegistration *)(uintptr_t)record.interpretation;
}

static uint64_t image_table_registration_changed(ImageTableRegistrations *store, uint64_t pool, uint32_t cell) {
    uint64_t publication = ++store->publication;
    store->changes[publication % IMAGE_TABLE_CHANGES] = (ImageTableChange){pool, cell};
    return publication;
}

static RcRegistryResult image_table_registration_publish(ImageTableRegistrations *store, uint64_t pool,
        uint32_t cell, const tex_t *descriptor, const view_t *view, uint64_t mapping) {
    uint64_t key = image_table_registration_key(pool, cell);
    if (!key || !descriptor) return RC_REGISTRY_INVALID;
    ImageTableRegistration *old = image_table_registration_find(store, pool, cell, NULL);
    if (old && !old->finalized && old->mapping == mapping && !memcmp(&old->descriptor, descriptor, sizeof *descriptor) &&
        old->has_view == (view != NULL) && (!view || !memcmp(&old->view, view, sizeof *view))) return RC_REGISTRY_OK;
    if (store->publication == UINT64_MAX) return RC_REGISTRY_EXHAUSTED;

    ImageTableRegistration *new = calloc(1, sizeof *new);
    if (!new) return RC_REGISTRY_CAPACITY;
    *new = (ImageTableRegistration){.pool = pool, .cell = cell, .descriptor = *descriptor, .mapping = mapping};
    if (view) { new->view = *view; new->has_view = 1; }
    RcSourceRange range = {1, (uint64_t)(uintptr_t)descriptor->mem, descriptor->L.size};
    if (!rc_range_valid(range)) range = (RcSourceRange){1, 0, 1};
    uint64_t object = descriptor->serial ? descriptor->serial : UINT64_MAX;
    RcRegistryResult result = rc_registry_register(store->registry, key, object, range,
                                                  (uint64_t)(uintptr_t)new, &new->handle);
    if (result != RC_REGISTRY_OK) {
        free(new);
        return result;
    }
    new->publication = image_table_registration_changed(store, pool, cell);
    image_table_registration_retire(store, old);
    return RC_REGISTRY_OK;
}

static RcRegistryResult image_table_registration_remove(ImageTableRegistrations *store, uint64_t pool,
        uint32_t cell, uint64_t object) {
    ImageTableRegistration *old = image_table_registration_find(store, pool, cell, NULL);
    if (!old || old->descriptor.serial != object) return RC_REGISTRY_STALE;
    if (store->publication == UINT64_MAX) return RC_REGISTRY_EXHAUSTED;
    RcRegistryResult result = rc_registry_retire_registration(store->registry, image_table_registration_key(pool, cell),
                                                              object ? object : UINT64_MAX);
    if (result == RC_REGISTRY_OK) {
        image_table_registration_changed(store, pool, cell);
        image_table_registration_retire(store, old);
    }
    return result;
}

static int image_table_registration_changes(const ImageTableRegistrations *store, uint64_t pool,
        uint64_t first, uint64_t last, void (*visit)(uint32_t cell, void *), void *context) {
    uint64_t older = first < last ? first : last, newer = first < last ? last : first;
    if (!older || newer > store->publication || store->publication - older > IMAGE_TABLE_CHANGES) return 0;
    while (older < newer) {
        const ImageTableChange change = store->changes[++older % IMAGE_TABLE_CHANGES];
        if (change.pool == pool) visit(change.cell, context);
    }
    return 1;
}
