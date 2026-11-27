#include <assert.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { VK_POOL_TEX = 32768, VK_POOL_KINDS = 16, ENTRIES = VK_POOL_TEX * VK_POOL_KINDS, SETS = 2, LOG = 1 << 20 };
#define VK_NULL_HANDLE 0
typedef uint64_t VkImage, VkImageView;
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { uint64_t backing, offset, size; } RcSourceRange;
typedef struct { unsigned refs, identity; } VkTextureTableViewHold;
typedef struct { VkImage image; VkImageView view; VkTextureTableViewHold *hold; } TextureTableView;
typedef struct {
    uint32_t id;
    uint64_t registration;
    RcSourceRange authored, resolved;
    RcRegistryPosition refresh_by;
    TextureTableView views[VK_POOL_KINDS];
    uint32_t history_standins, history_format;
    uint8_t retry;
} TextureTableCell;
typedef struct { uint64_t serial; } Program;
typedef struct { uint64_t fence; const Program *prog; } VkExec;
typedef struct {
    const void *cut;
    TextureTableCell *cells;
    const void *base;
    uint32_t count, kinds;
    uint64_t frame, plan_ns;
    uint64_t prefix_sample_ns, resolve_sample_ns, prefix_capture_ns;
    uint32_t prefix_all, prefix_partial, prefix_miss, prefix_samples, prefix_views, native_hold_calls;
    uint8_t full, changed;
} TextureTableRefresh;
enum { VK_FALLBACK_HISTORICAL_VIEW };
typedef struct { uint32_t kind, format, cell, binding; uint64_t program; } VkFallbackSite;
typedef struct { uint64_t deadline[VK_POOL_TEX]; } Frontier;
static struct {
    uint64_t frame, frame_ns, logn, writes, rewrites, set_synced[SETS], cur_fence, set_fence[SETS];
    int cur;
    unsigned set, sets[SETS], sealed, ready, wanted_reconcile, set_rebuild[SETS];
    void *publication[SETS];
    VkImage image[ENTRIES];
    VkImageView view[ENTRIES];
} PL;
static struct {
    const void *cut;
    uint64_t sequence, physical_generation, set_generation[SETS], set_sequence[SETS], sampled_retry_frame;
    RcRegistryPosition position;
    uint32_t installed, kinds, epoch, live, backlog, retries, native_by_kind[VK_POOL_KINDS];
    uint64_t registrations[VK_POOL_TEX], dirty[VK_POOL_TEX/64], pending[VK_POOL_TEX/64];
    uint8_t retry[VK_POOL_TEX];
    RcSourceRange authored[VK_POOL_TEX], resolved[VK_POOL_TEX];
    VkTextureTableViewHold *holds[ENTRIES];
    Frontier frontier;
    uint32_t watch;
} named_table;
static uint64_t pool_ready_generation, pool_ready_authority;
static uint64_t changed[ENTRIES], now;
static uint32_t history[LOG];
static TextureTableView descriptors[SETS][ENTRIES];
static VkTextureTableViewHold owner[3] = {{0,1},{0,2},{0,3}};
static int use_delta;
static unsigned fallbacks;

