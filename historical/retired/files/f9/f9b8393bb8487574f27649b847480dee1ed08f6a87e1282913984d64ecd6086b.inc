// A guest address names only its current incarnation. Recorded commands retain the selected host token.
#include "nvn_sampler_publication.h"

typedef struct SamplerOriginalPool {
    struct SamplerOriginalPool *next;
    const dpool_t *original;
    uint64_t incarnation, revision;
    uint32_t count, populated, refs;
    NvnSamplerAuthored *published;
    NvnSamplerCell cells[];
} SamplerOriginalPool;

static PlatMutex sampler_original_lock = PLAT_MUTEX_INIT;
static SamplerOriginalPool *sampler_original_pools;
static uint64_t sampler_original_next;

static SamplerOriginalPool **sampler_original_slot(const dpool_t *key) {
    SamplerOriginalPool **slot = &sampler_original_pools;
    while (*slot && (*slot)->original != key) slot = &(*slot)->next;
    return slot;
}

int nvn_sampler_publication_token(const dpool_t *token) {
    return ((uintptr_t)token & 1u) != 0;
}

static SamplerOriginalPool *sampler_original_owner(const dpool_t *token) {
    return nvn_sampler_publication_token(token) ?
        (SamplerOriginalPool *)((uintptr_t)token & ~(uintptr_t)1) : NULL;
}

void nvn_sampler_authored_release(NvnSamplerAuthored *snapshot) {
    if (snapshot && !__atomic_sub_fetch(&snapshot->refs, 1, __ATOMIC_ACQ_REL)) free(snapshot);
}

static void sampler_original_release(SamplerOriginalPool *owner) {
    if (!owner || __atomic_sub_fetch(&owner->refs, 1, __ATOMIC_ACQ_REL)) return;
    nvn_sampler_authored_release(owner->published);
    free(owner);
}

int nvn_sampler_publication_open(dpool_t *key, dpool_t pool) {
    if (!key || ((uintptr_t)key & 1u) || pool.n < 0) return 0;
    uint32_t count = (uint32_t)pool.n;
    // The shader layout only exposes the first 4096 sampler cells. Wider pools keep their existing compatibility.
    if (count > NVN_SAMPLER_POOL_CELLS) {
        nvn_sampler_publication_close(key);
        *key = pool;
        return 1;
    }
    SamplerOriginalPool *fresh = calloc(1, sizeof *fresh + count * sizeof fresh->cells[0]);
    if (!fresh) return 0;
    fresh->original = key;
    fresh->revision = 1;
    fresh->refs = 1;
    fresh->count = count;
    plat_mutex_lock(&sampler_original_lock);
    SamplerOriginalPool **slot = sampler_original_slot(key);
    SamplerOriginalPool *old = *slot;
    if (!(fresh->incarnation = ++sampler_original_next)) rt_fatal("nvn: sampler pool incarnation exhausted");
    fresh->next = old ? old->next : NULL;
    *slot = fresh;
    *key = pool;
    plat_mutex_unlock(&sampler_original_lock);
    sampler_original_release(old);
    return 1;
}

void nvn_sampler_publication_close(const dpool_t *key) {
    plat_mutex_lock(&sampler_original_lock);
    SamplerOriginalPool **slot = sampler_original_slot(key);
    SamplerOriginalPool *old = *slot;
    if (old) *slot = old->next;
    plat_mutex_unlock(&sampler_original_lock);
    sampler_original_release(old);
}

void nvn_sampler_publication_register(const dpool_t *key, int cell, const samp_par *state) {
    plat_mutex_lock(&sampler_original_lock);
    SamplerOriginalPool *owner = *sampler_original_slot(key);
    if (owner && cell >= 0 && (uint32_t)cell < owner->count) {
        NvnSamplerCell *entry = &owner->cells[cell];
        if (!entry->present || memcmp(&entry->state, state, sizeof *state)) {
            if (!entry->present) owner->populated++;
            entry->state = *state;
            entry->present = 1;
            if (!++owner->revision) rt_fatal("nvn: sampler pool version exhausted");
        }
    }
    plat_mutex_unlock(&sampler_original_lock);
}

const dpool_t *nvn_sampler_publication_record(const dpool_t *key) {
    if (!key || ((uintptr_t)key & 1u)) return NULL;
    plat_mutex_lock(&sampler_original_lock);
    SamplerOriginalPool *owner = *sampler_original_slot(key);
    if (owner) __atomic_add_fetch(&owner->refs, 1, __ATOMIC_RELAXED);
    plat_mutex_unlock(&sampler_original_lock);
    return owner ? (const dpool_t *)((uintptr_t)owner | 1u) : key;
}

const dpool_t *nvn_sampler_publication_original(const dpool_t *token) {
    SamplerOriginalPool *owner = sampler_original_owner(token);
    return owner ? owner->original : token;
}

void nvn_sampler_publication_ref(const dpool_t *token, int delta) {
    SamplerOriginalPool *owner = sampler_original_owner(token);
    if (!owner) return;
    if (delta > 0) __atomic_add_fetch(&owner->refs, 1, __ATOMIC_RELAXED);
    else sampler_original_release(owner);
}

void nvn_sampler_publication_stream(const op_hdr *first, const uint8_t *end, int delta) {
    for (const op_hdr *h = first; (!end || (const uint8_t *)h < end) && h->op != OP_END; h = nvn_op_next(h))
        if (h->op == OP_SET_SAMP_POOL)
            nvn_sampler_publication_ref(((const p_set_pool *)nvn_op_payload(h))->pool, delta);
}

NvnSamplerAuthored *nvn_sampler_publication_capture(const dpool_t *token) {
    SamplerOriginalPool *owner = sampler_original_owner(token);
    if (!owner) return NULL;
    plat_mutex_lock(&sampler_original_lock);
    NvnSamplerAuthored *cur = owner->published;
    if (!cur || cur->revision != owner->revision) {
        size_t bytes = owner->count * sizeof owner->cells[0];
        NvnSamplerAuthored *fresh = malloc(sizeof *fresh + bytes);
        if (!fresh) rt_fatal("nvn: out of memory for authored sampler publication");
        *fresh = (NvnSamplerAuthored){owner->incarnation, owner->revision, owner->original,
                                    owner->count, owner->populated, 1};
        memcpy(fresh->cells, owner->cells, bytes);
        owner->published = fresh;
        nvn_sampler_authored_release(cur);
        cur = fresh;
    }
    __atomic_add_fetch(&cur->refs, 1, __ATOMIC_RELAXED);
    plat_mutex_unlock(&sampler_original_lock);
    return cur;
}

