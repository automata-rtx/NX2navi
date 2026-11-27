#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { OP_DRAW = 1, OP_DRAW_IDX, OP_DRAW_IDX_IND, OP_DRAW_MESH, OP_DISPATCH, POOL_SETS = 8 };
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { const uint64_t *cut; } IndirectRoot;
typedef struct { uint64_t serial; } Program;
typedef struct { RcRegistryPosition indirect_spare_at; } Draw;
typedef struct { Draw *dc; const Program *prog; const uint64_t *tex_pool; } VkExec;
static struct { uint64_t incarnation; } identity;
static struct { uint64_t frames; } gfx_counters;
static struct {
    IndirectRoot root[2];
    uint64_t current, last_program, spare_allocation_frame, spare_permits, spare_used, spare_refused;
} indirect_pool;
static struct { struct { unsigned users; } lease; } sampler_sets[POOL_SETS];
static struct { int nsets, sets[POOL_SETS]; } PL = {.nsets = 4, .sets = {1, 1, 1, 1}};
static int pool_indirect_spare, allocate_calls, allocation_allowed;

static uint64_t vk_texture_table_cut_pool(const uint64_t *cut) { return cut ? *cut : 0; }
static __typeof__(identity) nvn_texture_pool_publication_identity(const uint64_t *cut) {
    identity.incarnation = vk_texture_table_cut_pool(cut);
    return identity;
}
static int rt_knob(const char *name, const char *def) {
    assert(!strcmp(name, "TEXTURE_INDIRECT_SPARE") && !strcmp(def, "1"));
    return 1;
}
static int sampler_overflow_admit(int required) {
    assert(!required);
    allocate_calls++;
    if (!allocation_allowed || PL.nsets >= POOL_SETS) return -1;
    PL.sets[PL.nsets] = 1;
    return PL.nsets++;
}

#include "production_permit.inc"
#include "production_available.inc"

int main(void) {
    uint64_t pool = 7, peer = 8;
    Program program = {3};
    Draw draw = {0};
    VkExec ex = {.dc = &draw, .prog = &program, .tex_pool = &pool};
    RcRegistryPosition at = {19, 47};
    for (int i = 0; i < 4; ++i) sampler_sets[i].lease.users = 1;
    assert(!indirect_spare_preflight(&ex, OP_DRAW, at));
    assert(!allocate_calls && sampler_sets_available(4) == 0);
    indirect_pool.current = 1;
    indirect_pool.root[0].cut = &peer;
    indirect_pool.last_program = 3;
    assert(!indirect_spare_preflight(&ex, OP_DRAW, at) && !allocate_calls);
    indirect_pool.root[0].cut = &pool;
    assert(!indirect_spare_preflight(&ex, OP_DRAW_MESH, at) && !allocate_calls);
    assert(!indirect_spare_preflight(&ex, OP_DRAW_IDX_IND, at) && !allocate_calls);
    assert(!indirect_spare_preflight(&ex, OP_DRAW, at) && allocate_calls == 1);
    assert(!indirect_spare_preflight(&ex, OP_DRAW, at) && allocate_calls == 1);
    allocation_allowed = 1;
    gfx_counters.frames++;
    assert(indirect_spare_preflight(&ex, OP_DRAW_IDX, at) && allocate_calls == 2);
    assert(pool_indirect_spare == 5 && draw.indirect_spare_at.scene == at.scene &&
           draw.indirect_spare_at.ordinal == at.ordinal);
    assert(!sampler_sets_available(4) && !sampler_sets_available(5));
    assert(sampler_sets_available(POOL_SETS) == 3);
    at.ordinal += 2;
    assert(indirect_spare_preflight(&ex, OP_DRAW, at) && allocate_calls == 2);
    sampler_sets[pool_indirect_spare - 1].lease.users = 1;
    assert(!indirect_spare_preflight(&ex, OP_DRAW, at) && indirect_pool.spare_refused == 2);
    sampler_sets[pool_indirect_spare - 1].lease.users = 0;
    assert(indirect_spare_preflight(&ex, OP_DRAW, at) && indirect_pool.spare_permits == 3);
    assert(PL.nsets == 5 && allocate_calls == 2);
    puts("PASS: actual early permit fails closed, reserves one idle direct bank, isolates generic admission, "
         "and binds capacity to the original position");
}
