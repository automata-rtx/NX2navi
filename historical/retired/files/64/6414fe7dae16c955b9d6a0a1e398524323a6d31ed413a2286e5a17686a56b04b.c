
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum { VK_POOL_TEX = 8, VK_POOL_KINDS = 2 };
typedef struct { int refs, retired; } VkTextureTableViewHold;
typedef struct { int alive; VkTextureTableViewHold *held; } TextureImagePublication;
static struct {
    int nsets, wanted_reconcile, set_rebuild[3];
    uint64_t set_fence[3];
    TextureImagePublication *publication[3];
    unsigned *ps;
} PL;
static struct { struct { unsigned users; } lease; } sampler_sets[3];
static unsigned pool_mt, texture_depth, releases;
static uint64_t completed, pool_reclaim_sets, pool_ready_generation, pool_ready_authority;
static uint32_t pool_reclaim_requested;
static struct { uint64_t scene; } pool_order;
static struct { uint64_t generation; } pool_frontier_state;
static unsigned pool_memo[4], pool_member[4];
static void plat_mutex_lock(unsigned *p) { assert(!(*p)++); }
static void plat_mutex_unlock(unsigned *p) { assert((*p)-- == 1); }
static uint64_t vk_sync_fence_done(void) { return completed; }
static void vk_texture_lock(void) { assert(pool_mt); texture_depth++; }
static void vk_texture_unlock(void) { assert(texture_depth--); }
static int vk_texture_table_view_retired_locked(VkTextureTableViewHold *h) { assert(texture_depth); return h->retired; }
static void vk_texture_table_view_hold_release(VkTextureTableViewHold *h) { assert(h->refs > 0); h->refs--; }
static void named_table_collect_retired(void) {}
static void named_marks_harvest(int index) { assert(pool_mt && !sampler_sets[index].lease.users); }
static void pool_association_clear(void) { assert(texture_depth); }
static int vk_texture_publication_has_retired(TextureImagePublication *p) { assert(p->alive); return p->held->retired; }
static void vk_texture_publication_release(TextureImagePublication *p) {
    assert(pool_mt && p->alive);
    p->alive = 0;
    vk_texture_table_view_hold_release(p->held);
    releases++;
}
#define RWT_REGION_CALL(scope,call) call
static VkTextureTableViewHold **pool_compatibility_views;
static uint32_t pool_compatibility_live;

static int pool_compatibility_drop(int all) {
    if (!pool_compatibility_views) return 0;
    int changed = 0;
    vk_texture_lock();
    for (uint32_t i = 0; i < VK_POOL_TEX * VK_POOL_KINDS; i++) {
        VkTextureTableViewHold *held = pool_compatibility_views[i];
        if (!held || (!all && !vk_texture_table_view_retired_locked(held))) continue;
        pool_compatibility_views[i] = NULL;
        vk_texture_table_view_hold_release(held);
        pool_compatibility_live--;
        changed = 1;
    }
    vk_texture_unlock();
    if (all) {
        free(pool_compatibility_views);
        pool_compatibility_views = NULL;
    }
    return changed;
}


void vk_exec_texture_publications_request_reclaim(void) {
    __atomic_store_n(&pool_reclaim_requested, 1, __ATOMIC_RELEASE);
}
void vk_exec_texture_publications_reclaim(uint64_t incoming_fence) {
    if (!__atomic_exchange_n(&pool_reclaim_requested, 0, __ATOMIC_ACQ_REL)) return;
    named_table_collect_retired();
    uint64_t completed = vk_sync_fence_done();
    int again = 0;
    plat_mutex_lock(&pool_mt);
    int changed = pool_compatibility_drop(0);
    for (int i = 0; i < PL.nsets; i++) {
        if (!PL.publication[i] || !vk_texture_publication_has_retired(PL.publication[i])) continue;
        if (__atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE) ||
            (PL.set_fence[i] <= completed && PL.set_fence[i] >= incoming_fence)) { again = 1; continue; }
        named_marks_harvest(i);
        TextureImagePublication *old = PL.publication[i];
        PL.publication[i] = NULL;
        PL.set_rebuild[i] = 1;
        changed = 1; pool_reclaim_sets++;
        vk_texture_publication_release(old);
    }
    if (changed) {
        // PL.ready must stay set: initial setup writes every ring set, including ones still in flight.
        // Raw desired views are never republished until a budgeted source reconciliation replaced them.
        PL.wanted_reconcile = 1;
        RWT_REGION_CALL(RWT_REGION_TEXTURE_LOCK,vk_texture_lock());
        pool_association_clear();
        vk_texture_unlock();
        memset(pool_memo, 0, sizeof pool_memo);
        memset(PL.ps, 0, sizeof *PL.ps * VK_POOL_TEX);
        memset(pool_member, 0, sizeof pool_member);
        pool_frontier_state.generation = 0;
        __atomic_store_n(&pool_ready_generation, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&pool_ready_authority, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&pool_order.scene, 0, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&pool_mt);
    if (again) vk_exec_texture_publications_request_reclaim();
}

int main(void) {
    VkTextureTableViewHold picked = {3,1}, valid = {2,0};
    TextureImagePublication old = {1,&picked}, open = {1,&picked}, keep = {1,&valid};
    unsigned cells[VK_POOL_TEX] = {0};
    pool_compatibility_views = calloc(VK_POOL_TEX * VK_POOL_KINDS, sizeof *pool_compatibility_views);
    assert(pool_compatibility_views);
    pool_compatibility_views[2] = &picked;
    pool_compatibility_views[5] = &valid;
    pool_compatibility_live = 2;
    PL.nsets = 3;
    PL.ps = cells;
    PL.set_fence[0] = PL.set_fence[2] = completed = 4;
    PL.set_fence[1] = 6;
    PL.publication[0] = &old;
    PL.publication[1] = &open;
    PL.publication[2] = &keep;
    sampler_sets[1].lease.users = 1;
    vk_exec_texture_publications_request_reclaim();
    vk_exec_texture_publications_reclaim(7);
    assert(pool_compatibility_live == 1 && !pool_compatibility_views[2] && pool_compatibility_views[5] == &valid);
    assert(!old.alive && open.alive && keep.alive && picked.refs == 1 && valid.refs == 2);
    assert(PL.wanted_reconcile && PL.set_rebuild[0] && !PL.set_rebuild[1] && pool_reclaim_requested);
    sampler_sets[1].lease.users = 0;
    vk_exec_texture_publications_reclaim(7);
    assert(!open.alive && picked.refs == 0 && keep.alive && valid.refs == 2 && releases == 2);
    assert(pool_reclaim_sets == 2 && PL.set_rebuild[1] && !pool_reclaim_requested);
    plat_mutex_lock(&pool_mt);
    assert(pool_compatibility_drop(1) && !pool_compatibility_live && !pool_compatibility_views && valid.refs == 1);
    plat_mutex_unlock(&pool_mt);
    puts("2 stale sets reclaimed, 1 held set retained until its lease released, 1 live set kept, 1 desired payload retired");
}
