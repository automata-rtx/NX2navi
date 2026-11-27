// Uses the renderer's source selector, native proof and address dependency index with controlled owners.
#include "fresh_deps.h"
#include "nvn_hmap.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <windows.h>

enum {
    VK_POOL_TEX = 32768, VK_TEXTURE_TABLE_REGION_SHIFT = 21,
    RT_ADDRESS_LIMIT = 16 << 21, RT_GPU_VA_BASE = 16 << 21, RT_GPU_VA_SIZE = 64 << 21,
    EACH = 600, ORDINARY = 81, ROWS = 2 * EACH + ORDINARY, STEPS = 1000
};
static const uint64_t address = RT_GPU_VA_BASE + 7 * 4096;
typedef uintptr_t VkImage;
typedef struct { VkImage image; uint64_t addr; unsigned width, format, gone; } VkTexImage;
typedef struct VkTextureTableViewHold { VkImage native; int retired, refs; } VkTextureTableViewHold;
typedef struct { VkTexImage image; uintptr_t winner; } VkTextureTableNativeProof;
typedef struct { uint64_t topology; int mapped; } VkTextureTableNativeMapping;
typedef struct { unsigned mapped; } VkNativeMapping;
typedef struct { uint64_t addr; struct { uint32_t target, width, swizzle; } d; } TexKey;
typedef struct { void *mem; TexKey key; uint32_t mapping, placement; } tex_t;
typedef struct Tex Tex;
struct Tex {
    VkTexImage pub;
    TexKey key;
    Tex *next_at;
    uint64_t checked_authority, use_frame;
    unsigned checked, use_round, mapping;
    unsigned material, released, retiring, up_retry, overwritten, superseded, uploaded, from_storage;
};
typedef struct { tex_t t; unsigned used, finalized; } TexSlot;
typedef struct { tex_t descriptor; unsigned finalized, wanted; } ImageTableRegistration;
typedef struct { ImageTableRegistration *row; } VkTextureTableCut;
static nvn_hmap by_key, by_addr;
static uint32_t submit_epoch = 5, look_round = 12;
static uint64_t topology = 25;
static struct { uint64_t frames; } gfx_counters = {800};

static int nvn_gpu_only(uint64_t a) { return a >= RT_GPU_VA_BASE && a < RT_GPU_VA_BASE + RT_GPU_VA_SIZE; }
static void make_key(const tex_t *t, TexKey *out) { *out = t->key; }
static int native_texture_mapping_matches(const Tex *e, const tex_t *t) {
    return e->mapping == t->mapping && (e->key.d.swizzle == 0 || t->placement);
}
static uint64_t vk_native_effect_topology(void) { return topology; }
static int vk_native_mapping_capture(const tex_t *t, VkNativeMapping *out) {
    out->mapped = t->placement;
    return out->mapped;
}
static int same_but_swizzle(const TexKey *a, const TexKey *b) { return a->d.width == b->d.width; }
static int alias_has_gpu_content(const Tex *e) { return !e->from_storage; }
static int follow_size_ok(const Tex *e, const TexKey *key) { return e->key.d.width == key->d.width; }
static int from_storage(const Tex *e) { return e->from_storage; }
static int vk_native_image_hold_matches(VkImage held, VkImage image) { return held && held == image; }
static int vk_texture_table_view_retired_locked(VkTextureTableViewHold *hold) { return hold->retired; }
static void vk_texture_table_view_hold_retain(VkTextureTableViewHold *hold) { hold->refs++; }
static void vk_texture_table_view_hold_release_locked(VkTextureTableViewHold *hold) { assert(hold->refs > 0); hold->refs--; }
static void *rc_registry_runtime(void) { return NULL; }
static uint64_t rc_registry_authority_epoch(void *unused) { (void)unused; return 40; }
static const ImageTableRegistration *texture_table_registration_at_locked(const VkTextureTableCut *cut, uint32_t id,
                                                                          void *unused) {
    (void)unused;
    return cut && id < ROWS ? &cut->row[id] : NULL;
}

#include "production_selector.inc"
#include "production_proofs.inc"
#include "production_watcher.inc"

static uint32_t clean(FreshDeps *deps) {
    uint32_t count = 0;
    for (uint32_t node; (node = fresh_deps_first(deps)); count++) fresh_deps_clean(deps, node);
    return count;
}

static uint64_t tick(void) {
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}

static void address_change(TextureTableWatch *watch, unsigned notifications) {
    watch->native->observation++;
    for (unsigned i = 0; i < notifications; ++i) {
        fresh_deps_mark_start(watch->ranges, address);
        texture_native_watch_address(watch, address);
    }
}

