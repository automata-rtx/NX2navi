#define BASELINE_ONLY 1
#define main check_selection_main
#include "../../texture-reuse/tests/check_selection.c"
#undef main

enum { AGEN_N = 65536, GS_N = 8192, DIRTY_N = 65536 };
#define DIRTY_BUCKET UINT32_C(0x80000000)
static uint32_t agen[AGEN_N], agen_top[AGEN_N], bump_count[AGEN_N], bepoch[AGEN_N], dirty[DIRTY_N];
static uint64_t bsig[AGEN_N], n_bumps, ndirty, info, *sinfo = &info;
static uint32_t tex_gen = 1, slots_gen = 1;
static struct { uint64_t sig; uint32_t b, epoch, gen, valid; } gs[GS_N];
static int32_t bucket_head[AGEN_N], bucket_ghead[AGEN_N];
static int32_t slot_next[] = {-1};
static struct { struct { int32_t head; } pub; int32_t gnext; } grp[1];
static uint64_t source_notifications, source_address, release_calls, sweeps, authored_finalizations, registry_finalizations;
static uint64_t authored_serial;
static int legacy_finalized, legacy_changes, locked;

static void tex_gen_bump(uint64_t addr);
static void texture_table_source_changed_locked(uint64_t address) {
    source_notifications++;
    source_address = address;
}
static void lock(void) { assert(!locked); locked = 1; }
static void unlock(void) { assert(locked); locked = 0; }
static void texture_table_finalize_object_locked(uint64_t serial) {
    assert(locked);
    authored_finalizations++;
    authored_serial = serial;
}
static void *rc_registry_runtime(void) { return &locked; }
static void rc_registry_finalize_object(const void *registry, uint64_t serial, RcSourceRange range) {
    assert(locked && registry == &locked && serial == authored_serial && range.backing == 1 && range.size);
    registry_finalizations++;
}
static int finalize_slot(int id, const TexKey *key, uint64_t serial) {
    assert(locked && id == 0 && key->addr && serial == authored_serial);
    if (!legacy_changes || legacy_finalized) return 0;
    return legacy_finalized = 1;
}
static void mark_released(Tex *e) {
    assert(locked && !e->released);
    e->released = 1;
    release_calls++;
    tex_gen_bump(e->key.addr);
}
static void sweep_released(void) { assert(locked); sweeps++; }

#include "candidate_producers.h"

static unsigned gpu_checks;
static void check_first_gpu_write(void) {
    Fixture fixture;
    for (int finalized = 0; finalized <= 1; ++finalized)
    for (int exact = 0; exact <= 1; ++exact)
    for (int released = 0; released <= 1; ++released)
    for (uint8_t variant = 1; variant <= 5; ++variant) {
        reset(&fixture, 0, finalized);
        Tex *written = add(&fixture, 0, 42, exact, exact ? 0 : variant);
        written->released = released;
        add(&fixture, 1, 43, 0, variant);
        Result before = compare_resolvers(&fixture);
        uint64_t previous = source_notifications;
        gpu_ownership_transition(written);
        assert(written->pub.gpu_owned && source_notifications == previous);
        Result after = compare_resolvers(&fixture);
        assert(after.entry == before.entry && after.has_view == before.has_view &&
               !memcmp(&after.view, &before.view, sizeof after.view) && after.create == before.create);
        gpu_checks++;
    }

    reset(&fixture, 1, 0);
    Tex *cpu_address_alias = add(&fixture, 0, 42, 0, 2);
    assert(!compare_resolvers(&fixture).entry);
    uint64_t previous = source_notifications;
    gpu_ownership_transition(cpu_address_alias);
    assert(source_notifications == previous + 1 && source_address == cpu_address);
    assert(compare_resolvers(&fixture).entry == cpu_address_alias);
    gpu_ownership_transition(cpu_address_alias);
    assert(source_notifications == previous + 1);

    reset(&fixture, 0, 0);
    Tex *storage = add(&fixture, 0, 43, 1, 0);
    storage->sfill = 1;
    gpu_ownership_transition(storage);
    assert(source_notifications == previous + 2 && source_address == gpu_address);
    Tex *owned_material = add(&fixture, 1, 44, 0, 2);
    owned_material->material = &material;
    gpu_ownership_transition(owned_material);
    assert(source_notifications == previous + 3 && source_address == gpu_address);
}

static void check_finalize(void) {
    Fixture fixture;
    reset(&fixture, 1, 0);
    const tex_t *descriptor = &fixture.cut.registration.descriptor;
    uint32_t bucket = agen_idx(cpu_address);
    bucket_head[bucket] = 0;
    bucket_ghead[bucket] = -1;
    legacy_changes = 1;
    uint64_t previous = source_notifications;

    vk_texture_release(descriptor);
    assert(authored_finalizations == 1 && registry_finalizations == 1 && legacy_finalized);
    assert(!release_calls && !sweeps && !locked && source_notifications == previous);
    assert(tex_gen == 2 && slots_gen == 2 && agen[bucket] == 1 && bump_count[bucket] == 1);
    assert(bepoch[bucket] == 1 && n_bumps == 1 && ndirty == 1 && dirty[0] == (DIRTY_BUCKET | bucket));
    assert(gs[gs_at(bucket)].valid && gs[gs_at(bucket)].gen == 1);

    Tex *entry = add(&fixture, 0, 43, 1, 0);
    legacy_finalized = 0;
    vk_texture_release(descriptor);
    assert(entry->released && release_calls == 1 && sweeps == 1 && !locked);
    assert(authored_finalizations == 2 && registry_finalizations == 2 && legacy_finalized);
    assert(source_notifications == previous + 1 && source_address == cpu_address);
    assert(tex_gen == 3 && slots_gen == 3 && agen[bucket] == 2 && ndirty == 2);
}

int main(void) {
    check_first_gpu_write();
    check_finalize();
    printf("Source producers passed %u GPU-only resolver comparisons and CPU, storage, material, and finalize controls.\n", gpu_checks);
    return 0;
}
