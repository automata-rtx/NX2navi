#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>

static int fail_calloc;
static int fail_realloc;

static void *check_calloc(size_t count, size_t size) {
    if (fail_calloc) { fail_calloc = 0; return NULL; }
    return calloc(count, size);
}

static void *check_realloc(void *ptr, size_t size) {
    if (fail_realloc) { fail_realloc = 0; return NULL; }
    return realloc(ptr, size);
}

#define calloc check_calloc
#define realloc check_realloc
#include "../source/runtime/fresh_deps.c"
#undef realloc
#undef calloc

FreshDeps *linear_fresh_deps_create(uint32_t regions, unsigned shift);
void linear_fresh_deps_destroy(FreshDeps *d);
uint32_t linear_fresh_deps_add(FreshDeps *d, uintptr_t owner, uint64_t addr, uint64_t size);
void linear_fresh_deps_remove(FreshDeps *d, uint32_t node);
uint32_t linear_fresh_deps_dirty_count(const FreshDeps *d);
void linear_fresh_deps_mark_all(FreshDeps *d);
void linear_fresh_deps_mark_start(FreshDeps *d, uint64_t address);
void linear_fresh_deps_mark_start_if(FreshDeps *d, uint64_t address,
                                     int (*affected)(uintptr_t owner, void *), void *context);
void linear_fresh_deps_mark_range(FreshDeps *d, uint64_t address, uint64_t size);
int linear_fresh_deps_matches(const FreshDeps *d, uint32_t node, uint64_t address, uint64_t size);
void linear_fresh_deps_clean(FreshDeps *d, uint32_t node);
int linear_fresh_deps_dirty(const FreshDeps *d, uint32_t node);
uintptr_t linear_fresh_deps_owner(const FreshDeps *d, uint32_t node);
uint32_t linear_fresh_deps_first(const FreshDeps *d);
uint32_t linear_fresh_deps_next(const FreshDeps *d, uint32_t node);
const uint32_t *linear_fresh_deps_regions(FreshDeps *d, uint32_t *count);
const uint32_t *linear_fresh_deps_poll_regions(FreshDeps *d, uint32_t *count);
void linear_fresh_deps_sleep_region(FreshDeps *d, uint32_t region);
uint32_t linear_fresh_deps_observe(FreshDeps *d, uint32_t region, uint32_t version, int tracked);
uint32_t linear_fresh_deps_observe_mapping(FreshDeps *d, uint32_t region, uint64_t version);

enum { REGION_SHIFT = 21, REGIONS = 4, SLOTS = 257 };
static const uint64_t region_size = UINT64_C(1) << REGION_SHIFT;

typedef struct {
    uintptr_t trace[SLOTS];
    uint32_t count;
    unsigned reject;
} Selection;

static int affected(uintptr_t owner, void *opaque) {
    Selection *selection = opaque;
    assert(selection->count < SLOTS);
    selection->trace[selection->count++] = owner;
    return owner % 3 != selection->reject;
}

static void compare_start(FreshDeps *indexed, FreshDeps *linear, uint64_t addr, unsigned reject) {
    Selection indexed_selection = {.reject = reject}, linear_selection = {.reject = reject};
    fresh_deps_mark_start_if(indexed, addr, affected, &indexed_selection);
    linear_fresh_deps_mark_start_if(linear, addr, affected, &linear_selection);
    assert(indexed_selection.count == linear_selection.count);
    assert(!memcmp(indexed_selection.trace, linear_selection.trace,
                   indexed_selection.count * sizeof *indexed_selection.trace));
}

static void compare_queues(const FreshDeps *indexed, const FreshDeps *linear) {
    assert(fresh_deps_dirty_count(indexed) == linear_fresh_deps_dirty_count(linear));
    uint32_t candidate = fresh_deps_first(indexed);
    uint32_t original = linear_fresh_deps_first(linear);
    while (candidate && original) {
        assert(candidate == original);
        assert(fresh_deps_owner(indexed, candidate) == linear_fresh_deps_owner(linear, original));
        candidate = fresh_deps_next(indexed, candidate);
        original = linear_fresh_deps_next(linear, original);
    }
    assert(!candidate && !original);
}

static uint32_t random_state = 7;