int main(void) {
    nvn_hm_init(&by_key, sizeof(TexKey));
    nvn_hm_init(&by_addr, sizeof address);
    Tex a = {.pub = {10, address, 320, 37}, .key = {address, {2, 320, 0}}, .mapping = 5, .uploaded = 1};
    Tex b = {.pub = {11, address, 640, 37}, .key = {address, {2, 640, 0}}, .mapping = 5, .uploaded = 1};
    Tex rival = {.pub = {12, address, 320, 37}, .key = {address, {2, 320, 1}}, .mapping = 5, .uploaded = 1};
    a.next_at = &b;
    nvn_hm_put(&by_key, &a.key, &a);
    nvn_hm_put(&by_key, &b.key, &b);
    nvn_hm_put(&by_addr, &address, &a);
    VkTextureTableViewHold holds[2] = {{10, 0, 1}, {11, 0, 1}};
    TextureTableWatch *watch = calloc(1, sizeof *watch);
    watch->ranges = fresh_deps_create(TABLE_REGION_COUNT, TABLE_REGION_SHIFT);
    watch->native = calloc(1, sizeof *watch->native);
    FreshDeps *control = fresh_deps_create(TABLE_REGION_COUNT, TABLE_REGION_SHIFT);
    ImageTableRegistration *row = calloc(ROWS, sizeof *row);
    assert(watch->ranges && watch->native && control && row);
    assert(fresh_deps_enable_starts(watch->ranges));
    VkTextureTableCut cut = {row};
    watch->native->cut = &cut;
    for (unsigned i = 0; i < ROWS; ++i) {
        uint32_t id = fresh_deps_add(watch->ranges, i + 1, address, 1 << 16);
        assert(id && fresh_deps_add(control, i + 1, address, 1 << 16));
        watch->nodes[i][0] = id;
        if (i >= 2 * EACH) continue;
        Tex *entry = i < EACH ? &a : &b;
        row[i].descriptor = (tex_t){(void *)(uintptr_t)address, entry->key, 5, 1};
        texture_native_watch_set(watch, &cut, i, address, entry->pub.image, (uintptr_t)entry, &holds[i >= EACH]);
    }
    assert(holds[0].refs == 2 && holds[1].refs == 2);
    assert(clean(watch->ranges) == ROWS && clean(control) == ROWS);
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    uint64_t clock = tick(), control_rows = 0, grouped_rows = 0;
    for (unsigned i = 0; i < STEPS; ++i) {
        fresh_deps_mark_start(control, address);
        fresh_deps_mark_start(control, address);
        control_rows += clean(control);
    }
    const double control_ms = 1000.0 * (tick() - clock) / frequency.QuadPart;
    clock = tick();
    for (unsigned i = 0; i < STEPS; ++i) {
        // Release and take-back alone still choose the same native image when no compatible live alias exists.
        a.released = i & 1;
        address_change(watch, 2);
        grouped_rows += clean(watch->ranges);
    }
    const double grouped_ms = 1000.0 * (tick() - clock) / frequency.QuadPart;
    assert(control_rows == ROWS * STEPS && grouped_rows == ORDINARY * STEPS);
    assert(native_watch_stats.checked == 2 * STEPS && native_watch_stats.retained == 2 * EACH * STEPS);
    assert(b.checked == submit_epoch && b.use_round == look_round && b.use_frame == gfx_counters.frames);

    // A genuine competing resident changes exactly one cohort's selected source. Retained raw image
    // identity alone cannot prove it current. The other cohort is still usable at the same address.
    row[0].descriptor.placement = 0;
    texture_native_watch_set(watch, &cut, 0, address, a.pub.image, (uintptr_t)&a, &holds[0]);
    assert(watch->native->member[0].cohort != watch->native->member[1].cohort);
    a.released = 1;
    rival.next_at = &a;
    nvn_hm_put(&by_addr, &address, &rival);
    address_change(watch, 1);
    assert(clean(watch->ranges) == EACH - 1 + ORDINARY);
    assert(native_watch_stats.rejected == EACH - 1);
    texture_native_watch_unlink(watch, 0);
    assert(holds[0].refs == 2 && !watch->native->member[0].cohort);
    assert(watch->native->member[1].cohort->head != 1);
    // Native retirement forces the other cohort to be resolved, and release restores ordinary watching.
    holds[1].retired = 1;
    address_change(watch, 1);
    assert(clean(watch->ranges) == ROWS);
    for (unsigned i = 1; i < 2 * EACH; ++i) texture_native_watch_unlink(watch, i);
    assert(holds[0].refs == 1 && holds[1].refs == 1);

    holds[1].retired = 0;
    texture_native_watch_set(watch, &cut, EACH, address, b.pub.image, (uintptr_t)&b, &holds[1]);
    fresh_deps_mark_range(watch->ranges, address + 64, 16);
    assert(clean(watch->ranges) == ROWS); // Group membership never masks real byte or mapping notifications.
    fresh_deps_mark_all(watch->ranges);
    assert(clean(watch->ranges) == ROWS); // Lost source history fails closed.
    b.pub.format++;
    address_change(watch, 1);
    assert(clean(watch->ranges) == ROWS);
    texture_native_watch_set(watch, &cut, EACH, address, b.pub.image, (uintptr_t)&b, &holds[1]);
    topology++;
    address_change(watch, 1);
    assert(clean(watch->ranges) == ROWS);
    texture_native_watch_reset(watch);
    assert(holds[1].refs == 1);
    fresh_deps_destroy(watch->ranges);
    fresh_deps_destroy(control);
    free(watch);
    free(row);
    free(by_key.keys); free(by_key.vals); free(by_addr.keys); free(by_addr.vals);
    printf("PASS actual selector/cohort control: %llu vs %llu rows queued; two proofs per observation; "
           "watch work %.3f vs %.3f ms; alias replacement, release, retirement, mapping classes, bytes and lost history\n",
        (unsigned long long)control_rows, (unsigned long long)grouped_rows, control_ms, grouped_ms);
}
