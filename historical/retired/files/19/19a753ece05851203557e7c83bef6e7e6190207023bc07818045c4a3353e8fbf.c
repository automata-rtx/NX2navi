#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define RT_ADDRESS_LIMIT (UINT64_C(1) << 40)
typedef struct { uint64_t lo, hi, h0; int64_t delta; int stale; } LzSeg;
static LzSeg segments[1], *lzs = segments;
static int lz_n = 1, lz_on = 1, busy, locked, tries, ends;
static int mem_lazy_provider_transition_try(void) {
    assert(!locked);
    tries++;
    if (busy) return 0;
    locked = 1;
    return 1;
}
static void mem_lazy_provider_transition_end(void) { assert(locked); locked = 0; ends++; }
#include "lazy_extract.h"

static void check_lazy(void) {
    segments[0] = (LzSeg){.lo = 0x4000, .hi = 0x4100, .h0 = 8, .delta = -0x3000, .stale = 1};
    assert(mem_lazy_range_unborrowed(0x4100, 4, 8, 0x1100));
    assert(!mem_lazy_range_unborrowed(0x40fc, 4, 9, 0x5000));
    assert(!mem_lazy_range_unborrowed(0x5000, 4, 8, 0x1010));
    assert(mem_lazy_range_unborrowed(0x5000, 4, 9, 0x1010));
    assert(!locked && tries == 4 && ends == 4 && lz_n == 1 && segments[0].stale);
    busy = 1;
    assert(!mem_lazy_range_unborrowed(0x5000, 4, 9, 0x1010));
    assert(!locked && tries == 5 && ends == 4 && lz_n == 1 && segments[0].stale);
    lz_on = 0;
    assert(mem_lazy_range_unborrowed(0x5000, 4, 9, 0x1010));
    assert(tries == 5 && ends == 4);
}
#define RC_REGISTRY_SINGLE_THREADED 1
#define rc_registry_runtime fixture_unused_registry_runtime
#include "../../../runtime/resource_core_registry.c"
#undef rc_registry_runtime
typedef uint64_t VkCommandBuffer;
typedef struct { RcRegistryBufferSpan native; RcRegistryPosition read; } SelectedMirrorWord;
typedef struct VkMemNativeRmwWord {
    struct VkMemNativeRmwWord *next;
    SelectedMirrorWord source;
    RcRegistryPosition output;
    RcRegistryWrite tickets[2];
    VkCommandBuffer body, bound;
    void *workspace;
    uint32_t references;
    int physical_recorded;
} VkMemNativeRmwWord;
enum { RMW_WORD_LIMIT = 16 };
static struct { VkMemNativeRmwWord *scene; void *workspace; unsigned word_count; } RW;
static RcRegistry *registry;
static RcRegistry *rc_registry_runtime(void) { return registry; }
static unsigned destructions, jobs;
static struct { void (*done)(void *); void (*cancel)(void *, int); void *arg; } callbacks[2];
static void vk_completion_add_owned(uint64_t scene, void (*done)(void *), void (*cancel)(void *, int), void *arg) {
    assert(scene == 7 && jobs < 2);
    callbacks[jobs].done = done;
    callbacks[jobs].cancel = cancel;
    callbacks[jobs++].arg = arg;
}
static void native_rmw_word_destroy(VkMemNativeRmwWord *word) { assert(!word->references); destructions++; }
static void native_rmw_word_completed(void *arg) { (void)arg; abort(); }
#define rt_fatal(...) abort()
#include "cancel_extract.h"

static void check_cancel(int fate) {
    registry = rc_registry_create((RcRegistryConfig){16, 16, 4});
    assert(registry);
    destructions = jobs = 0;
    const RcInterval interval = {0x5000, 13, {14, 0x300, 4}};
    const RcSourceRange guest = {RC_GUEST_COMPATIBILITY_BACKING, interval.address, 4};
    VkMemNativeRmwWord word = {.source = {{interval, {1967, 1, 0x20}}, {7, 2}}, .output = {7, 3},
                               .references = 1, .workspace = &jobs};
    VkMemNativeRmwWord *owned = &word;
    assert(rc_registry_write_begin_at(registry, interval.range, RC_REGISTRY_BUFFER, word.output, &word.tickets[0]) == RC_REGISTRY_OK);
    assert(rc_registry_write_begin_at(registry, guest, RC_REGISTRY_BUFFER, word.output, &word.tickets[1]) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(registry, (RcRegistryPosition){7, 4}) == RC_REGISTRY_OK);
    if (fate == 0) {
        vk_mem_native_rmw_word_cancel(&owned);
        assert(!owned && !jobs && !rc_registry_stats(registry).writers);
    } else {
        native_rmw_word_record_physical(owned);
        native_rmw_word_record_physical(owned);
        assert(vk_mem_native_rmw_word_bind(owned, 4) && vk_mem_native_rmw_word_bind(owned, 4));
        assert(!vk_mem_native_rmw_word_bind(owned, 5) && jobs == 1 && word.references == 2);
        if (fate == 1) {
            vk_mem_native_rmw_word_cancel(&owned);
            assert(!owned && !destructions && word.references == 1 && !rc_registry_stats(registry).writers);
            callbacks[0].cancel(callbacks[0].arg, 0);
        } else {
            vk_mem_native_rmw_word_issued(&owned, 4);
            assert(!owned && jobs == 2 && !destructions && word.references == 2 && RW.scene == &word);
            callbacks[0].done(callbacks[0].arg);
            assert(!destructions && word.references == 1 && rc_registry_stats(registry).writers == 2);
            assert(rc_registry_handoff_through(registry, word.output) == RC_REGISTRY_OK);
            callbacks[1].cancel(callbacks[1].arg, 1);
            assert(rc_registry_stats(registry).writer_foreign == 2);
            RW.scene = NULL;
            RW.workspace = NULL;
            RW.word_count = 0;
        }
    }
    assert(destructions == 1);
    rc_registry_destroy(registry);
}

int main(void) {
    check_lazy();
    for (int i = 0; i < 3; ++i) check_cancel(i);
    puts("actual lazy eligibility and native marker cancellation PASS (6 lazy checks and 3 retirement outcomes)");
}