static VkImageView named_table_default(uint32_t kind) { return 1000 + kind; }
static void rt_log(const char *fmt, ...) { (void)fmt; }
static void rt_fatal(const char *message) { fputs(message, stderr); abort(); }
static int rt_knob(const char *name, const char *fallback) {
    (void)fallback; return !strcmp(name, "TEXTURE_TABLE_DELTA") ? use_delta : 1;
}
static uint64_t kern_now_ns(void) { return ++now; }
static void sampler_pool_observer_rotate(int index) { (void)index; }
static void *vk_texture_publication_create_indexed(unsigned count) {
    assert(count == ENTRIES); return &PL;
}
static void vk_texture_lock(void) {}
static void vk_texture_unlock(void) {}
static void named_table_projection_changed(void) {}
static void pool_association_clear(void) {}
static void pool_compatibility_drop(int all) { assert(all); }
static void pool_hold(uint32_t id, unsigned release) { (void)id; assert(!release); }
static void vk_texture_table_view_hold_release(VkTextureTableViewHold *hold) { assert(hold && hold->refs); --hold->refs; }
static int texture_table_watch_set(uint32_t *watch, uint32_t id, RcSourceRange a, RcSourceRange b) {
    (void)watch; (void)id; (void)a; (void)b; return 1;
}
static void named_table_retry_cell(uint32_t id, uint8_t status) { named_table.retry[id] = status; }
static void vk_pool_frontier_reset(Frontier *f) { memset(f, 0, sizeof *f); }
static void vk_pool_frontier_set(Frontier *f, uint32_t id, uint64_t ordinal) { f->deadline[id] = ordinal; }
static void vk_pool_frontier_remove(Frontier *f, uint32_t id) { f->deadline[id] = 0; }
static void vk_texture_table_cut_release_locked(const void *cut) { assert(cut); }
static void pool_note_load(unsigned backlog, uint64_t frame) { (void)backlog; (void)frame; }
static RcRegistryPosition vk_exec_resource_position(void) { return (RcRegistryPosition){9,now}; }
static unsigned vk_texture_epoch(void) { return 12; }
static void named_table_base_release(const void *base) { (void)base; }
static void vk_fallback_report_note(VkFallbackSite site, uint64_t scene, uint64_t ordinal) {
    assert(site.kind == VK_FALLBACK_HISTORICAL_VIEW && scene && ordinal); ++fallbacks;
}

static void write_descriptor(unsigned set, uint32_t entry) {
    TextureTableView *selected = &descriptors[set][entry];
    VkTextureTableViewHold *hold = named_table.holds[entry];
    assert(!PL.image[entry] == !hold);
    if (hold) ++hold->refs;
    if (selected->hold) vk_texture_table_view_hold_release(selected->hold);
    *selected = (TextureTableView){PL.image[entry], PL.view[entry], hold};
    ++PL.writes;
}
static void pool_flush(void) {}
static void pool_write(uint32_t kind, uint32_t id, VkImageView view, unsigned sampler) {
    uint32_t entry = kind * VK_POOL_TEX + id;
    assert(view == PL.view[entry] && !sampler);
    write_descriptor(PL.cur, entry);
    changed[entry] = PL.logn;
    history[PL.logn++ % LOG] = entry;
}
static void pool_set_image(uint32_t kind, uint32_t id, VkImage image, VkImageView view) {
    uint32_t entry = kind * VK_POOL_TEX + id;
    int different = PL.image[entry] != image || PL.view[entry] != view;
    PL.image[entry] = image;
    PL.view[entry] = view;
    if (different) pool_write(kind, id, view, 0);
}
static void pool_catch_up(uint64_t from, uint64_t to) {
    if (PL.set_rebuild[PL.cur] || to - from > LOG) {
        ++PL.rewrites;
        for (uint32_t e = 0; e < ENTRIES; ++e) write_descriptor(PL.cur, e);
    } else for (uint64_t q = from; q < to; ++q) {
        uint32_t e = history[q % LOG];
        if (changed[e] == q) write_descriptor(PL.cur, e);
    }
    PL.set_rebuild[PL.cur] = 0;
}

#include "delta_under_test.inc"

