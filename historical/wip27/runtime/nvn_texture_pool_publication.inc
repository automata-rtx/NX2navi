#include "nvn_texture_pool_publication.h"

typedef struct NvnOriginalTexturePool {
    struct NvnOriginalTexturePool *next;
    const dpool_t *original;
    NvnTexturePoolIdentity identity;
    uint32_t refs;
    uint32_t authored_current;
} NvnOriginalTexturePool;

static PlatMutex original_texture_pools_lock = PLAT_MUTEX_INIT;
static NvnOriginalTexturePool *original_texture_pools;
static uint64_t original_texture_pool_next;

static NvnOriginalTexturePool **original_texture_pool_slot(const dpool_t *key) {
    NvnOriginalTexturePool **slot = &original_texture_pools;
    while (*slot && (*slot)->original != key) slot = &(*slot)->next;
    return slot;
}

int nvn_texture_pool_publication_token(const dpool_t *token) {
    return ((uintptr_t)token & 1u) != 0;
}

static NvnOriginalTexturePool *original_texture_pool_owner(const dpool_t *token) {
    return nvn_texture_pool_publication_token(token) ?
        (NvnOriginalTexturePool *)((uintptr_t)token & ~(uintptr_t)1) : NULL;
}

static void original_texture_pool_release(NvnOriginalTexturePool *owner) {
    if (!owner || __atomic_sub_fetch(&owner->refs, 1, __ATOMIC_ACQ_REL)) return;
    vk_texture_table_retire_pool(owner->identity);
    free(owner);
}

static int original_texture_pool_open(dpool_t *key, dpool_t descriptor) {
    if (!key || nvn_texture_pool_publication_token(key) || descriptor.n < 0) return 0;
    NvnOriginalTexturePool *fresh = calloc(1, sizeof *fresh);
    if (!fresh) return 0;
    fresh->original = key;
    fresh->identity.count = (uint32_t)descriptor.n;
    fresh->refs = 1;
    fresh->authored_current = 1;
    plat_mutex_lock(&original_texture_pools_lock);
    NvnOriginalTexturePool **slot = original_texture_pool_slot(key), *old = *slot;
    if (original_texture_pool_next == (UINT64_MAX >> 21)) rt_fatal("nvn: texture pool identities exhausted");
    fresh->identity.incarnation = ++original_texture_pool_next;
    fresh->next = old ? old->next : NULL;
    *slot = fresh;
    *key = descriptor;
    plat_mutex_unlock(&original_texture_pools_lock);
    original_texture_pool_release(old);
    return 1;
}

static void original_texture_pool_close(const dpool_t *key) {
    plat_mutex_lock(&original_texture_pools_lock);
    NvnOriginalTexturePool **slot = original_texture_pool_slot(key), *old = *slot;
    if (old) *slot = old->next;
    plat_mutex_unlock(&original_texture_pools_lock);
    original_texture_pool_release(old);
}

static int original_texture_pool_register(const dpool_t *key, int cell, const tex_t *texture, const view_t *view) {
    plat_mutex_lock(&original_texture_pools_lock);
    NvnOriginalTexturePool *owner = *original_texture_pool_slot(key);
    int registered = 0;
    if (owner && cell >= 0 && (uint32_t)cell < owner->identity.count && owner->authored_current) {
        registered = vk_texture_table_register(owner->identity, (uint32_t)cell, texture, view);
        // If compatibility accepts a registration the authored ledger could not publish, no later
        // consumer may silently use the incomplete table. Existing sealed sets keep their own uses.
        if (!registered) __atomic_store_n(&owner->authored_current, 0, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&original_texture_pools_lock);
    return registered;
}

const dpool_t *nvn_texture_pool_publication_record(const dpool_t *key) {
    if (!key || nvn_texture_pool_publication_token(key)) return NULL;
    plat_mutex_lock(&original_texture_pools_lock);
    NvnOriginalTexturePool *owner = *original_texture_pool_slot(key);
    if (owner) __atomic_add_fetch(&owner->refs, 1, __ATOMIC_RELAXED);
    plat_mutex_unlock(&original_texture_pools_lock);
    return owner ? (const dpool_t *)((uintptr_t)owner | 1u) : key;
}

void nvn_texture_pool_publication_ref(const dpool_t *token, int delta) {
    NvnOriginalTexturePool *owner = original_texture_pool_owner(token);
    if (!owner) return;
    if (delta > 0) __atomic_add_fetch(&owner->refs, 1, __ATOMIC_RELAXED);
    else original_texture_pool_release(owner);
}

NvnTexturePoolIdentity nvn_texture_pool_publication_identity(const dpool_t *token) {
    const NvnOriginalTexturePool *owner = original_texture_pool_owner(token);
    return owner && __atomic_load_n(&owner->authored_current, __ATOMIC_ACQUIRE) ?
           owner->identity : (NvnTexturePoolIdentity){0};
}

void nvn_descriptor_pool_publication_stream(const op_hdr *first, const uint8_t *end, int delta) {
    for (const op_hdr *op = first; (!end || (const uint8_t *)op < end) && op->op != OP_END; op = nvn_op_next(op)) {
        if (op->op == OP_SET_TEX_POOL)
            nvn_texture_pool_publication_ref(((const p_set_pool *)nvn_op_payload(op))->pool, delta);
        else if (op->op == OP_SET_SAMP_POOL)
            nvn_sampler_publication_ref(((const p_set_pool *)nvn_op_payload(op))->pool, delta);
    }
}
