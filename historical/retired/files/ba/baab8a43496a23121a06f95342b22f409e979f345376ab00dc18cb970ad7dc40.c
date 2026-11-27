#include "fresh_deps.h"
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>

enum { shift = 21, cells = 8192, page = 256, regions = 4 };
static uint32_t node[cells], alias, span, invalid;
static uint32_t rng = 89143;

static uint32_t random_word(void) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

static uint32_t clear(FreshDeps *deps, uint32_t ignored) {
    uint32_t count = 0;
    for (uint32_t next = fresh_deps_first(deps); next;) {
        uint32_t id = next;
        next = fresh_deps_next(deps, next);
        if (id == ignored) continue;
        fresh_deps_clean(deps, id);
        ++count;
    }
    return count;
}

int main(void) {
    FreshDeps *deps = fresh_deps_create(regions, shift);
    assert(deps);
    for (unsigned i = 0; i < cells; ++i) {
        node[i] = fresh_deps_add(deps, i + 1, i * page, page);
        assert(node[i]);
    }
    alias = fresh_deps_add(deps, cells + 1, (cells - 1) * page, page);
    span = fresh_deps_add(deps, cells + 2, (cells - 1) * page + 64, page);
    invalid = fresh_deps_add(deps, cells + 3, (uint64_t)regions << shift, 1);
    assert(alias && span && invalid);
    assert(clear(deps, invalid) == cells + 2);
    assert(!fresh_deps_matches(deps, invalid, (uint64_t)regions << shift, 1));

    fresh_deps_mark_start(deps, (cells - 1) * page);
    assert(fresh_deps_dirty(deps, node[cells - 1]) && fresh_deps_dirty(deps, alias));
    assert(!fresh_deps_dirty(deps, span) && !fresh_deps_dirty(deps, node[cells - 2]));
    assert(clear(deps, invalid) == 2);

    fresh_deps_mark_range(deps, (1u << shift) - 32, 64);
    assert(fresh_deps_dirty(deps, span) && fresh_deps_dirty(deps, alias));
    assert(clear(deps, invalid) == 3);
    assert(fresh_deps_matches(deps, alias, (cells - 1) * page, page));
    assert(!fresh_deps_matches(deps, alias, (cells - 1) * page, page + 1));

    uint64_t exact = 0, broad = 0;
    for (unsigned i = 0; i < 2048; ++i) {
        const uint64_t begin = random_word() % (cells * page - 257);
        const uint64_t size = 1 + random_word() % 256;
        const uint64_t end = begin + size;
        fresh_deps_mark_range(deps, begin, size);
        for (unsigned j = 0; j < cells; ++j) {
            const int intersects = begin < (j + 1) * page && j * page < end;
            assert(fresh_deps_dirty(deps, node[j]) == intersects);
        }
        exact += clear(deps, invalid);
        broad += fresh_deps_observe_mapping(deps, 0, 0);
        assert(clear(deps, invalid) == cells + 2);
    }
    assert(exact < broad / 2048);
    fresh_deps_remove(deps, alias);
    assert(!fresh_deps_matches(deps, alias, (cells - 1) * page, page));
    alias = fresh_deps_add(deps, cells + 4, 1u << shift, 128);
    assert(fresh_deps_matches(deps, alias, 1u << shift, 128));
    assert(clear(deps, invalid) == 1);
    fresh_deps_mark_range(deps, UINT64_MAX, 1);
    assert(clear(deps, invalid) == cells + 2);
    fresh_deps_destroy(deps);
    printf("2048 matched synthetic write events: exact watcher marked %" PRIu64 " rows versus %" PRIu64
           " by 2 MiB region. Exact association, cross-region overlap, coarse evidence and loss fallback passed.\n",
           exact, broad);
    return 0;
}
