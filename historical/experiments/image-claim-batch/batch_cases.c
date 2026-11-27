#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>

#define RC_REGISTRY_SINGLE_THREADED 1
static SRWLOCK registry_mutex = SRWLOCK_INIT;
static uint64_t fixture_registry_locks;
static HANDLE fixture_first_published, fixture_reader_attempt;
static _Thread_local HANDLE announce_registry_acquire;
static void fixture_lock_registry(void) {
    if (announce_registry_acquire) {
        assert(SetEvent(announce_registry_acquire));
        announce_registry_acquire = NULL;
    }
    AcquireSRWLockExclusive(&registry_mutex);
    ++fixture_registry_locks;
}
static void fixture_unlock_registry(void) { ReleaseSRWLockExclusive(&registry_mutex); }
static void fixture_after_first_producer(void) {
    if (!fixture_first_published) return;
    assert(SetEvent(fixture_first_published));
    assert(WaitForSingleObject(fixture_reader_attempt, 5000) == WAIT_OBJECT_0);
}
#include "registry_fixture.inc"

typedef SRWLOCK PlatMutex;
static unsigned fixture_image_locks;
static void plat_mutex_lock(PlatMutex *m) { AcquireSRWLockExclusive(m); ++fixture_image_locks; }
static void plat_mutex_unlock(PlatMutex *m) { ReleaseSRWLockExclusive(m); }

typedef struct SharedImageClaim {
    struct SharedImageClaim *next;
    RcInterval interval;
    uint64_t scene;
    RcRegistryWrite ticket;
    uint32_t refs;
} SharedImageClaim;
typedef struct EffectClaim {
    struct EffectClaim *next;
    RcInterval effect, descriptor;
    RcRegistryWriterKind kind;
    uint64_t pinned_image;
    void *role;
    RcRegistryWrite ticket;
    SharedImageClaim *shared;
} EffectClaim;
typedef struct {
    RcRegistryPosition position;
    EffectClaim *claims;
    void *declaring_role;
} ResourceCommandEffects;
enum { SHARED_IMAGE_BUCKET_BITS = 10, SHARED_IMAGE_BUCKETS = 1 << SHARED_IMAGE_BUCKET_BITS,
       RESOURCE_EFFECT_IMAGE_BATCH_LIMIT = 8 };
static SharedImageClaim *shared_images[SHARED_IMAGE_BUCKETS];
static uint64_t mapped_image_requests, mapped_image_unique;
static PlatMutex images_lock = SRWLOCK_INIT;
static RcRegistry *fixture_registry;
static int allocations_before_refusal = -1;
static void *fixture_calloc(size_t count, size_t size) {
    if (allocations_before_refusal == 0) return NULL;
    if (allocations_before_refusal > 0) --allocations_before_refusal;
    return calloc(count, size);
}
#include "effect_fixture.inc"

#define OK(call) assert((call) == RC_REGISTRY_OK)
static RcRegistryPosition at(uint64_t ordinal) { return (RcRegistryPosition){1, ordinal}; }

static const RcInterval a = {0x1000, 12, {3, 32, 32}};
static const RcInterval b = {0x2000, 13, {3, 40, 48}};
static const RcInterval c = {0x3000, 17, {5, 80, 16}};
static const RcInterval absent = {0x3000, 18, {5, 80, 16}};
static const RcInterval group[] = {{0x1000, 12, {3, 32, 32}},
                                  {0x2000, 13, {3, 40, 48}},
                                  {0x1000, 12, {3, 32, 32}}};

static void add(ResourceCommandEffects *command, const RcInterval *image) {
    OK(resource_effects_add_intervals(command, image, 1, image, 1, RC_REGISTRY_IMAGE));
}

static void clear(ResourceCommandEffects *command) {
    while (command->claims) {
        EffectClaim *next = command->claims->next;
        free(command->claims);
        command->claims = next;
    }
}

static DWORD WINAPI read_before_output_sealed(void *arg) {
    RcRegistry *r = arg;
    return rc_registry_read_range_at(r, a.range, at(6)) == RC_REGISTRY_BLOCKED ? 0 : 1;
}

static void check_unpublished_read(RcRegistry *r) {
    HANDLE reader = CreateThread(NULL, 0, read_before_output_sealed, r, 0, NULL);
    assert(reader && WaitForSingleObject(reader, 5000) == WAIT_OBJECT_0);
    DWORD result;
    assert(GetExitCodeThread(reader, &result) && result == 0);
    CloseHandle(reader);
}

