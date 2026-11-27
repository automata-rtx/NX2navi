#include <assert.h>
#include <stdint.h>
#include <stdio.h>

enum { VK_POOL_TEX = 64, VK_POOL_KINDS = 2, VK_NULL_HANDLE = 0 };
enum { CAD_DIRTY_ADDRESS = 1, CAD_DIRTY_FALLBACK, VK_TEXTURE_SAMPLE_READY };
typedef uint32_t VkImage;
typedef struct { uint64_t offset, size; } RcSourceRange;
typedef struct { uint64_t serial; uint8_t kind; } VkTableSelection;
typedef struct { VkImage image; unsigned view, hold; } TextureTableView;
typedef struct {
    uint32_t id, registration;
    RcSourceRange authored, resolved;
    TextureTableView views[VK_POOL_KINDS];
    VkTableSelection selection;
    uint8_t retry;
} TextureTableCell;
typedef struct { uint32_t kinds; int prefix_delta, full; } TextureTableRefresh;
typedef struct { uint32_t first, next[8], owner[8]; } FreshDeps;

static struct {
    uint64_t dirty[1], registrations[VK_POOL_TEX];
    RcSourceRange authored[VK_POOL_TEX], resolved[VK_POOL_TEX];
    VkTableSelection selection[VK_POOL_TEX];
    unsigned holds[VK_POOL_TEX * VK_POOL_KINDS];
    uint8_t retry[VK_POOL_TEX];
} named_table;
static struct { unsigned image[VK_POOL_TEX * VK_POOL_KINDS], view[VK_POOL_TEX * VK_POOL_KINDS]; } PL;
static int rc_range_equal(RcSourceRange a, RcSourceRange b) { return a.offset == b.offset && a.size == b.size; }
static uint32_t fresh_deps_first(const FreshDeps *d) { return d->first; }
static uint32_t fresh_deps_next(const FreshDeps *d, uint32_t n) { return d->next[n]; }
static uintptr_t fresh_deps_owner(const FreshDeps *d, uint32_t n) { return d->owner[n]; }
#define rt_log(...) ((void)printf(__VA_ARGS__), (void)puts(""))
#include "../source/runtime/texture_table_cause.inc"

int main(void) {
    NamedTableCauseStats stats = {0};
    NamedTableCauseProbe probe = {.stats = &stats, .comparable = 1};
    named_table_cause = &probe;
    FreshDeps deps = {.first = 1, .owner = {0, 2, 3, 4, 5, 2}};
    named_table_cause_watch(&deps, 0);
    named_table_cause_mark(2, TABLE_CAUSE_FRONTIER);
    named_table.dirty[0] |= 1u << 2;
    named_table_cause_address(2, TABLE_CAUSE_ADDRESS_NO_SELECTION);
    named_table_cause_address(3, TABLE_CAUSE_ADDRESS_NO_NATIVE_VIEW);
    deps.next[1] = 2;
    deps.next[2] = 3;
    named_table_cause_watch(&deps, CAD_DIRTY_ADDRESS);
    deps.next[3] = 4;
    deps.next[4] = 5;
    named_table_cause_watch(&deps, CAD_DIRTY_FALLBACK);

    assert(stats.address_refused == 2);
    assert(stats.address_already_dirty == 1);
    assert((probe.cause[1] & 15) == TABLE_CAUSE_PREEXISTING + 1);
    assert((probe.cause[2] & 15) == TABLE_CAUSE_FRONTIER + 1);
    assert((probe.cause[3] & 15) == TABLE_CAUSE_ADDRESS_NO_NATIVE_VIEW + 1);
    assert((probe.cause[4] & 15) == TABLE_CAUSE_WATCH_FALLBACK + 1);

    TextureTableRefresh r = {.kinds = 3};
    TextureTableCell cell = {.id = 3, .views = {{.image = 8, .view = 9, .hold = 10}}};
    PL.image[3] = 8;
    PL.view[3] = 9;
    named_table.holds[3] = 10;
    named_table_cause_resolved(&r, &cell, VK_TEXTURE_SAMPLE_READY, 0, 1, 25);
    cell.views[0].hold = 20;
    named_table_cause_resolved(&r, &cell, VK_TEXTURE_SAMPLE_READY, 0, 0, 0);
    const NamedTableCauseCount *native = &stats.count[TABLE_CAUSE_ADDRESS_NO_NATIVE_VIEW];
    assert(native->cells == 2 && native->same_native == 1 && native->changed == 1);
    assert(native->lookups == 2 && native->timed == 1 && native->lookup_ns == 25);

    cell = (TextureTableCell){.id = 4, .retry = 1};
    named_table_cause_resolved(&r, &cell, VK_TEXTURE_SAMPLE_READY, 1, 0, 0);
    named_table_cause_resolved(&r, &cell, 0, 0, 0, 0);
    const NamedTableCauseCount *fallback = &stats.count[TABLE_CAUSE_WATCH_FALLBACK];
    assert(fallback->same_default == 1 && fallback->metadata_changed == 1);
    assert(fallback->retry == 1 && fallback->unfinished == 1);
    probe.resumed = 1;
    probe.comparable = 0;
    named_table_cause_resolved(&r, &cell, VK_TEXTURE_SAMPLE_READY, 0, 0, 0);
    assert(stats.count[TABLE_CAUSE_PREPARE_RETRY].incomparable == 1);

    NamedTableCauseStats total = {0};
    named_table_cause_merge(&total, &stats);
    assert(total.count[TABLE_CAUSE_ADDRESS_NO_NATIVE_VIEW].lookup_ns == 25);
    assert(total.address_already_dirty == 1);
    named_table_cause_report("fixture", &total);
    return 0;
}
