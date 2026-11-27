void rt_log(const char *format, ...) { (void)format; }

enum Mutation { NONE, ONE, THREE, CANONICAL, POISON, OVERFLOW };
static enum Mutation race;
static RcSourceRange node_range(unsigned i) {
    return (RcSourceRange){1, 0x4000 + 32ull * i, 24};
}
static DWORD WINAPI mutate_word(void *arg) {
    enum Mutation mode = *(enum Mutation *)arg;
    if (mode == POISON) { rc_registry_fail_closed(registry); return 0; }
    unsigned n = mode == OVERFLOW ? RC_WATCH_INLINE_RANGES + 1 : mode == THREE ? 3 : 1;
    for (unsigned i = 0; i < n; ++i) {
        RcSourceRange range = node_range(i + 1);
        if (mode == CANONICAL) range.backing = 2;
        if (mode == THREE && i == 2) {
            RcRegistryWrite t = {0};
            assert(rc_registry_write_begin_at(registry, range, RC_REGISTRY_BUFFER,
                    (RcRegistryPosition){1, 1}, &t) == RC_REGISTRY_OK);
        } else assert(rc_registry_cpu_changed(registry, range) == RC_REGISTRY_OK);
    }
    return 0;
}
static void begin_with_mutation(RcRegistry *r, uint64_t content, uint64_t schedule, int track,
                                RcRegistryJournalWindow *window) {
    rc_registry_journal_window_begin(r, content, schedule, track, window);
    if (race != NONE) {
        HANDLE thread = CreateThread(NULL, 0, mutate_word, &race, 0, NULL);
        assert(thread && WaitForSingleObject(thread, INFINITE) == WAIT_OBJECT_0);
        CloseHandle(thread);
        race = NONE;
    }
}
#include "journal_impl.h"

static void scenario(unsigned pending, enum Mutation mode, int exact, int lost, unsigned expected) {
    registry = rc_registry_create((RcRegistryConfig){32, 32, 4});
    TextureTableWatch watch = {.ranges=fresh_deps_create_start_indexed(2048, TABLE_REGION_SHIFT), .exact=exact};
    uint32_t nodes[48];
    assert(watch.ranges && registry);
    for (unsigned i = 0; i < 48; ++i) {
        RcSourceRange range = node_range(i);
        nodes[i] = fresh_deps_add(watch.ranges, i + 1, range.offset, range.size);
        fresh_deps_clean(watch.ranges, nodes[i]);
        if (i < 16) {
            RcRegistrySource source = {0};
            assert(rc_registry_source_acquire(registry, 100+i, range, &source) == RC_REGISTRY_OK);
        }
    }
    watch.content = rc_registry_change_position(registry);
    watch.schedule = rc_registry_schedule_change_position(registry);
    for (unsigned i = 0; i < pending; ++i)
        assert(rc_registry_cpu_changed(registry, node_range(i % 16)) == RC_REGISTRY_OK);
    const uint64_t end = rc_registry_change_position(registry);
    race = mode;
    loss_mutations = lost;
    texture_table_watch_changes(&watch, 1, 0);
    assert(!registry->read_cohorts && watch.content == end);
    const unsigned dirty = fresh_deps_dirty_count(watch.ranges);
    if (dirty != expected) fprintf(stderr, "pending=%u mode=%d exact=%d lost=%d: %u vs %u\n",
                                    pending, mode, exact, lost, dirty, expected);
    assert(dirty == expected);
    if (expected && expected < 48) assert(fresh_deps_dirty(watch.ranges, nodes[0]));
    if (mode == THREE && expected == 4) {
        for (unsigned i = 1; i <= 3; ++i) assert(fresh_deps_dirty(watch.ranges, nodes[i]));
        assert(rc_registry_cpu_changed(registry, node_range(10)) == RC_REGISTRY_OK);
        texture_table_watch_changes(&watch, 1, 0);
        assert(fresh_deps_dirty(watch.ranges, nodes[10]));
    }
    fresh_deps_destroy(watch.ranges);
    rc_registry_destroy(registry);
}
int main(void) {
    scenario(0,NONE,1,0,0);
    scenario(1,NONE,1,0,1);
    scenario(8,NONE,1,0,8);
    scenario(15,NONE,1,0,15);
    scenario(1,ONE,1,0,2);
    scenario(1,THREE,1,0,4);
    scenario(0,ONE,1,0,48);
    scenario(1,CANONICAL,1,0,48);
    scenario(1,POISON,1,0,48);
    scenario(1,OVERFLOW,1,0,48);
    scenario(1,ONE,0,0,48);
    scenario(1,ONE,1,1,48);
    scenario(40,NONE,1,0,48);
    puts("13 registry/watch scenarios passed, including concurrent hard and positioned writes.");
}