static uint32_t draw(void) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
}

static void randomized(int enable_index, int initial_allocation_fails) {
    FreshDeps *indexed = enable_index ? fresh_deps_create_start_indexed(REGIONS, REGION_SHIFT) :
                                       fresh_deps_create(REGIONS, REGION_SHIFT);
    FreshDeps *linear = linear_fresh_deps_create(REGIONS, REGION_SHIFT);
    assert(indexed && linear);
    uint32_t nodes[SLOTS] = {0};
    fail_calloc = initial_allocation_fails;
    for (unsigned step = 0; step < 18000; ++step) {
        unsigned slot = draw() % SLOTS;
        uint64_t address = draw() % (REGIONS + 1) * region_size + (draw() % 23) * 64;
        uint64_t size = (draw() % 3) * (draw() % 2 ? 67 : region_size);
        uint32_t region = draw() % (REGIONS + 1), version = step / 5;
        unsigned action = step < 300 ? 0 : draw() % 11;
        switch (action) {
        case 0: {
            fresh_deps_remove(indexed, nodes[slot]);
            linear_fresh_deps_remove(linear, nodes[slot]);
            uintptr_t owner = step + 1;
            uint32_t node = fresh_deps_add(indexed, owner, address, size);
            assert(node && node == linear_fresh_deps_add(linear, owner, address, size));
            assert(fresh_deps_matches(indexed, node, address, size) ==
                   linear_fresh_deps_matches(linear, node, address, size));
            nodes[slot] = node;
            break;
        }
        case 1:
            fresh_deps_remove(indexed, nodes[slot]);
            linear_fresh_deps_remove(linear, nodes[slot]);
            nodes[slot] = 0;
            break;
        case 2:
            compare_start(indexed, linear, address, draw() % 3);
            break;
        case 3:
            fresh_deps_mark_start(indexed, address);
            linear_fresh_deps_mark_start(linear, address);
            break;
        case 4:
            fresh_deps_mark_range(indexed, address, size);
            linear_fresh_deps_mark_range(linear, address, size);
            break;
        case 5:
            fresh_deps_clean(indexed, nodes[slot]);
            linear_fresh_deps_clean(linear, nodes[slot]);
            break;
        case 6:
            for (unsigned i = 0; i < SLOTS; ++i) {
                fresh_deps_clean(indexed, nodes[i]);
                linear_fresh_deps_clean(linear, nodes[i]);
            }
            break;
        case 7:
            assert(fresh_deps_observe_mapping(indexed, region, version) ==
                   linear_fresh_deps_observe_mapping(linear, region, version));
            break;
        case 8:
            assert(fresh_deps_observe(indexed, region, version, step % 2) ==
                   linear_fresh_deps_observe(linear, region, version, step % 2));
            break;
        case 9:
            fresh_deps_sleep_region(indexed, region);
            linear_fresh_deps_sleep_region(linear, region);
            break;
        case 10:
            fresh_deps_mark_all(indexed);
            linear_fresh_deps_mark_all(linear);
            break;
        }
        compare_queues(indexed, linear);
        for (unsigned i = 0; i < SLOTS; ++i)
            assert(fresh_deps_dirty(indexed, nodes[i]) == linear_fresh_deps_dirty(linear, nodes[i]));
        uint32_t ac, bc;
        const uint32_t *a = fresh_deps_regions(indexed, &ac), *b = linear_fresh_deps_regions(linear, &bc);
        assert(ac == bc && (!ac || !memcmp(a, b, ac * sizeof *a)));
        a = fresh_deps_poll_regions(indexed, &ac), b = linear_fresh_deps_poll_regions(linear, &bc);
        assert(ac == bc && (!ac || !memcmp(a, b, ac * sizeof *a)));
    }
    assert(!fail_calloc);
    assert((indexed->start_head != NULL) == (enable_index && !initial_allocation_fails));
    if (!enable_index) assert(!indexed->start_attempted && !indexed->cstart);
    fresh_deps_destroy(indexed);
    linear_fresh_deps_destroy(linear);
}

