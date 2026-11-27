"""Exercise the selected compatibility projection and stale-set pressure gates."""

from argparse import ArgumentParser
import json
from pathlib import Path
import subprocess


HERE = Path(__file__).resolve().parent
WORKTREE = HERE.parents[1]

SETUP = r"""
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
"""

CHECK = r"""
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
"""


def extract(source, signature):
    start = source.index(signature)
    return source[start:source.index('\n}', start) + 2]


def main():
    cli = ArgumentParser(description=__doc__)
    cli.add_argument('lane', type=Path)
    args = cli.parse_args()
    draw = (args.lane / 'lane/runtime/vk_exec_draw.c').read_text()
    parent = WORKTREE / 'build/resource-core-hybrid-d32-descriptor-owner/input-manifest.json'
    compiler = Path(json.loads(parent.read_bytes())['compile']['vk_exec_draw.c'][0])
    out = HERE / 'focused-native/pressure'
    out.mkdir(parents=True, exist_ok=True)
    source = out / 'reclaim-check.c'
    exe = out / 'reclaim-check.exe'
    selected = draw[draw.index('static VkTextureTableViewHold **pool_compatibility_views;'):
                    draw.index('static void named_table_forget(void);')]
    source.write_text(SETUP + selected + '\n' +
                      extract(draw, 'void vk_exec_texture_publications_request_reclaim(') + '\n' +
                      extract(draw, 'void vk_exec_texture_publications_reclaim(') + '\n' + CHECK)
    subprocess.run([str(compiler), '-std=c11', '-Wall', '-Wextra', '-Werror', str(source), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    main()
