#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include "nvn_pool_index.h"

enum { POOL_IMPORT, POOL_PHYS, POOL_VIRT };
typedef struct { unsigned kind, smap; uint64_t import_lo, import_hi, buf; } PoolRec;
typedef struct { const PoolRec *pool; uint64_t buffer, offset; } VkMemSpan;
typedef struct { uint64_t gen, lo, hi; const PoolRec *pool; } ResolveHit;
static pidx pool_index;
static uint64_t pool_gen = 1;
static ResolveHit hits[512];
static ResolveHit *rhit_slot(uint64_t addr) { return &hits[(addr >> 12 ^ addr >> 21) & 511]; }

static void install(PoolRec *pool, uint64_t lo, uint64_t hi, uint64_t buffer, unsigned kind) {
    *pool = (PoolRec){kind, 0, lo, hi, buffer};
    assert(pidx_insert(&pool_index, &(pidx_ent){.lo = lo, .hi = hi, .buf = pool, .key = pool}));
    ++pool_gen;
}

static void select_cache(uint64_t addr, uint64_t size) {
    const pidx_ent *entry = pidx_find(&pool_index, addr, size);
    if (!entry) return;
    const int i = (int)(entry - pool_index.e);
    PoolRec *r = entry->buf;
    if ((r->kind == POOL_IMPORT || r->kind == POOL_PHYS) &&
        (!i || pool_index.maxhi[i - 1] <= entry->lo) &&
        (i + 1 == pool_index.n || pool_index.e[i + 1].lo >= entry->hi))
        *rhit_slot(addr) = (ResolveHit){pool_gen, entry->lo, entry->hi, r->kind == POOL_IMPORT ? r : NULL};
}