static void growth_and_partial_failure(void) {
    FreshDeps *indexed = fresh_deps_create_start_indexed(REGIONS, REGION_SHIFT);
    FreshDeps *linear = linear_fresh_deps_create(REGIONS, REGION_SHIFT);
    assert(indexed && linear);
    for (unsigned i = 1; i <= 29; ++i) {
        assert(i == fresh_deps_add(indexed, i, 64, 4));
        assert(i == linear_fresh_deps_add(linear, i, 64, 4));
        fresh_deps_clean(indexed, i);
        linear_fresh_deps_clean(linear, i);
    }
    uint64_t address = region_size - 1;
    fail_realloc = 1;
    assert(!fresh_deps_add(indexed, UINTPTR_MAX, address, region_size * 2));
    assert(!fail_realloc && !fresh_deps_dirty_count(indexed));
    compare_start(indexed, linear, address, 0);
    fail_calloc = 1;
    for (unsigned i = 30; i <= 64; ++i) {
        assert(i == fresh_deps_add(indexed, i, 64, 4));
        assert(i == linear_fresh_deps_add(linear, i, 64, 4));
        fresh_deps_clean(indexed, i);
        linear_fresh_deps_clean(linear, i);
        if (i == 32) assert(!fail_calloc && indexed->cstart == 32);
    }
    assert(indexed->cstart == 128);
    compare_start(indexed, linear, 64, 1);
    compare_queues(indexed, linear);
    fresh_deps_destroy(indexed);
    linear_fresh_deps_destroy(linear);
}

static void exact_cost(void) {
    enum { NODES = 16384, QUERIES = 32768 };
    FreshDeps *indexed = fresh_deps_create_start_indexed(REGIONS, REGION_SHIFT);
    FreshDeps *linear = linear_fresh_deps_create(REGIONS, REGION_SHIFT);
    assert(indexed && linear);
    for (unsigned i = 0; i < NODES; ++i) {
        assert(i + 1 == fresh_deps_add(indexed, i, i * 64, 16));
        assert(i + 1 == linear_fresh_deps_add(linear, i, i * 64, 16));
        fresh_deps_clean(indexed, i + 1);
        linear_fresh_deps_clean(linear, i + 1);
    }
    uint64_t bucket_visits = 0;
    unsigned longest_chain = 0;
    for (unsigned i = 0; i < QUERIES; ++i) {
        uint64_t addr = (i % NODES) * 64 + (i >= NODES);
        unsigned length = 0;
        for (uint32_t id = indexed->start_head[start_bucket(indexed, addr)]; id;
             id = indexed->node[id].start_next) ++length;
        bucket_visits += length;
        if (length > longest_chain) longest_chain = length;
    }
    assert(longest_chain > 1 && bucket_visits < QUERIES * 4);
    LARGE_INTEGER frequency, start, indexed_end, linear_end;
    assert(QueryPerformanceFrequency(&frequency) && QueryPerformanceCounter(&start));
    for (unsigned i = 0; i < QUERIES; ++i)
        fresh_deps_mark_start(indexed, (i % NODES) * 64 + (i >= NODES));
    assert(QueryPerformanceCounter(&indexed_end));
    for (unsigned i = 0; i < QUERIES; ++i)
        linear_fresh_deps_mark_start(linear, (i % NODES) * 64 + (i >= NODES));
    assert(QueryPerformanceCounter(&linear_end));
    compare_queues(indexed, linear);
    assert(fresh_deps_dirty_count(indexed) == NODES);
    printf("%u exact events, %u same-region dependencies: %llu indexed visits vs %llu linear visits, "
           "max bucket %u, %u bucket bytes, %.3f ms vs %.3f ms\n",
           QUERIES, NODES, (unsigned long long)bucket_visits, (unsigned long long)NODES * QUERIES,
           longest_chain, indexed->cstart * (unsigned)sizeof *indexed->start_head,
           1000.0 * (indexed_end.QuadPart - start.QuadPart) / frequency.QuadPart,
           1000.0 * (linear_end.QuadPart - indexed_end.QuadPart) / frequency.QuadPart);
    fresh_deps_destroy(indexed);
    linear_fresh_deps_destroy(linear);
}

int main(void) {
    randomized(0, 0);
    randomized(1, 0);
    randomized(1, 1);
    growth_and_partial_failure();
    exact_cost();
    puts("Address-index comparison passed");
    return 0;
}
