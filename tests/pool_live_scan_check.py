"""Exercise the production pool freshness scan with tracked regions and texture lifetime stubs."""
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
source = (root / "runtime/vk_texture.c").read_text()


def function(signature):
    start = source.index(signature)
    return source[start:source.index("\n}", start) + 2]


stats_end = source.index("} pool_live;") + len("} pool_live;")
stats_start = source.rfind("static struct {", 0, stats_end)
production = source[stats_start:stats_end] + "\n" + function("static void pool_unlist(Tex *e)")
production += "\n" + function("int vk_texture_pool_fresh_locked(void)")
harness = r'''
#include <assert.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define N 8
#define R 16
typedef struct {
    struct { int gpu_owned; } pub;
    int released, uploaded, pidx, id;
    uint32_t checked, wgen, content;
} Tex;
typedef struct { Tex *e; uint64_t addr, size; uint32_t since; int ok; } PEnt;
static Tex textures[N];
static PEnt entries[N], *pent = entries;
static int queue[N], *pq = queue, npent;
static uint32_t submit_epoch, page_version[R], region_version[R], snap_epoch[R];
static uint64_t n_pool_checks, n_pool_skips, n_pool_miss[5], n_presnap_q;
static int mode, presnap, pool_by_list, tex_locked, gen_locked, touches, clocks;
static int snap_calls, queries, changed_calls, upload_count[N], upload_order[64], n_uploads;
static int query_order[128], n_query_order, fault_reactivate, expect_fatal;
static jmp_buf fatal_jump;

static int pool_live_scan(void) { return mode; }
static int pool_presnap(void) { return presnap; }
static uint64_t kern_now_ns(void) { clocks++; return (uint64_t)clocks * 100; }
static void rt_fatal(const char *why) {
    (void)why;
    if (expect_fatal) longjmp(fatal_jump, 1);
    abort();
}
static void vk_mem_gen_lock(void) { assert(tex_locked && !gen_locked); gen_locked = 2; }
static void vk_mem_gen_lock_shared(void) { assert(tex_locked && !gen_locked); gen_locked = 1; }
static void unlock_gen(void) {
    assert(tex_locked && gen_locked);
    gen_locked = 0;
    if (fault_reactivate) textures[1].released = 0;
}
static void vk_mem_gen_unlock(void) { assert(gen_locked == 2); unlock_gen(); }
static void vk_mem_gen_unlock_shared(void) { assert(gen_locked == 1); unlock_gen(); }

static uint64_t snap_range(uint64_t addr, uint64_t size, uint32_t epoch) {
    uint64_t n = 0;
    for (uint64_t r = addr / 4096; r <= (addr + size - 1) / 4096; r++) {
        assert(r < R);
        if (snap_epoch[r] == epoch) continue;
        snap_epoch[r] = epoch;
        region_version[r] = page_version[r];
        queries++, n++;
        query_order[n_query_order++] = (int)r;
    }
    return n;
}
static uint64_t vk_mem_snap_range_locked(uint64_t addr, uint64_t size, uint32_t epoch) {
    assert(tex_locked && gen_locked == 2);
    snap_calls++;
    return snap_range(addr, size, epoch);
}
static int vk_mem_unchanged_why_locked(uint64_t addr, uint64_t size, uint32_t since, uint32_t epoch) {
    assert(tex_locked && gen_locked);
    changed_calls++;
    for (uint64_t r = addr / 4096; r <= (addr + size - 1) / 4096; r++) {
        if (snap_epoch[r] != epoch) return 1;
        if (region_version[r] > since) return 3;
    }
    return 0;
}
static void make_fresh_snap(Tex *e) {
    assert(tex_locked && !gen_locked && !e->released && !e->pub.gpu_owned);
    PEnt *p = &pent[e->pidx - 1];
    snap_range(p->addr, p->size, submit_epoch);
    uint32_t version = 0;
    for (uint64_t r = p->addr / 4096; r <= (p->addr + p->size - 1) / 4096; r++)
        if (region_version[r] > version) version = region_version[r];
    e->wgen = version, e->content = version, e->uploaded = 1;
    upload_count[e->id]++;
    upload_order[n_uploads++] = e->id;
}
static void pool_touch(void) { assert(tex_locked && !gen_locked); touches++; }
''' + production + r'''

typedef struct {
    uint32_t checked[N], wgen[N], content[N], since[N];
    int uploaded[N], listed[N], ok[N], uploads[N], order[64], n, touches;
} Outcome;

static void reset(int m, int ps) {
    memset(textures, 0, sizeof textures);
    memset(entries, 0, sizeof entries);
    memset(queue, 0, sizeof queue);
    memset(page_version, 0, sizeof page_version);
    memset(region_version, 0, sizeof region_version);
    memset(snap_epoch, 0, sizeof snap_epoch);
    memset(upload_count, 0, sizeof upload_count);
    memset(upload_order, 0, sizeof upload_order);
    memset(query_order, 0, sizeof query_order);
    memset(n_pool_miss, 0, sizeof n_pool_miss);
    memset(&pool_live, 0, sizeof pool_live);
    n_pool_checks = n_pool_skips = n_presnap_q = 0;
    mode = m, presnap = ps, submit_epoch = 1, npent = N;
    tex_locked = 1, gen_locked = touches = clocks = pool_by_list = 0;
    snap_calls = queries = changed_calls = n_uploads = n_query_order = 0;
    fault_reactivate = expect_fatal = 0;
    for (int i = 0; i < N; i++) {
        textures[i] = (Tex){.uploaded=1, .pidx=i+1, .id=i, .wgen=10, .content=10};
        entries[i] = (PEnt){&textures[i], (uint64_t)i*4096, 4096, 10, 1};
        page_version[i] = 10;
    }
    textures[1].released = 1, page_version[1] = 20;
    entries[2].addr = entries[1].addr; // A released and a live entry require the same snapshot region.
    textures[3].released = 1, textures[3].uploaded = entries[3].ok = 0;
    textures[4].released = textures[4].pub.gpu_owned = 1;
    entries[4].ok = 0; // Preserve the original defensive GPU-owned unlisting path.
    textures[5].checked = submit_epoch, textures[5].wgen = textures[5].content = page_version[5] = 30;
    textures[6].released = 1; // A clean released entry never enters the original second pass.
    textures[7].uploaded = entries[7].ok = 0, textures[7].checked = submit_epoch;
}

static Outcome outcome(void) {
    Outcome o = {0};
    o.n = n_uploads, o.touches = touches;
    memcpy(o.order, upload_order, sizeof o.order);
    memcpy(o.uploads, upload_count, sizeof o.uploads);
    for (int i = 0; i < N; i++) {
        Tex *e = &textures[i];
        o.checked[i] = e->checked, o.wgen[i] = e->wgen, o.content[i] = e->content;
        o.uploaded[i] = e->uploaded, o.listed[i] = e->pidx != 0;
        if (e->pidx) o.since[i] = pent[e->pidx - 1].since, o.ok[i] = pent[e->pidx - 1].ok;
    }
    return o;
}

static Outcome exercise(int m, int ps) {
    reset(m, ps);
    assert(vk_texture_pool_fresh_locked() == N-1);
    assert(pool_by_list && !gen_locked && !textures[4].pidx);
    assert(!upload_count[1] && !upload_count[3] && !upload_count[6]);
    assert(upload_count[2] == 1 && upload_count[7] == 1 && !upload_count[5]);
    assert(pent[textures[1].pidx-1].since == 10 && pent[textures[1].pidx-1].ok == 1);
    assert(pent[textures[3].pidx-1].since == 10 && pent[textures[3].pidx-1].ok == 0);
    if (m == 1) assert(pool_live.skipped == 3 && pool_live.skipped_snap_calls == (ps ? 2u : 0u));
    if (m == 2) assert(pool_live.verified >= 2 && !pool_live.skipped);
    if (!m) assert(!clocks && !pool_live.scans);
    // Taking back dirty or never-uploaded storage must revisit it without registering a new list entry.
    submit_epoch++;
    textures[1].released = textures[3].released = textures[6].released = 0;
    page_version[1] = 40, page_version[3] = 50, page_version[6] = 60;
    vk_texture_pool_fresh_locked();
    assert(upload_count[1] == 1 && upload_count[3] == 1 && upload_count[6] == 1);
    assert(textures[1].content == 40 && textures[3].content == 50 && textures[6].content == 60);
    assert(pent[textures[1].pidx-1].since == 40);
    // A further pass in the same epoch must neither reload live content nor lose the touch bookkeeping.
    int old_uploads = n_uploads;
    vk_texture_pool_fresh_locked();
    assert(old_uploads == n_uploads && touches == 3);
    assert(n_pool_checks == (uint64_t)n_uploads);
    return outcome();
}

int main(void) {
    for (int ps = 0; ps <= 1; ps++) {
        Outcome old = exercise(0, ps);
        int old_snap_calls = snap_calls, old_queries = queries, old_changed = changed_calls;
        int old_query_order[128], old_n_queries = n_query_order;
        memcpy(old_query_order, query_order, sizeof old_query_order);
        Outcome check = exercise(2, ps);
        assert(!memcmp(&old, &check, sizeof old));
        assert(old_snap_calls == snap_calls && old_queries == queries && old_changed == changed_calls);
        assert(old_n_queries == n_query_order && !memcmp(old_query_order, query_order, sizeof old_query_order));
        Outcome skip = exercise(1, ps);
        assert(!memcmp(&old, &skip, sizeof old));
        assert(changed_calls < old_changed);
        if (ps) assert(snap_calls < old_snap_calls && queries <= old_queries);
    }
    // A shared region still needs its OS query after its released entry's call is bypassed.
    for (int m = 0; m <= 2; m++) {
        reset(m, 1);
        npent = 2;
        textures[0].released = 1, textures[1].released = 0;
        entries[1].addr = entries[0].addr, page_version[0] = 20;
        vk_texture_pool_fresh_locked();
        assert(queries == 1 && snap_calls == (m == 1 ? 1 : 2));
        assert(!upload_count[0] && upload_count[1] == 1);
        if (m == 2) assert(pool_live.verified == 1); // The marked queue index is -1 for entry zero.
    }
    // Verify check mode actually detects a lifetime mutation between the two passes.
    reset(2, 1);
    fault_reactivate = expect_fatal = 1;
    if (!setjmp(fatal_jump)) {
        vk_texture_pool_fresh_locked();
        assert(!"check mode failed to catch release mutation");
    }
    puts("pool live scan: original/check query equivalence, live outcomes, take-back freshness, shared regions, GPU unlisting and check guard passed");
    return 0;
}
'''
out = root / "build/test/pool_live_scan"
out.mkdir(parents=True, exist_ok=True)
c = out / "check.c"
c.write_text(harness)
exe = out / "check.exe"
clang = sys.argv[1] if len(sys.argv) > 1 else "C:/msys64/ucrt64/bin/clang.exe"
subprocess.run([clang, "-std=gnu11", "-O2", "-Wall", "-Wextra", str(c), "-o", str(exe)], check=True)
subprocess.run([str(exe)], check=True)