typedef struct {
    uint64_t requests, unique, producer_count, refused, schedule, schedule_fingerprint, late, poisoned;
    uint64_t owners[4], refs[4], states[4], order[4], decisions[2];
} Observation;

static Observation scene(int batch, uint32_t records) {
    const RcRegistryConfig config = {records, 32, 4};
    RcRegistry *r = fixture_registry = rc_registry_create(config);
    assert(r);
    RcRegistryHandle watcher;
    OK(rc_registry_source(r, 173, (RcSourceRange){3, 32, 56}, &watcher));
    ResourceCommandEffects seed = {.position = at(3)}, command = {.position = at(5)};
    add(&seed, &a);
    add(&seed, &b);
    add(&seed, &c);
    for (EffectClaim *q = seed.claims; q; q = q->next)
        OK(rc_registry_image_producer_resolve(r, q->shared->ticket, at(3), NULL, 1));
    OK(rc_registry_declare_through(r, at(4)));
    check_unpublished_read(r);
    add(&command, &c);
    if (batch) {
        const RcInterval missing[] = {a, absent};
        EffectClaim *before = command.claims;
        const uint64_t old_requests = mapped_image_requests;
        assert(!resource_effects_add_existing_images(&command, missing, 2));
        assert(command.claims == before && mapped_image_requests == old_requests);
        allocations_before_refusal = 1;
        assert(!resource_effects_add_existing_images(&command, group, 3));
        assert(command.claims == before && mapped_image_requests == old_requests);
        allocations_before_refusal = -1;
    }
    const uint64_t before = fixture_registry_locks;
    const unsigned mutexes = fixture_image_locks;
    if (batch) assert(resource_effects_add_existing_images(&command, group, 3));
    else for (unsigned i = 0; i < 3; ++i) add(&command, &group[i]);
    assert(fixture_registry_locks - before == (batch ? 1u : 3u));
    assert(fixture_image_locks - mutexes == (batch ? 1u : 3u));
    check_unpublished_read(r);
    OK(rc_registry_declare_through(r, at(6)));
    Observation observed = {.requests = mapped_image_requests, .unique = mapped_image_unique,
        .producer_count = r->stats.image_positions, .refused = r->stats.image_position_refusals,
        .schedule = rc_registry_schedule_change_position(r)};
    assert(observed.schedule >= 2);
    const uint64_t first = observed.schedule > records ? observed.schedule - records : 0;
    for (uint64_t i = first; i < observed.schedule; ++i) {
        const RcRegistryScheduleChange *event = &r->schedule_changes[i % records];
        observed.schedule_fingerprint = observed.schedule_fingerprint * 65599
            + event->writer.id * 131 + event->position.ordinal;
    }
    unsigned index = 0;
    for (EffectClaim *q = command.claims; q; q = q->next, ++index) {
        assert(index < 4);
        const RcRegistryWrite ticket = q->shared->ticket;
        Writer *w = writer_of(r, ticket);
        const unsigned i = image_position_lower(w, command.position);
        observed.owners[index] = ticket.id;
        observed.refs[index] = w->image_count > i ? w->image_positions[i].refs : 0;
        observed.states[index] = rc_registry_image_producer_resolve(r, ticket, at(5), NULL, 1);
        observed.order[index] = q->effect.mapping;
    }
    assert(index == 4 && observed.order[0] == 12 && observed.order[1] == 13 &&
           observed.order[2] == 12 && observed.order[3] == 17);
    observed.decisions[0] = rc_registry_read_range_at(r, a.range, at(6));
    observed.decisions[1] = rc_registry_read_range_at(r, c.range, at(6));
    ResourceCommandEffects late = {.position = at(5)};
    if (batch) assert(resource_effects_add_existing_images(&late, group, 3));
    else for (unsigned i = 0; i < 3; ++i) add(&late, &group[i]);
    observed.late = r->stats.late_declarations;
    observed.poisoned = r->stats.fail_closed;
    assert(observed.late == 3 && observed.poisoned);
    clear(&seed);
    clear(&command);
    clear(&late);
    for (unsigned i = 0; i < SHARED_IMAGE_BUCKETS; ++i) {
        while (shared_images[i]) {
            SharedImageClaim *next = shared_images[i]->next;
            free(shared_images[i]);
            shared_images[i] = next;
        }
    }
    mapped_image_unique = mapped_image_requests = 0;
    rc_registry_destroy(r);
    return observed;
}

