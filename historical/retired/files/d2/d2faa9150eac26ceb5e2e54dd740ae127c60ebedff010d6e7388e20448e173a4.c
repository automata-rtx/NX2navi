#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <windows.h>

typedef struct {
    void *mem;
    uint64_t serial;
    struct { uint64_t size; } L;
} tex_t;
typedef struct { uint16_t layer, level; } view_t;
#include "texture_pool_registration.h"

typedef struct { void *pool; int64_t offset; int32_t n; } dpool_t;
typedef struct { const dpool_t *pool; } p_set_pool;
typedef struct { unsigned op; p_set_pool payload; } op_hdr;
enum { OP_END, OP_SET_TEX_POOL, OP_SET_SAMP_POOL };
static const op_hdr *nvn_op_next(const op_hdr *h) { return h + 1; }
static const void *nvn_op_payload(const op_hdr *h) { return &h->payload; }
static int sampler_refs;
static void nvn_sampler_publication_ref(const dpool_t *token, int delta) { if (token) sampler_refs += delta; }
typedef SRWLOCK PlatMutex;
#define PLAT_MUTEX_INIT SRWLOCK_INIT
static void plat_mutex_lock(PlatMutex *lock) { AcquireSRWLockExclusive(lock); }
static void plat_mutex_unlock(PlatMutex *lock) { ReleaseSRWLockExclusive(lock); }
_Noreturn static void rt_fatal(const char *reason) { fprintf(stderr, "%s\n", reason); exit(1); }
#include "nvn_texture_pool_publication.inc"

static ImageTableRegistrations original_registrations;
static uint32_t closed_pools;

int vk_texture_table_register(NvnTexturePoolIdentity pool, uint32_t cell, const tex_t *texture, const view_t *view) {
    return image_table_registration_publish(&original_registrations, pool.incarnation, cell, texture, view, 8) ==
           RC_REGISTRY_OK;
}

void vk_texture_table_retire_pool(NvnTexturePoolIdentity pool) {
    for (uint32_t cell = 0; cell < pool.count; ++cell) {
        const ImageTableRegistration *entry = image_table_registration_find(&original_registrations, pool.incarnation, cell, NULL);
        if (entry) assert(image_table_registration_remove(&original_registrations, pool.incarnation, cell,
                                                          entry->descriptor.serial) == RC_REGISTRY_OK);
    }
    closed_pools++;
}

static void record_cell(uint32_t cell, void *value) {
    *(uint32_t *)value = *(uint32_t *)value * 10 + cell;
}