static void select_view(TextureTableCell *cell, unsigned kind, unsigned owner_index) {
    VkTextureTableViewHold *use = &owner[owner_index];
    ++use->refs;
    cell->views[kind] = (TextureTableView){17, 24 + kind, use};
}
static TextureTableRefresh plan(unsigned count, unsigned kinds, int full) {
    TextureTableRefresh r = {.cut=&PL, .cells=calloc(count, sizeof(TextureTableCell)),
        .count=count, .kinds=kinds, .full=full, .changed=1, .frame=120};
    assert(r.cells);
    return r;
}
static void verify_descriptor(unsigned set, unsigned kind, unsigned id, VkTextureTableViewHold *hold) {
    TextureTableView view = descriptors[set][kind * VK_POOL_TEX + id];
    assert(view.hold == hold);
    assert(view.image == (hold ? 17 : 0));
    assert(view.view == (hold ? 24 + kind : named_table_default(kind)));
}
static uint64_t checksum(void) {
    uint64_t hash = 314159;
    unsigned refs[3] = {0};
    for (unsigned e = 0; e < ENTRIES; ++e) {
        if (named_table.holds[e]) ++refs[named_table.holds[e]->identity-1];
        for (unsigned slot = 0; slot < SETS; ++slot) {
            TextureTableView v = descriptors[slot][e];
            unsigned identity = v.hold ? v.hold->identity : 0;
            if (identity) ++refs[identity-1];
            hash = hash * 2246822519u + v.image * 19 + v.view * 71 + identity;
        }
    }
    for (unsigned i = 0; i < 3; ++i) assert(owner[i].refs == refs[i]);
    return hash;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    use_delta = atoi(argv[1]);
    PL.sets[1] = 1;
    PL.view[15 * VK_POOL_TEX + 7] = 999;  // A previous compatibility projection must still be reconciled.
    VkExec ex = {.fence=1};
    TextureTableRefresh r = plan(4, 3, 1);
    const uint32_t ids[] = {0, 63, 64, 32767};
    for (unsigned i = 0; i < 4; ++i) {
        r.cells[i].registration = i + 1;
        r.cells[i].id = ids[i];
        select_view(&r.cells[i], 0, 0);
        select_view(&r.cells[i], 1, 1);
    }
    named_table_install(&ex, 0, &r);
    assert(named_table.live == 4 && named_table.native_by_kind[0] == 4 && named_table.native_by_kind[1] == 4);
    verify_descriptor(0, 1, 32767, &owner[1]);
    verify_descriptor(0, 2, 64, NULL);
    verify_descriptor(0, 0, 62, NULL);
    verify_descriptor(0, 15, 7, NULL);

    r = plan(2, 1, 1);
    r.cells[0] = (TextureTableCell){.id=63, .registration=11};
    select_view(&r.cells[0], 0, 1);  // Same raw image and view, distinct retained owner.
    r.cells[1] = (TextureTableCell){.id=64, .registration=12, .history_standins=1, .history_format=1};
    select_view(&r.cells[1], 0, 0);
    uint64_t prior = PL.logn;
    ++ex.fence;
    named_table_install(&ex, 1, &r);
    uint64_t sparse = PL.logn - prior;
    assert(named_table.live == 2 && named_table.native_by_kind[0] == 2 && !named_table.native_by_kind[1] && fallbacks == 1);
    verify_descriptor(1, 0, 0, NULL);
    verify_descriptor(1, 0, 63, &owner[1]);
    verify_descriptor(1, 0, 64, &owner[0]);
    verify_descriptor(1, 1, 64, NULL);
    verify_descriptor(0, 0, 63, &owner[0]);  // The older live publication is immutable.

    for (unsigned iteration = 0; iteration < 2; ++iteration) {
        r = plan(32512, 12, 1);
        for (unsigned id = 0; id < r.count; ++id) {
            r.cells[id] = (TextureTableCell){.id=id,.registration=id+1};
            select_view(&r.cells[id], 2, 0);
            select_view(&r.cells[id], 3, 2);
        }
        ++ex.fence;
        if (iteration) prior = PL.logn;
        named_table_install(&ex, iteration, &r);
        assert(named_table.live == 32512 && named_table.native_by_kind[2] == 32512 && named_table.native_by_kind[3] == 32512);
        verify_descriptor(iteration, 0, 63, NULL);
        verify_descriptor(iteration, 2, 32511, &owner[0]);
        verify_descriptor(iteration, 2, 32512, NULL);
        verify_descriptor(iteration, 3, 0, &owner[2]);
    }
    printf("{\"delta\":%d,\"sparse_replace_writes\":%" PRIu64
           ",\"synthetic_repeat_writes\":%" PRIu64 ",\"projection\":%" PRIu64,
        use_delta, sparse, PL.logn - prior, checksum());
#if TEST_OMITTED_KINDS
    printf(",\"omitted_kind_checks\":%" PRIu64, named_table_delta_stats.default_kind_checks_skipped);
#endif
    puts("}");
    return 0;
}