typedef struct {
    RcRegistry *registry;
    RcRegistryWrite between;
    uint64_t cursor;
    uint32_t seen;
} JournalReader;

static DWORD WINAPI inspect_journal(void *arg) {
    JournalReader *reader = arg;
    assert(WaitForSingleObject(fixture_first_published, 5000) == WAIT_OBJECT_0);
    announce_registry_acquire = fixture_reader_attempt;
    RcRegistryScheduleChange events[8];
    int overflow;
    reader->seen = rc_registry_schedule_changes(reader->registry, &reader->cursor, events, 8, &overflow);
    assert(!overflow && reader->seen <= 2);
    // This later writer deliberately bypasses the original submit lock in the fixture.
    OK(rc_registry_write_begin_at(reader->registry, (RcSourceRange){3, 58, 16}, RC_REGISTRY_BUFFER,
                                  at(7), &reader->between));
    assert(rc_registry_read_range_at(reader->registry, a.range, at(4)) == RC_REGISTRY_OK);
    assert(rc_registry_read_range_at(reader->registry, a.range, at(6)) == RC_REGISTRY_BLOCKED);
    return 0;
}

static uint32_t journal_interleaving(int batch) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){32, 32, 4});
    assert(r);
    RcRegistryHandle watched;
    OK(rc_registry_source(r, 901, (RcSourceRange){3, 32, 56}, &watched));
    const RcInterval *images[] = {&a, &b};
    RcRegistryWrite producers[2];
    for (unsigned i = 0; i < 2; ++i) {
        OK(rc_registry_write_begin_at(r, images[i]->range, RC_REGISTRY_IMAGE, at(3), &producers[i]));
        OK(baseline_producer_add(r, producers[i], at(3)));
        OK(rc_registry_image_producer_resolve(r, producers[i], at(3), NULL, 1));
    }
    OK(rc_registry_declare_through(r, at(4)));
    fixture_first_published = CreateEventW(NULL, FALSE, FALSE, NULL);
    fixture_reader_attempt = CreateEventW(NULL, FALSE, FALSE, NULL);
    assert(fixture_first_published && fixture_reader_attempt);
    const uint64_t initial = rc_registry_schedule_change_position(r);
    JournalReader reader = {.registry = r, .cursor = initial};
    HANDLE t = CreateThread(NULL, 0, inspect_journal, &reader, 0, NULL);
    assert(t);
    if (batch) rc_registry_image_producers_add(r, producers, 2, at(5));
    else {
        OK(baseline_producer_add(r, producers[0], at(5)));
        assert(SetEvent(fixture_first_published));
        assert(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0);
        OK(baseline_producer_add(r, producers[1], at(5)));
    }
    assert(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0);
    assert(reader.seen == (batch ? 2u : 1u));
    RcRegistryScheduleChange events[8];
    uint64_t cursor = initial;
    int overflow;
    assert(rc_registry_schedule_changes(r, &cursor, events, 8, &overflow) == 3 && !overflow);
    assert(events[0].writer.id == producers[0].id);
    assert(events[batch ? 1 : 2].writer.id == producers[1].id);
    assert(events[batch ? 2 : 1].writer.id == reader.between.id);
    CloseHandle(t);
    CloseHandle(fixture_first_published);
    CloseHandle(fixture_reader_attempt);
    fixture_first_published = fixture_reader_attempt = NULL;
    rc_registry_destroy(r);
    return reader.seen;
}

int main(void) {
    Observation base = scene(0, 32), grouped = scene(1, 32);
    assert(!memcmp(&base, &grouped, sizeof base));
    base = scene(0, 5);
    grouped = scene(1, 5);
    assert(!memcmp(&base, &grouped, sizeof base) && grouped.refused);
    assert(journal_interleaving(0) == 1);
    assert(journal_interleaving(1) == 2);
    puts("Matched per-position claim and cancellation traces, including capacity refusal.");
    puts("Three retained claims used one membership lock and one registry lock instead of three each.");
    puts("A racing cursor saw one separate event or two grouped events. A deliberately competing writer interleaved only between separate events.");
    puts("Both racing readers kept access to the earlier sealed read and refused the following unsealed read.");
}
