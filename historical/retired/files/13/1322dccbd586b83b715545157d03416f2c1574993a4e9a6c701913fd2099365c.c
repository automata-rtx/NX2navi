#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { VK_POOL_TEX = 128 };
typedef struct { uint64_t scene, ordinal; } Position;
typedef struct { unsigned pool, registration; } Cut;
typedef struct { uint64_t epoch; } NamedTableBase;
typedef struct { const Cut *cut; uint32_t kinds; Position position; } TextureTableRefresh;
static struct {
    const Cut *cut;
    uint32_t installed, kinds;
    uint64_t projection_epoch, dirty[2], pending[2];
    Position position;
} named_table;
static int mock_scope, *replay_route_scope;
static unsigned emitted;
static int rt_knob(const char *key, const char *fallback) {
    assert(!strcmp(key, "TEXTURE_TABLE_REUSE_CENSUS") && !strcmp(fallback, "0"));
    return 1;
}
static void rt_log(const char *format, ...) { assert(strstr(format, "replay table reuse:")); ++emitted; }
static unsigned vk_texture_table_cut_pool(const Cut *cut) { return cut ? cut->pool : 0; }
static int vk_texture_table_changes_locked(const Cut *old, const Cut *next,
        void (*visit)(uint32_t, void *), void *data) {
    assert(old->pool == next->pool);
    if (next->registration != old->registration + 1) return 0;
    visit(83, data);
    return 1;
}

#include "texture_table_reuse_census.inc"

static int marked(uint64_t *dirty, unsigned bit) { return (dirty[bit / 64] >> (bit % 64)) & 1; }

int main(void) {
    assert(!table_reuse_census_on());
    replay_route_scope = &mock_scope;
    assert(table_reuse_census_on());
    const Cut installed = {1,1}, changed = {1,2}, lost = {1,9};
    const NamedTableBase exact = {4}, stale = {3};
    named_table.cut = &installed;
    named_table.installed = 1;
    named_table.kinds = 3;
    named_table.projection_epoch = 4;
    named_table.position = (Position){2,10};
    named_table.dirty[0] = 2;
    named_table.pending[1] = 4;
    TextureTableRefresh current = {&installed,3,{2,11}};
    uint64_t *stable = table_reuse_probe(&current, &exact);
    assert(stable && marked(stable,1) && marked(stable,66) && !marked(stable,83));
    current.cut = &changed;
    uint64_t *journal = table_reuse_probe(&current, &exact);
    assert(journal && marked(journal,83));
    table_reuse_mark(4, journal);
    assert(marked(journal,4) && named_table.dirty[0] == 2 && !named_table.dirty[1]);
    current.cut = &lost;
    assert(!table_reuse_probe(&current, &exact) && table_reuse_census.journal_loss == 1);
    current.cut = &installed;
    current.position.scene = 3;
    assert(!table_reuse_probe(&current, &exact) && table_reuse_census.position == 1);
    current.position.scene = 2;
    assert(!table_reuse_probe(&current, &stale) && table_reuse_census.moved_projection == 1);
    current.kinds = 7;
    assert(!table_reuse_probe(&current, &exact) && table_reuse_census.shape == 1);
    assert(!table_reuse_probe(&current, NULL) && table_reuse_census.full_other == 1);
    assert(table_reuse_census.same_cut == 1 && table_reuse_census.journal_cut == 1);
    table_reuse_census.plans = 7;
    vk_exec_table_reuse_census_report(5);
    assert(emitted == 1 && !table_reuse_census.plans && !table_reuse_census.same_cut);
    puts("shadow census: exact cut, journal, dirty/pending overlay, loss and cut rejection passed");
    return 0;
}
