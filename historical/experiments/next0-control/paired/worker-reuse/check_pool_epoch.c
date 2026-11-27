#include <assert.h>
#include <stdio.h>
#define RC_REGISTRY_SINGLE_THREADED 1
#include "resource_core_registry.c"
#include "named_pool_worker_reuse_key.h"

static RcRegistryPosition cut(uint64_t ordinal) {
    return (RcRegistryPosition){3, ordinal};
}

static NamedPoolReuseKey live(RcRegistry *registry, uint64_t ordinal) {
    RcRegistryJournalWindow window = {0};
    rc_registry_journal_window_begin(registry, 0, 0, 0, &window);
    return (NamedPoolReuseKey){
        .epoch = {11, 12, 13, 14, 15, window.authority, window.content_end, window.schedule_end},
        .fence = 3, .scene = 3, .ordinal = ordinal, .projection = 2, .observation = 6,
        .pool = 7, .authored = 8, .generation = 9, .image_cursor = 10, .image_lineage = 11,
        .sampler_pool = 12, .sampler_version = 13, .sampler_policy = 14, .root = 15, .kinds = 16,
        .texture_epoch = 17,
    };
}

int main(void) {
    RcRegistry *registry = rc_registry_create((RcRegistryConfig){2048, 128, 8});
    assert(registry);
    const RcSourceRange sampled_source = {42, 640, 96};
    RcRegistrySource source = {0};
    assert(rc_registry_source_acquire(registry, 99, sampled_source, &source) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(registry, cut(2)) == RC_REGISTRY_OK);
    NamedPoolReuseKey previous = live(registry, 2);
    assert(rc_registry_declare_through(registry, cut(4)) == RC_REGISTRY_OK);
    NamedPoolReuseKey next = live(registry, 4);
    assert(named_pool_key_matches(&previous, &next));  // a known-empty declaration and seal

    // The attachment is covered by an unrelated canonical backing, outside every watched source.
    RcSourceRange attachment = {33, 256, 128};
    RcRegistryWrite shared_writer;
    assert(rc_registry_write_begin_at(registry, attachment, RC_REGISTRY_IMAGE, cut(5), &shared_writer) == RC_REGISTRY_OK);
    assert(rc_registry_image_producer_add(registry, shared_writer, cut(5)) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(registry, cut(6)) == RC_REGISTRY_OK);
    previous = next;
    next = live(registry, 6);
    assert(next.epoch.authority == previous.epoch.authority + 1);
    assert(next.epoch.content == previous.epoch.content && next.epoch.schedule == previous.epoch.schedule);
    assert(!named_pool_epoch_equal(previous.epoch, next.epoch));
    assert(named_pool_sources_equal(previous.epoch, next.epoch));

    // Reusing the mapped writer preserves its ticket while authoring every distinct output cut.
    unsigned denied = 0;
    for (uint64_t ordinal = 7; ordinal < 2007; ordinal += 2) {
        previous = next;
        assert(rc_registry_image_producer_add(registry, shared_writer, cut(ordinal)) == RC_REGISTRY_OK);
        assert(rc_registry_declare_through(registry, cut(ordinal + 1)) == RC_REGISTRY_OK);
        next = live(registry, ordinal + 1);
        assert(next.epoch.authority == previous.epoch.authority + 1);
        assert(next.epoch.content == previous.epoch.content && next.epoch.schedule == previous.epoch.schedule);
        denied += !named_pool_epoch_equal(previous.epoch, next.epoch);
    }
    assert(denied == 1000);
    RcRegistryImageProducerState producer = {0};
    assert(rc_registry_image_producer_state(registry, shared_writer, cut(1007), &producer));
    assert(producer.unresolved == 1);

    // A writer reaching the actual texture source changes the source-indexed schedule journal.
    const RcSourceRange overlapping_write = {42, 700, 60};
    RcRegistryWrite conflicting_writer;
    assert(rc_registry_write_begin_at(registry, overlapping_write, RC_REGISTRY_IMAGE, cut(2007), &conflicting_writer)
           == RC_REGISTRY_OK);
    RcRegistryJournalWindow changed = {0};
    rc_registry_journal_window_begin(registry, next.epoch.content, next.epoch.schedule, 1, &changed);
    assert(changed.schedule_count == 1 && rc_range_equal(changed.schedule[0], sampled_source));
    assert(changed.schedule_end == next.epoch.schedule + 1 && changed.content_end == next.epoch.content);
    RcSourceRange concurrent[4];
    uint32_t count;
    uint64_t current;
    assert(rc_registry_journal_window_finish(registry, &changed, concurrent, 4, &count, &current));
    assert(count == 0 && current == changed.authority);
    rc_registry_destroy(registry);
    puts("1 empty declaration kept the key, 1001 disjoint producer positions missed on authority alone, "
         "and a related write advanced the exact source schedule.");
    return 0;
}