int main(void) {
    ImageTableRegistrations table;
    const RcRegistryConfig limits = {4, 1, 4};
    assert(image_table_registrations_init(&table, limits));
    ImageTableRegistrationCut cold, first, between, fresh;
    const uint64_t original_pool = 5, new_pool = 6;
    const tex_t original = {.mem = (void *)(uintptr_t)0x100000, .serial = 42, .L.size = 512};
    const tex_t replacement = {.mem = original.mem, .serial = 47, .L.size = 512};
    const view_t original_view = {1, 2}, different_view = {4, 0};
    assert(image_table_registration_cut(&table, &cold) == RC_REGISTRY_OK);
    assert(image_table_registration_publish(&table, original_pool, 2, &original, &original_view, 3) == RC_REGISTRY_OK);
    assert(!image_table_registration_find(&table, original_pool, 2, &cold));
    assert(image_table_registration_cut(&table, &first) == RC_REGISTRY_OK);
    const ImageTableRegistration *start = image_table_registration_find(&table, original_pool, 2, &first);
    assert(start && start->mapping == 3 && start->view.level == 2);
    uint64_t version = start->handle.id;
    assert(image_table_registration_publish(&table, original_pool, 2, &original, &original_view, 3) == RC_REGISTRY_OK);
    assert(first.publication == table.publication);
    assert(image_table_registration_publish(&table, original_pool, 2, &replacement, &different_view, 4) == RC_REGISTRY_OK);
    assert(image_table_registration_publish(&table, original_pool, 3, &replacement, NULL, 4) == RC_REGISTRY_OK);
    assert(image_table_registration_cut(&table, &between) == RC_REGISTRY_OK);
    uint32_t changed = 0;
    assert(image_table_registration_changes(&table, original_pool, first.publication, between.publication,
                                            record_cell, &changed) && changed == 23);
    assert(image_table_registration_remove(&table, original_pool, 2, original.serial) == RC_REGISTRY_STALE);
    assert(image_table_registration_remove(&table, original_pool, 2, replacement.serial) == RC_REGISTRY_OK);
    assert(!image_table_registration_find(&table, original_pool, 2, NULL));
    assert(image_table_registration_find(&table, original_pool, 2, &between)->view.layer == 4);
    assert(image_table_registration_publish(&table, new_pool, 2, &original, NULL, 9) == RC_REGISTRY_OK);
    assert(image_table_registration_cut(&table, &fresh) == RC_REGISTRY_OK);
    assert(!image_table_registration_find(&table, original_pool, 2, &fresh));
    const ImageTableRegistration *current = image_table_registration_find(&table, new_pool, 2, &fresh);
    assert(current && current->mapping == 9 && !current->has_view && current->handle.id != version);
    assert(image_table_registration_find(&table, original_pool, 2, &first)->handle.id == version);
    assert(image_table_registration_publish(&table, new_pool, 2, &replacement, NULL, 9) == RC_REGISTRY_CAPACITY);
    assert(image_table_registration_find(&table, new_pool, 2, &fresh) == current);
    assert(!image_table_registrations_finish(&table));
    assert(image_table_registration_release(&table, &fresh) == RC_REGISTRY_OK);
    assert(image_table_registration_release(&table, &between) == RC_REGISTRY_OK);
    assert(image_table_registration_release(&table, &first) == RC_REGISTRY_OK);
    assert(image_table_registration_release(&table, &cold) == RC_REGISTRY_OK);
    assert(image_table_registration_remove(&table, original_pool, 3, replacement.serial) == RC_REGISTRY_OK);
    assert(image_table_registration_remove(&table, new_pool, 2, original.serial) == RC_REGISTRY_OK);
    assert(image_table_registrations_finish(&table));

    dpool_t guest;
    assert(image_table_registrations_init(&original_registrations, limits));
    assert(original_texture_pool_open(&guest, (dpool_t){.n = 64}));
    const dpool_t *queued = nvn_texture_pool_publication_record(&guest);
    NvnTexturePoolIdentity queued_identity = nvn_texture_pool_publication_identity(queued);
    assert(queued_identity.incarnation && queued_identity.count == 64);
    const op_hdr copied[] = {{OP_SET_TEX_POOL, {queued}}, {OP_SET_SAMP_POOL, {&guest}}, {OP_END, {NULL}}};
    nvn_descriptor_pool_publication_stream(copied, NULL, 1);
    assert(sampler_refs == 1);
    assert(original_texture_pool_register(&guest, 2, &original, &original_view));
    assert(!original_texture_pool_register(&guest, 64, &original, NULL));
    assert(image_table_registration_cut(&original_registrations, &first) == RC_REGISTRY_OK);
    original_texture_pool_close(&guest);
    assert(!closed_pools && nvn_texture_pool_publication_record(&guest) == &guest);
    assert(original_texture_pool_open(&guest, (dpool_t){.n = 8}));
    const dpool_t *current_token = nvn_texture_pool_publication_record(&guest);
    NvnTexturePoolIdentity current_identity = nvn_texture_pool_publication_identity(current_token);
    assert(current_identity.incarnation != queued_identity.incarnation && current_identity.count == 8);
    assert(original_texture_pool_register(&guest, 2, &replacement, &different_view));
    assert(image_table_registration_find(&original_registrations, queued_identity.incarnation, 2, &first)->view.layer == 1);
    assert(image_table_registration_find(&original_registrations, current_identity.incarnation, 2, NULL)->view.layer == 4);
    nvn_texture_pool_publication_ref(queued, -1);
    assert(!closed_pools);
    nvn_descriptor_pool_publication_stream(copied, NULL, -1);
    assert(closed_pools == 1 && !sampler_refs);
    assert(!image_table_registration_find(&original_registrations, queued_identity.incarnation, 2, NULL));
    assert(image_table_registration_find(&original_registrations, queued_identity.incarnation, 2, &first)->view.layer == 1);
    assert(image_table_registration_release(&original_registrations, &first) == RC_REGISTRY_OK);
    nvn_texture_pool_publication_ref(current_token, -1);
    original_texture_pool_close(&guest);
    assert(closed_pools == 2 && image_table_registrations_finish(&original_registrations));
    puts("texture table history: cold and retained views, dirty cells, refusal and same-address pool reinitialization passed");
    return 0;
}
