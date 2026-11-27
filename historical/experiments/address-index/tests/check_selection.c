// The extracted resolver and reuse decision run without Vulkan or guest bytes.
// This fixture supplies only the state of address lookup, backing, allocation and custody.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum {
    NVN_TEXTURE_SWIZZLE_R = 1, NVN_TEXTURE_SWIZZLE_G, NVN_TEXTURE_SWIZZLE_B, NVN_TEXTURE_SWIZZLE_A,
    NVN_TEXTURE_TARGET_2D = 1, NVN_TEXTURE_TARGET_BUFFER = 3,
    NVN_MEMORY_POOL_FLAGS_CPU_CACHED = 1, NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED = 2,
    NVN_MEMORY_POOL_FLAGS_VIRTUAL = 16, NVN_MEMORY_POOL_FLAGS_COMPRESSIBLE = 32,
    NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS = 64, NVN_MEMORY_POOL_FLAGS_GPU_CACHED = 128,
    VIRTUAL_FLAGS = 16 | 32 | 64 | 128,
    NVN_TEXTURE_FLAGS_DISPLAY = 1, NVN_TEXTURE_FLAGS_COMPRESSIBLE = 8,
    NVN_TEXTURE_FLAGS_ADAPTIVE_ZCULL = 128, NVN_TEXTURE_FLAGS_DEPTH16_PREFER_FAST_CLEAR = 256,
    NVN_TEXTURE_FLAGS_ZCULL_SUPPORT_STENCIL = 1024,
    FORMAT_RGBA = 4, FORMAT_RGBA_ALT = 5, FORMAT_BLOCK = 40,
};

typedef uintptr_t VkImage;
typedef struct { uint64_t backing, offset, size; } RcSourceRange;
typedef struct {
    uint32_t target, width, height, depth, format, flags, samples;
    uint8_t swizzle_r, swizzle_g, swizzle_b, swizzle_a;
} nvn_texdesc;
typedef struct {
    void *mem;
    nvn_texdesc d;
    uint64_t serial;
    const void *pool;
    int64_t off;
    struct { uint64_t size; } L;
    uint32_t pool_flags;
    uint8_t has_layout, layout[8];
} tex_t;
typedef struct {
    uint64_t addr;
    nvn_texdesc d;
    uint8_t has_layout, layout[8], pad[7];
} TexKey;
typedef struct { uint8_t swz[4], set_swizzle; } view_t;
typedef struct { VkImage image; uint64_t addr; uint8_t gone, mirrored, gpu_owned, swz[4]; } VkTexImage;
typedef struct { struct { VkImage image; } resident; } Material;
typedef struct {
    struct { RcSourceRange range; uint64_t mapping; } interval;
    uint64_t texture_serial_cut;
} VkNativeMapping;
typedef struct Tex {
    TexKey key;
    tex_t t;
    VkTexImage pub;
    struct Tex *next_at;
    Material *material;
    struct { VkNativeMapping original; } native_placement;
    int alloc, bound_to;
    uint64_t checked, checked_authority, use_round, use_frame, samp_frame;
    uint32_t gpu_gen;
    uint8_t released, superseded, overwritten, uploaded, retiring, up_retry, sfill, gpu_dirty, rewritten;
    uint8_t named_table_selected;
} Tex;
typedef struct {
    tex_t t;
    view_t v;
    uint64_t absent_mapping, absent_protection;
    uint8_t used, cwant, has_view, finalized;
} TexSlot;
typedef struct {
    uint64_t deadline;
    unsigned same_refusal, yielded, held_capacity;
} NamedTextureWork;
typedef struct {
    tex_t descriptor;
    struct { uint64_t id; } handle;
    uint64_t mapping;
    view_t view;
    uint8_t finalized, has_view, wanted;
} ImageTableRegistration;
typedef struct {
    ImageTableRegistration registration;
    int current, present;
    ImageTableRegistration extra[15];
    uint16_t live, published;
} VkTextureTableCut;
typedef struct VkNativeImageHold {
    VkImage image;
    struct { uint64_t generation; } fact;
    unsigned uses, table_selected, table_disused, retired;
    struct VkNativeImageHold *next;
} VkNativeImageHold;
typedef struct { const VkNativeImageHold *native; void *material; uint64_t key[2]; } VkTextureTableViewHold;
typedef struct { uint64_t serial; uint8_t kind; } VkTableSelection;
enum {
    VK_TABLE_SELECTION_NONE, VK_TABLE_SELECTION_NATIVE, VK_TABLE_SELECTION_FINALIZED_EMPTY,
    VK_TABLE_SELECTION_DISUSED, VK_TABLE_SELECTION_UNMAPPED,
};

static const uint64_t gpu_address = 0x9000, other_address = 0x9200, cpu_address = 0x4000;
static const uint64_t window_cut = 70;
static const char window_pool;
static struct { unsigned n; } by_key, by_addr, holds;
static Tex *exact_entry, *address_head, *cold_entry;
static VkImage active_content;
static uint64_t mapping_now, topology_now, restore_calls, create_calls;
static unsigned key_lookups, topology_reads, topology_checks;
static unsigned change_mapping, change_protection;
static Material material;
static struct { uint64_t absence_learned; } PD;
static unsigned pool_ctx = 1, resolve_held, resolve_stale, readable, permit_restore, format_supported;
static uint64_t n_stale, n_stale_hm, n_stale_kept;
static NamedTextureWork work, *named_texture_work = &work;

static void *nvn_hm_get(const void *table, const void *key) {
    if (table == &by_key) {
        ++key_lookups;
        return exact_entry && !memcmp(&exact_entry->key, key, sizeof(TexKey)) ? exact_entry : NULL;
    }
    if (table == &by_addr)
        return address_head && address_head->key.addr == *(const uint64_t *)key ? address_head : NULL;
    assert(table == &holds);
    return holds.n ? &holds : NULL;
}
static int nvn_gpu_only(uint64_t address) { return address == gpu_address || address == other_address; }
static int vk_native_mapping_capture(const tex_t *t, VkNativeMapping *mapping) {
    const uint64_t address = (uintptr_t)t->mem;
    if (t->pool_flags != VIRTUAL_FLAGS || t->pool != &window_pool || t->serial <= window_cut ||
        !nvn_gpu_only(address) || t->off != (int64_t)(address - gpu_address) ||
        !t->L.size || t->L.size > 8192 || !mapping_now) return 0;
    *mapping = (VkNativeMapping){.interval = {{1, address, t->L.size}, mapping_now},
        .texture_serial_cut = window_cut};
    return 1;
}
static int vk_native_mapping_equal(const VkNativeMapping *a, const VkNativeMapping *b) {
    return a->interval.mapping == b->interval.mapping &&
        a->interval.range.offset == b->interval.range.offset && a->interval.range.size == b->interval.range.size;
}
static int native_mapping_layout(const Tex *e) { return e->alloc; }
static int native_compute_storage_layout(const Tex *e) { (void)e; return 0; }
static uint64_t vk_native_effect_topology(void) { ++topology_reads; return topology_now; }
static int vk_native_effect_topology_current(uint64_t topology) {
    ++topology_checks;
    return topology == topology_now;
}
static int nvn_fmt_bpb(uint32_t format, int *bw, int *bh) {
    *bw = *bh = format == FORMAT_BLOCK ? 4 : 1;
    return 4;
}
static void rt_log(const char *format, ...) { (void)format; }
static int rt_knob(const char *name, const char *fallback) {
    assert(!strcmp(name, "TEX_STALE_KEPT") && !strcmp(fallback, "1"));
    return 1;
}
static int storage_rewritten(const Tex *source, uint32_t generation, uint32_t *now) {
    *now = generation + source->rewritten;
    return source->rewritten;
}
static int shader_metadata_cold(const tex_t *t, VkTexImage *out) {
    (void)t;
    *out = (VkTexImage){0};
    return format_supported;
}
static void content_require_resident(Tex *entry) {
    restore_calls++;
    if (permit_restore) {
        entry->pub.image = 93;
        entry->uploaded = 1;
    }
}
static int terrain_heightmap(const tex_t *t) { (void)t; return 0; }
static uint64_t mem_mapping_serial(void) { return mapping_now; }
static uint64_t mem_protection_serial(void) { return 1; }
static int mem_readable(uint64_t addr, uint64_t size) { (void)addr; (void)size; return readable; }
static int mem_mapping_range_unchanged(uint64_t addr, uint64_t size, uint64_t mapping) {
    (void)addr; (void)size;
    return !change_mapping && mapping == mapping_now;
}
static int mem_protection_range_unchanged(uint64_t addr, uint64_t size, uint64_t protection) {
    (void)addr; (void)size;
    return !change_protection && protection == mem_protection_serial();
}
static uint64_t kern_now_ns(void) { return 100; }
static int want_take(void) { return 0; }
static Tex *entry_of(const tex_t *t) { (void)t; create_calls++; return cold_entry; }
static void retire_cancel(Tex *entry) { entry->retiring = 0; }
static const ImageTableRegistration *texture_table_registration_at_locked(
    const VkTextureTableCut *cut, uint32_t cell, int *current) {
    if (!cut || !cell || cell > 16) return NULL;
    if (cell == 1) {
        if (!cut->present) return NULL;
        if (current) *current = cut->current;
        return &cut->registration;
    }
    const uint16_t bit = (uint16_t)(1u << (cell - 1));
    if (!(cut->published & bit)) return NULL;
    if (current) *current = (cut->live & bit) != 0;
    return &cut->extra[cell - 2];
}
static int content_use_image_find(VkImage image) { return image && image == active_content; }
static int rc_range_equal(RcSourceRange a, RcSourceRange b) {
    return a.backing == b.backing && a.offset == b.offset && a.size == b.size;
}
static int rc_range_valid(RcSourceRange range) {
    return range.backing && range.size && range.offset <= UINT64_MAX - range.size;
}

#include "original_resolver.h"
#if !BASELINE_ONLY
enum { NATIVE_IMAGE_BUCKETS = 512 };
static VkNativeImageHold *native_image_owners[NATIVE_IMAGE_BUCKETS];
static unsigned cmd_once, cmd_lock, custody_locks, custody_unlocks;

static void cmd_init(void *unused) { (void)unused; }
static void plat_once(unsigned *once, void (*init)(void *), void *context) {
    if (!*once) init(context);
    *once = 1;
}
static void plat_rmutex_lock(unsigned *lock) { assert(lock == &cmd_lock && !*lock); *lock = 1; custody_locks++; }
static void plat_rmutex_unlock(unsigned *lock) { assert(lock == &cmd_lock && *lock); *lock = 0; custody_unlocks++; }
#include "candidate_custody.h"

static void publish_native(VkNativeImageHold *hold, uint64_t generation) {
    hold->fact.generation = generation;
    *native_image_link(hold->image) = hold;
}
static void clear_native(VkImage image) { *native_image_link(image) = NULL; }

static int named_table_preparing;
static uint64_t submit_epoch, look_round, content_uses, material_uses;
static struct { uint64_t frames; } gfx_counters;
static void content_use(Tex *entry) { (void)entry; content_uses++; }
static uint64_t vk_exec_recording_fence(void) { return gfx_counters.frames; }
static void texture_material_note_use(Material *m, uint64_t frame, uint64_t epoch) {
    assert(m && frame == gfx_counters.frames && epoch == submit_epoch);
    material_uses++;
}
static void *rc_registry_runtime(void) { return &gfx_counters; }
static uint64_t rc_registry_authority_epoch(const void *registry) {
    assert(registry == &gfx_counters);
    return 41;
}
#include "original_touch.h"
#include "candidate_batch.h"
#include "candidate_selection.h"

#define VK_POOL_TEX 32768
#define VK_POOL_KINDS 3
#include "texture_table_direct.h"
static struct {
    const VkTextureTableCut *cut;
    uint32_t kinds;
    uint64_t dirty[VK_POOL_TEX / 64], registrations[VK_POOL_TEX];
    VkTableSelection selection[VK_POOL_TEX];
    VkTextureTableViewHold *holds[VK_POOL_TEX * VK_POOL_KINDS];
    RcSourceRange resolved[VK_POOL_TEX];
} named_table;
static struct { VkImage image[VK_POOL_TEX * VK_POOL_KINDS]; } PL;
static int route_cadence_on = 1;
static uint64_t named_table_address_checks, named_table_address_reuses;
static struct { uint64_t address_valid; } named_table_rechecks;
#include "candidate_callback.h"

#include "fresh_deps.h"
enum { RT_GPU_VA_BASE = 0x9000, RT_GPU_VA_SIZE = 0x9000, TABLE_REGION_SHIFT = 12 };
typedef struct {
    FreshDeps *ranges;
    int (*address_affected)(uintptr_t owner, void *);
    unsigned observation;
    int exact, capture;
    uint64_t address_events, address_visits, shared_choices;
} TextureTableWatch;
static void route_cadence_event(unsigned kind, uint64_t a, uint64_t b, uint64_t c) {
    (void)kind;
    (void)a;
    (void)b;
    (void)c;
    assert(0);
}
#include "candidate_watch.h"
#endif

typedef struct {
    Tex *entry;
    view_t view;
    int has_view, unsupported, held, stale, restore, create;
} Result;
typedef struct { Tex entries[4]; VkTextureTableCut cut; } Fixture;

static Tex fresh_entry(tex_t t, VkImage image) {
    Tex entry = {.t = t, .pub = {.addr = (uintptr_t)t.mem, .image = image, .swz = {1, 2, 3, 4}},
        .alloc = 1, .uploaded = image != 0};
    vk_native_mapping_capture(&t, &entry.native_placement.original);
    make_key(&t, &entry.key);
    return entry;
}

static void reset(Fixture *fixture, int cpu, int finalized) {
    *fixture = (Fixture){0};
    exact_entry = address_head = cold_entry = NULL;
    holds.n = active_content = restore_calls = create_calls = resolve_held = resolve_stale = 0;
    mapping_now = topology_now = readable = format_supported = 1;
    key_lookups = topology_reads = topology_checks = 0;
    change_mapping = change_protection = 0;
#if !BASELINE_ONLY
    memset(native_image_owners, 0, sizeof(native_image_owners));
    cmd_once = cmd_lock = custody_locks = custody_unlocks = 0;
    named_table_preparing = 0;
    content_uses = material_uses = 0;
    submit_epoch = 7;
    look_round = 3;
    gfx_counters.frames = 13;
#endif
    permit_restore = 0;
    work = (NamedTextureWork){0};
    fixture->cut.current = fixture->cut.present = 1;
    fixture->cut.registration = (ImageTableRegistration){
        .descriptor = {.mem = (void *)(uintptr_t)(cpu ? cpu_address : gpu_address),
            .d = {.target = NVN_TEXTURE_TARGET_2D, .width = 64, .height = 32, .depth = 1, .format = FORMAT_RGBA},
            .serial = 100, .L = {4096}, .pool_flags = NVN_MEMORY_POOL_FLAGS_CPU_CACHED},
        .handle = {502}, .mapping = mapping_now, .finalized = finalized,
    };
}

static Tex *add(Fixture *fixture, unsigned index, VkImage image, int exact, uint8_t variant) {
    tex_t descriptor = fixture->cut.registration.descriptor;
    descriptor.serial += exact ? 0 : 1 + index;
    if (variant == 1) descriptor.d.swizzle_r = NVN_TEXTURE_SWIZZLE_A;
    if (variant == 2) descriptor.d.format = FORMAT_RGBA_ALT;
    if (variant == 3) descriptor.d.width *= 2;
    if (variant == 4) descriptor.d.target++;
    if (variant == 5) descriptor.d.format = FORMAT_BLOCK, descriptor.d.width *= 2;
    Tex *entry = &fixture->entries[index];
    *entry = fresh_entry(descriptor, image);
    entry->next_at = address_head;
    address_head = entry;
    if (exact) exact_entry = entry;
    return entry;
}

static Result original_registration(const ImageTableRegistration *registration) {
    TexSlot slot = {.t = registration->descriptor, .v = registration->view, .has_view = registration->has_view,
        .finalized = registration->finalized, .used = 1, .cwant = registration->wanted};
    Result result = {0};
    resolve_held = resolve_stale = 0;
    restore_calls = create_calls = 0;
    result.entry = slot_resolve(&slot, &result.view, &result.has_view, &result.unsupported);
    result.held = resolve_held;
    result.stale = resolve_stale;
    result.restore = (int)restore_calls;
    result.create = (int)create_calls;
    return result;
}

static Result original(const Fixture *fixture) {
    return original_registration(&fixture->cut.registration);
}

static int gpu_content(const Tex *entry) {
    return entry->pub.gpu_owned && (!entry->pub.mirrored || (entry->gpu_dirty && !entry->rewritten));
}

// Rank the complete bucket by authored priority, then independently model each slow-path result.
// This reference does not call the extracted resident selector or resolver.
static int reference_mapping(const Tex *entry, const tex_t *requested) {
    VkNativeMapping found;
    int is_mapped = vk_native_mapping_capture(requested, &found);
    const VkNativeMapping *original = &entry->native_placement.original;
    if (!original->interval.mapping) return !entry->alloc || entry->bound_to || !is_mapped;
    return is_mapped && original->interval.mapping == found.interval.mapping &&
        original->interval.range.offset == found.interval.range.offset &&
        entry->t.L.size <= 8192;
}

static Result reference(const Fixture *fixture) {
    const ImageTableRegistration *registration = &fixture->cut.registration;
    const tex_t *t = &registration->descriptor;
    const nvn_texdesc *wanted = &t->d;
    const int cpu = (uintptr_t)t->mem == cpu_address;
    const int finalized = registration->finalized;
    Result result = {.view = registration->view, .has_view = registration->has_view};
    const uint64_t addr = (uintptr_t)t->mem;
    TexKey wanted_key;
    make_key(t, &wanted_key);
    Tex *own = exact_entry && !memcmp(&exact_entry->key, &wanted_key, sizeof wanted_key) &&
        reference_mapping(exact_entry, t) ? exact_entry : NULL;
    unsigned rank = 0;
    if (own && !own->released && !finalized) result.entry = own, rank = 3;
    Tex *head = address_head && address_head->key.addr == addr ? address_head : NULL;
    if (!head && !format_supported) {
        result.unsupported = 1;
        return result;
    }
    for (Tex *p = head; p; p = p->next_at) {
        const nvn_texdesc *candidate = &p->t.d;
        if (p->released || !reference_mapping(p, t) || candidate->target != wanted->target) continue;
        const int same_dimensions = candidate->width == wanted->width && candidate->height == wanted->height &&
            candidate->depth == wanted->depth;
        const int identical_layout = same_dimensions && candidate->format == wanted->format;
        unsigned preference = 0;
        if (identical_layout && (!cpu || !finalized || gpu_content(p))) preference = 2;
        else if ((!cpu || gpu_content(p)) && (same_dimensions || candidate->format == FORMAT_BLOCK)) preference = 1;
        if (preference > rank) result.entry = p, rank = preference;
    }
    if (!result.entry) {
        if (cpu && finalized && own && own->released && own->material && !own->pub.image) result.restore = 1;
        if (!cpu && own && !own->superseded) result.entry = own;
        else if (cpu && finalized) {
            if (own && !own->superseded && !own->overwritten &&
                (own->uploaded || own->pub.gpu_owned || (result.restore && permit_restore)))
                result.entry = own;
            else result.stale = 1;
        }
    }
    if (!result.entry && t->mem && !result.stale) {
        if (holds.n) result.held = 1;
        else if (readable && !work.same_refusal && !(work.deadline && work.deadline <= 100)) {
            result.create = 1;
            result.entry = cold_entry;
        }
    }
    if (result.entry && result.entry->retiring) result.entry = NULL, result.held = 1;
    if (result.entry && !(registration->has_view && registration->view.set_swizzle)) {
        uint8_t swizzle[] = {wanted->swizzle_r, wanted->swizzle_g, wanted->swizzle_b, wanted->swizzle_a};
        if (!(swizzle[0] | swizzle[1] | swizzle[2] | swizzle[3])) memcpy(swizzle, (uint8_t[]){1, 2, 3, 4}, 4);
        if (memcmp(swizzle, result.entry->pub.swz, 4)) {
            memcpy(result.view.swz, swizzle, 4);
            result.view.set_swizzle = 1;
            result.has_view = 1;
        }
    }
    return result;
}

static unsigned oracle_checks;
static Result compare_resolvers(const Fixture *fixture) {
    Result want = reference(fixture);
    const unsigned lookups = key_lookups;
    Result got = original(fixture);
    assert(key_lookups == lookups + 1);
    assert(want.entry == got.entry && want.has_view == got.has_view &&
           !memcmp(&want.view, &got.view, sizeof(want.view)) && want.unsupported == got.unsupported &&
           want.stale == got.stale && want.held == got.held && want.restore == got.restore && want.create == got.create);
    oracle_checks++;
    return got;
}

typedef struct { uint64_t scene, ordinal; uint32_t frame, cell, equality; } AuditRecord;
#include "audit_records.h"

static void audit_signature_checks(void) {
    unsigned changed = 0;
    for (size_t i = 0; i < sizeof(audit_records)/sizeof(audit_records[0]); ++i) {
        const AuditRecord *record = &audit_records[i];
        assert(record->scene && record->ordinal && record->frame && record->cell < 32768);
        changed += record->equality != 0xf80;
        assert(record->equality == 0xf80 || record->equality == 0xa00 || record->equality == 0 ||
               record->equality == 0xe00 || record->equality == 0x180);
    }
    if (sizeof(audit_records)) assert(changed == 189);
}

static void resolver_matrix(void) {
    Fixture fixture;
    for (unsigned cpu = 0; cpu <= 1; ++cpu)
    for (unsigned finalized = 0; finalized <= 1; ++finalized)
    for (unsigned exact_state = 0; exact_state <= 8; ++exact_state)
    for (unsigned near_variant = 1; near_variant <= 5; ++near_variant)
    for (unsigned far_variant = 1; far_variant <= 5; ++far_variant)
    for (unsigned state = 0; state < 16; ++state) {
        reset(&fixture, cpu, finalized);
        if (exact_state) {
            Tex *entry = add(&fixture, 0, exact_state == 8 ? 0 : 91, 1, 0);
            entry->released = exact_state >= 2;
            entry->superseded = exact_state == 3;
            entry->overwritten = exact_state == 4;
            entry->retiring = exact_state == 5;
            entry->native_placement.original.interval.mapping += exact_state == 6;
            entry->up_retry = exact_state == 7;
            if (exact_state == 8) entry->material = &material;
        }
        Tex *far = add(&fixture, 1, 21, 0, far_variant);
        Tex *near = add(&fixture, 2, 22, 0, near_variant);
        near->pub.gpu_owned = far->pub.gpu_owned = 1;
        near->pub.mirrored = far->pub.mirrored = 1;
        near->gpu_dirty = far->gpu_dirty = 1;
        near->rewritten = state & 1;
        far->rewritten = (state >> 1) & 1;
        near->native_placement.original.interval.mapping += (state >> 2) & 1;
        far->released = (state >> 3) & 1;
        permit_restore = 1;
        compare_resolvers(&fixture);
    }
}

#if !BASELINE_ONLY
typedef struct {
    VkTableSelection selection;
    RcSourceRange authored, resolved;
    VkImage image;
    const VkTextureTableViewHold *holder;
    uint64_t registration;
    view_t view;
    int has_view;
} Snapshot;

static unsigned candidate_checks, accepted_checks;

static void install_cell(Fixture *fixture, uint32_t cell, Snapshot before) {
    named_table.cut = &fixture->cut;
    named_table.dirty[0] = 0;
    named_table.kinds = 1;
    named_table.registrations[cell] = before.registration;
    named_table.selection[cell] = before.selection;
    named_table.resolved[cell] = before.resolved;
    named_table.holds[cell] = (VkTextureTableViewHold *)before.holder;
    PL.image[cell] = before.image;
}

static void install_snapshot(Fixture *fixture, Snapshot before) {
    install_cell(fixture, 1, before);
}

static Snapshot snapshot(Fixture *fixture, unsigned kind, VkTextureTableViewHold *holder) {
    Result result = compare_resolvers(fixture);
    tex_t *t = &fixture->cut.registration.descriptor;
    Snapshot before = {.selection.kind = kind, .registration = fixture->cut.registration.handle.id,
        .authored = {1, (uintptr_t)t->mem, t->L.size},
        .view = result.view, .has_view = result.has_view};
    if (kind == VK_TABLE_SELECTION_NATIVE) {
        assert(result.entry && result.entry->pub.image && holder);
        before.selection.serial = result.entry->t.serial;
        before.resolved = (RcSourceRange){1, result.entry->pub.addr, result.entry->t.L.size};
        before.image = result.entry->pub.image;
        before.holder = holder;
    } else {
        assert(!result.entry);
    }
    return before;
}

static void check_selection(Fixture *fixture, Snapshot before, int expected, const char *label) {
    uint64_t restore_before = restore_calls, create_before = create_calls;
    int accepted = vk_texture_table_selection_unchanged_locked(&fixture->cut, 1, before.registration,
        before.selection, before.resolved, before.image, before.holder, NULL);
    if (accepted != expected) {
        fprintf(stderr, "%s: predicate returned %d, expected %d\n", label, accepted, expected);
        assert(accepted == expected);
    }
    install_snapshot(fixture, before);
    uint64_t address_valid_before = named_table_rechecks.address_valid;
    uint64_t checks_before = named_table_address_checks, reuses_before = named_table_address_reuses;
    assert(named_table_address_affected(2, NULL) == !accepted);
    assert(named_table_address_checks == checks_before + 1 && named_table_address_reuses == reuses_before + accepted);
    assert(named_table_rechecks.address_valid == address_valid_before + accepted);
    assert(restore_calls == restore_before && create_calls == create_before &&
           custody_locks == custody_unlocks && !cmd_lock);
    if (accepted) {
        Result current = compare_resolvers(fixture);
        if (before.selection.kind == VK_TABLE_SELECTION_NATIVE) {
            assert(current.entry && current.entry->pub.image == before.image &&
                current.entry->t.serial == before.selection.serial &&
                rc_range_equal(before.resolved, (RcSourceRange){1, current.entry->pub.addr, current.entry->t.L.size}));
        } else {
            assert(!current.entry && !current.restore && !current.create && !current.unsupported);
        }
        assert(current.has_view == before.has_view && !memcmp(&current.view, &before.view, sizeof(current.view)));
        accepted_checks++;
    }
    candidate_checks++;
}

static void callback_checks(void) {
    Fixture fixture;
    reset(&fixture, 0, 0);
    VkNativeImageHold native = {.image = 98};
    VkTextureTableViewHold held = {.native = &native, .key = {0, 11}}, wrong = held;
    publish_native(&native, held.key[1]);
    add(&fixture, 0, native.image, 1, 0);
    Snapshot before = snapshot(&fixture, VK_TABLE_SELECTION_NATIVE, &held);
    install_snapshot(&fixture, before);
    const unsigned second_kind = 2 * VK_POOL_TEX + 1;
    named_table.kinds = 5;
    PL.image[second_kind] = before.image;
    named_table.holds[second_kind] = &held;
    assert(!named_table_address_affected(2, NULL));
    ++PL.image[second_kind];
    assert(named_table_address_affected(2, NULL));
    --PL.image[second_kind];
    named_table.holds[second_kind] = &wrong;
    assert(named_table_address_affected(2, NULL));
    named_table.holds[second_kind] = NULL;
    assert(named_table_address_affected(2, NULL));
    named_table.holds[second_kind] = &held;
    named_table.dirty[0] = 2;
    assert(named_table_address_affected(2, NULL));
    named_table.dirty[0] = 0;
    named_table.registrations[1] = 0;
    assert(named_table_address_affected(2, NULL));
    assert(custody_locks == custody_unlocks && !cmd_lock);
}

static unsigned audit_mask(Snapshot a, Snapshot b) {
    return ((a.image == b.image && a.has_view == b.has_view && !memcmp(&a.view, &b.view, sizeof(a.view))) << 7) |
        ((a.holder == b.holder) << 8) | ((a.registration == b.registration) << 9) |
        (rc_range_equal(a.resolved, b.resolved) << 10) | (rc_range_equal(a.authored, b.authored) << 11);
}

static void audit_shaped_transitions(void) {
    // The diagnostic stores only equality bits. These are independent synthetic witnesses
    // for each observed signature, using the original resolver for both observations.
    const unsigned expected[] = {0xa00, 0, 0xe00, 0x180};
    const char *labels[] = {"image, holder and resolved range", "all five observed fields",
        "image and holder", "registration and both ranges"};
    for (unsigned variant = 0; variant < sizeof(expected) / sizeof(expected[0]); variant++) {
        Fixture fixture;
        VkNativeImageHold first_native = {.image = 91}, second_native = {.image = 92};
        VkTextureTableViewHold first = {.native = &first_native, .key = {0, 11}},
            second = {.native = &second_native, .key = {0, 12}};
        reset(&fixture, 0, 0);
        publish_native(&first_native, first.key[1]);
        Tex *original_entry = add(&fixture, 0, first_native.image, 1, 0);
        Snapshot before = snapshot(&fixture, VK_TABLE_SELECTION_NATIVE, &first);
        if (variant == 1 || variant == 3) {
            fixture.cut.registration.handle.id++;
            fixture.cut.registration.descriptor.L.size *= 2;
        }
        if (variant == 3) {
            original_entry->t.L.size *= 2;
        } else {
            original_entry->released = 1;
            Tex *replacement = add(&fixture, 1, second_native.image, 0, 2);
            if (!variant) replacement->t.L.size *= 2;
            clear_native(first_native.image);
            publish_native(&second_native, second.key[1]);
        }
        Snapshot after = snapshot(&fixture, VK_TABLE_SELECTION_NATIVE, variant == 3 ? &first : &second);
        assert(audit_mask(before, after) == expected[variant]);
        check_selection(&fixture, before, 0, labels[variant]);
    }
}

static void native_checks(void) {
    Fixture fixture;
    VkNativeImageHold held = {.image = 91}, other_owner = {.image = 91};
    VkTextureTableViewHold holder = {.native = &held, .key = {0, 11}};
    for (unsigned finalized = 0; finalized <= 1; ++finalized) {
        reset(&fixture, 0, finalized);
        publish_native(&held, holder.key[1]);
        Tex *entry = add(&fixture, 0, held.image, 1, 0);
        Snapshot before = snapshot(&fixture, VK_TABLE_SELECTION_NATIVE, &holder);
        check_selection(&fixture, before, 1, "stable exact image");
        entry->released = 1;
        check_selection(&fixture, before, 1, "released exact fallback");
        entry->superseded = 1;
        check_selection(&fixture, before, 0, "released exact superseded");
        Tex *follow = add(&fixture, 1, held.image, 0, 2);
        follow->t.L.size = 6144;
        check_selection(&fixture, before, 0, "followed representation differs in serial and range");
        before = snapshot(&fixture, VK_TABLE_SELECTION_NATIVE, &holder);
        check_selection(&fixture, before, 1, "stable followed image with distinct range");
        Tex *unrelated = add(&fixture, 2, held.image + 1, 0, 3);
        check_selection(&fixture, before, 1, "wrong-size sibling does not replace followed image");
        Tex *preferred = add(&fixture, 3, held.image + 2, 0, 1);
        check_selection(&fixture, before, 0, "same-layout sibling outranks compatible fallback");
        preferred->released = 1;
        unrelated->released = 1;
        follow->retiring = 1;
        check_selection(&fixture, before, 0, "winner disused");
        follow->retiring = 0;
        follow->overwritten = 1;
        check_selection(&fixture, before, 0, "winner overwritten");
        follow->overwritten = 0;
        follow->up_retry = 1;
        check_selection(&fixture, before, 0, "winner requires upload retry");
        follow->up_retry = 0;
        follow->pub.gone = 1;
        check_selection(&fixture, before, 0, "winner became unavailable");
        follow->pub.gone = 0;
        follow->pub.mirrored = 1;
        check_selection(&fixture, before, 0, "winner needs CPU backing");
        follow->pub.mirrored = 0;
        follow->material = &material;
        check_selection(&fixture, before, 0, "winner retains a material");
        follow->material = NULL;
        active_content = held.image;
        check_selection(&fixture, before, 0, "pending content authority");
        active_content = 0;
        held.retired = 1;
        check_selection(&fixture, before, 0, "holder retired");
        held.retired = 0;
        held.table_disused = 1;
        check_selection(&fixture, before, 0, "holder disused");
        held.table_disused = 0;
        held.fact.generation++;
        check_selection(&fixture, before, 0, "image kept with new holder generation");
        held.fact.generation--;
        publish_native(&other_owner, holder.key[1]);
        check_selection(&fixture, before, 0, "image handle reused by a different holder");
        clear_native(held.image);
        check_selection(&fixture, before, 0, "image has no current custody");
        assert(!*native_image_link(held.image));
        publish_native(&held, holder.key[1]);
        fixture.cut.registration.descriptor.pool_flags = VIRTUAL_FLAGS;
        fixture.cut.registration.descriptor.pool = &window_pool;
        check_selection(&fixture, before, 0, "mapped virtual window supersedes a private compatibility image");
        fixture.cut.registration.descriptor.pool_flags = NVN_MEMORY_POOL_FLAGS_CPU_CACHED;
        fixture.cut.registration.descriptor.pool = NULL;
        fixture.cut.current = 0;
        check_selection(&fixture, before, 0, "historical cut");
        fixture.cut.current = 1;
        fixture.cut.registration.handle.id++;
        check_selection(&fixture, before, 0, "registration replaced with equal image");
        fixture.cut.registration.handle.id--;
        follow->t.serial++;
        check_selection(&fixture, before, 0, "owner serial changed alone");
        follow->t.serial--;
        follow->t.L.size++;
        check_selection(&fixture, before, 0, "resolved range changed alone");
        follow->t.L.size--;
        check_selection(&fixture, before, 1, "stable after unrelated work");
    }

    reset(&fixture, 0, 0);
    fixture.cut.registration.descriptor.d.swizzle_a = NVN_TEXTURE_SWIZZLE_R;
    Tex *alias = add(&fixture, 0, held.image, 0, 1);
    publish_native(&held, holder.key[1]);
    Snapshot swizzled = snapshot(&fixture, VK_TABLE_SELECTION_NATIVE, &holder);
    assert(swizzled.has_view && swizzled.view.swz[3] == NVN_TEXTURE_SWIZZLE_R);
    check_selection(&fixture, swizzled, 1, "followed image preserves authored swizzle");
    alias->pub.image++;
    check_selection(&fixture, swizzled, 0, "followed image changes without range change");
}

static void empty_checks(void) {
    Fixture fixture;
    reset(&fixture, 1, 1);
    Snapshot before = snapshot(&fixture, VK_TABLE_SELECTION_FINALIZED_EMPTY, NULL);
    check_selection(&fixture, before, 1, "empty finalized mirrored slot");
    Tex *alias = add(&fixture, 0, 99, 0, 1);
    check_selection(&fixture, before, 1, "ordinary CPU alias has no GPU content");
    alias->pub.gpu_owned = alias->pub.mirrored = alias->gpu_dirty = 1;
    alias->rewritten = 1;
    check_selection(&fixture, before, 1, "CPU rewrote mirrored GPU alias");
    alias->rewritten = 0;
    check_selection(&fixture, before, 0, "empty slot gains a GPU-written alias");
    assert(compare_resolvers(&fixture).entry == alias);
    alias->retiring = 1;
    check_selection(&fixture, before, 0, "empty slot changes to disused");
    alias->released = 1;
    Tex *entry = add(&fixture, 1, 93, 1, 0);
    entry->released = 1;
    check_selection(&fixture, before, 0, "own released image retained by stale rule");
    entry->superseded = 1;
    check_selection(&fixture, before, 1, "own stale image was superseded");
    entry->superseded = 0;
    entry->pub.image = entry->uploaded = 0;
    entry->material = &material;
    check_selection(&fixture, before, 0, "released own material requires restore attempt");
    permit_restore = 1;
    Result restored = compare_resolvers(&fixture);
    assert(restored.restore && restored.entry == entry && entry->pub.image);
    check_selection(&fixture, before, 0, "restored own image changes empty choice");
    fixture.cut.registration.finalized = 0;
    check_selection(&fixture, before, 0, "nonfinalized slot requires ordinary resolution");

    reset(&fixture, 0, 0);
    readable = 0;
    before = snapshot(&fixture, VK_TABLE_SELECTION_UNMAPPED, NULL);
    check_selection(&fixture, before, 1, "unmapped range remains unreadable");
    change_mapping = 1;
    check_selection(&fixture, before, 0, "unmapped range changes mapping during check");
    change_mapping = 0;
    change_protection = 1;
    check_selection(&fixture, before, 0, "unmapped range changes protection during check");
    change_protection = 0;
    readable = 1;
    check_selection(&fixture, before, 0, "unmapped range becomes readable");
    readable = 0;
    add(&fixture, 0, 96, 0, 3);
    check_selection(&fixture, before, 0, "unmapped range now has a candidate address bucket");
    holds.n = 1;
    check_selection(&fixture, before, 0, "unmapped range changes to disused");
    before = snapshot(&fixture, VK_TABLE_SELECTION_DISUSED, NULL);
    check_selection(&fixture, before, 1, "retained disuse hold");
    holds.n = 0;
    check_selection(&fixture, before, 0, "disuse hold cleared");
    entry = add(&fixture, 1, 97, 1, 0);
    entry->retiring = 1;
    check_selection(&fixture, before, 1, "retiring winner remains disused");
    entry->retiring = 0;
    check_selection(&fixture, before, 0, "retiring winner becomes live");
    before.selection.kind = VK_TABLE_SELECTION_NONE;
    check_selection(&fixture, before, 0, "noncertified outcome remains on retry path");
}

static void unsupported_after_alias_disappears(void) {
    Fixture fixture;
    for (unsigned finalized = 0; finalized <= 1; finalized++) {
        reset(&fixture, 1, finalized);
        format_supported = 0;
        add(&fixture, 0, 96, 0, 3);
        holds.n = !finalized;
        Snapshot before = snapshot(&fixture,
            finalized ? VK_TABLE_SELECTION_FINALIZED_EMPTY : VK_TABLE_SELECTION_DISUSED, NULL);
        check_selection(&fixture, before, 1, "address bucket masks unsupported cold format");
        address_head = NULL;
        assert(compare_resolvers(&fixture).unsupported);
        check_selection(&fixture, before, 0, "last alias disappears and cold format is unsupported");
    }
}

static ImageTableRegistration *register_cell(Fixture *fixture, uint32_t cell, Snapshot before) {
    assert(cell > 1 && cell <= 16);
    const uint16_t bit = (uint16_t)(1u << (cell - 1));
    fixture->cut.live |= bit;
    fixture->cut.published |= bit;
    ImageTableRegistration *registration = &fixture->cut.extra[cell - 2];
    *registration = fixture->cut.registration;
    registration->handle.id += cell;
    before.registration = registration->handle.id;
    install_cell(fixture, cell, before);
    return registration;
}

static void shared_native_checks(void) {
    Fixture fixture;
    for (unsigned virtual_texture = 0; virtual_texture <= 1; ++virtual_texture) {
        reset(&fixture, 0, 0);
        VkNativeImageHold native = {.image = 95, .uses = 4};
        VkTextureTableViewHold held = {.native = &native, .key = {0, 12}};
        VkTextureTableViewHold other_view = {.native = &native, .key = {1, 12}};
        publish_native(&native, held.key[1]);
        if (virtual_texture) {
            fixture.cut.registration.descriptor.pool_flags = VIRTUAL_FLAGS;
            fixture.cut.registration.descriptor.pool = &window_pool;
        }
        Tex *entry = add(&fixture, 0, native.image, 1, 0);
        Snapshot before = snapshot(&fixture, VK_TABLE_SELECTION_NATIVE, &held);
        install_snapshot(&fixture, before);
        before.holder = &other_view;
        ImageTableRegistration *second = register_cell(&fixture, 2, before);
        second->has_view = second->view.set_swizzle = 1;
        second->view.swz[0] = NVN_TEXTURE_SWIZZLE_A;
        Result selected = original_registration(second);
        assert(selected.entry == entry && selected.has_view && selected.view.swz[0] == NVN_TEXTURE_SWIZZLE_A);
        VkTextureTableAddressBatch batch = {0};
        unsigned lookups = key_lookups;
        unsigned locks = custody_locks;
        assert(!named_table_address_affected(2, &batch));
        assert(!named_table_address_affected(3, &batch));
        assert(batch.shared == 1 && key_lookups == lookups + 1 && custody_locks == locks + 1);
        assert(topology_checks == virtual_texture && topology_reads == virtual_texture);
        assert(entry->named_table_selected && native.uses == 4);

        // The real mapping probe does not consult pool state for a nonvirtual descriptor.
        ++topology_now;
        ++mapping_now;
        lookups = key_lookups;
        assert(named_table_address_affected(3, &batch) == (int)virtual_texture);
        assert(batch.shared == 1 + !virtual_texture && key_lookups == lookups + virtual_texture);
        assert(original_registration(second).entry == (virtual_texture ? NULL : entry));
        --mapping_now;
        const uint32_t shared = batch.shared;
        lookups = key_lookups;
        assert(!named_table_address_affected(3, &batch));
        assert(batch.shared == shared + !virtual_texture && key_lookups == lookups + virtual_texture);
        // Any descriptor differences that can alter a virtual mapping go through the resolver.
        batch = (VkTextureTableAddressBatch){0};
        assert(!named_table_address_affected(2, &batch));
        const tex_t saved = second->descriptor;
        if (virtual_texture) {
            second->descriptor.serial = window_cut;
            assert(named_table_address_affected(3, &batch) && !original_registration(second).entry);
            second->descriptor.serial = window_cut - 1;
            assert(named_table_address_affected(3, &batch) && !original_registration(second).entry);
            second->descriptor = saved;
            second->descriptor.off++;
            assert(named_table_address_affected(3, &batch) && !original_registration(second).entry);
            second->descriptor = saved;
            second->descriptor.pool = NULL;
            assert(named_table_address_affected(3, &batch) && !original_registration(second).entry);
            second->descriptor = saved;
            second->descriptor.L.size *= 3;
            assert(named_table_address_affected(3, &batch) && !original_registration(second).entry);
            second->descriptor = saved;
            const uint64_t admitted[] = {saved.serial + 1, window_cut + 1};
            for (unsigned i = 0; i < sizeof(admitted) / sizeof(admitted[0]); ++i) {
                second->descriptor.serial = admitted[i];
                const unsigned full = key_lookups;
                const uint32_t prior_shared = batch.shared;
                assert(!named_table_address_affected(3, &batch));
                assert(key_lookups == full && batch.shared == prior_shared + 1);
                assert(original_registration(second).entry == entry);
            }
        } else {
            ++second->descriptor.serial;
            second->descriptor.pool = &window_pool;
            second->descriptor.off++;
            second->descriptor.L.size *= 3;
            lookups = key_lookups;
            assert(!named_table_address_affected(3, &batch) && key_lookups == lookups);
        }
        second->descriptor = saved;
        batch = (VkTextureTableAddressBatch){0};
        assert(!named_table_address_affected(2, &batch));

        // The shared choice must still prove each member's authored and installed identities.
        ++named_table.selection[2].serial;
        assert(named_table_address_affected(3, &batch));
        --named_table.selection[2].serial;
        ++named_table.resolved[2].size;
        assert(named_table_address_affected(3, &batch));
        --named_table.resolved[2].size;
        ++named_table.registrations[2];
        assert(named_table_address_affected(3, &batch));
        --named_table.registrations[2];
        fixture.cut.live &= ~(1u << 1);
        assert(named_table_address_affected(3, &batch));
        fixture.cut.live |= 1u << 1;
        ++other_view.key[1];
        assert(named_table_address_affected(3, &batch));
        --other_view.key[1];
        VkNativeImageHold replacement = {.image = native.image, .uses = 1};
        native.retired = 1;
        publish_native(&replacement, held.key[1]);
        assert(named_table_address_affected(3, &batch));
        native.retired = 0;
        publish_native(&native, held.key[1]);
        native.table_disused = 1;
        assert(named_table_address_affected(3, &batch));
        native.table_disused = 0;
        const uint32_t shared_before_recipe = batch.shared;
        lookups = key_lookups;
        second->descriptor.d.swizzle_r = NVN_TEXTURE_SWIZZLE_A;
        assert(!named_table_address_affected(3, &batch));
        assert(batch.shared == shared_before_recipe && key_lookups == lookups + 1);
        assert(original_registration(second).entry == entry);
        batch = (VkTextureTableAddressBatch){0};
        assert(!named_table_address_affected(2, &batch));
        second->descriptor.d.width *= 2;
        assert(named_table_address_affected(3, &batch));
        assert(original_registration(second).entry == NULL);
        assert(custody_locks == custody_unlocks && !cmd_lock);
    }
}

static void private_virtual_serial_checks(void) {
    Fixture fixture;
    reset(&fixture, 0, 0);
    mapping_now = 0;
    fixture.cut.registration.descriptor.pool_flags = VIRTUAL_FLAGS;
    fixture.cut.registration.descriptor.pool = &window_pool;
    VkNativeImageHold native = {.image = 97, .uses = 2};
    VkTextureTableViewHold held = {.native = &native, .key = {0, 12}};
    publish_native(&native, held.key[1]);
    Tex *entry = add(&fixture, 0, native.image, 1, 0);
    assert(!entry->native_placement.original.interval.mapping);
    Snapshot before = snapshot(&fixture, VK_TABLE_SELECTION_NATIVE, &held);
    install_snapshot(&fixture, before);
    ImageTableRegistration *second = register_cell(&fixture, 2, before);
    VkTextureTableAddressBatch batch = {0};
    assert(!named_table_address_affected(2, &batch));
    assert(!named_table_address_affected(3, &batch) && batch.shared == 1);

    // A private image behind a hole has no proven window cutoff for a different authored serial.
    ++second->descriptor.serial;
    const unsigned full = key_lookups;
    assert(!named_table_address_affected(3, &batch));
    assert(batch.shared == 1 && key_lookups == full + 1);
    assert(original_registration(second).entry == entry);

    ++mapping_now;
    ++topology_now;
    assert(named_table_address_affected(3, &batch) && batch.shared == 1);
    assert(!original_registration(second).entry);
}

static void mixed_address_checks(void) {
    Fixture fixture;
    reset(&fixture, 0, 0);
    VkNativeImageHold native = {.image = 96, .uses = 6};
    VkTextureTableViewHold held = {.native = &native, .key = {0, 12}};
    publish_native(&native, held.key[1]);
    Tex *entry = add(&fixture, 0, native.image, 1, 0);
    Snapshot before = snapshot(&fixture, VK_TABLE_SELECTION_NATIVE, &held);
    install_snapshot(&fixture, before);
    for (uint32_t cell = 2; cell <= 6; ++cell) register_cell(&fixture, cell, before);
    ++named_table.selection[3].serial;
    fixture.cut.extra[2].descriptor.d.width *= 2;
    fixture.cut.extra[4].descriptor.mem = (void *)(uintptr_t)other_address;

    FreshDeps *ranges = fresh_deps_create_start_indexed(32, TABLE_REGION_SHIFT);
    assert(ranges);
    uint32_t nodes[7] = {0};
    for (uint32_t cell = 1; cell <= 6; ++cell) {
        uint64_t address = cell == 6 ? other_address : gpu_address;
        nodes[cell] = fresh_deps_add(ranges, cell + 1, address, 0x100);
        assert(nodes[cell]);
        fresh_deps_clean(ranges, nodes[cell]);
    }
    TextureTableWatch watch = {.ranges = ranges, .exact = 1, .address_affected = named_table_address_affected};
    unsigned lookups = key_lookups;
    texture_table_watch_address(gpu_address, &watch);
    assert(!fresh_deps_dirty(ranges, nodes[6]));
    assert(key_lookups == lookups + 3 && watch.address_visits == 1 && watch.shared_choices == 2);
    for (unsigned cell = 1; cell <= 5; ++cell) {
        const ImageTableRegistration *reg = texture_table_registration_at_locked(&fixture.cut, cell, NULL);
        Result full = original_registration(reg);
        int kept = full.entry == entry && entry->pub.image == PL.image[cell] &&
            full.entry->t.serial == named_table.selection[cell].serial &&
            rc_range_equal(named_table.resolved[cell], (RcSourceRange){1, full.entry->pub.addr, full.entry->t.L.size});
        assert(fresh_deps_dirty(ranges, nodes[cell]) == !kept);
    }
    // Another address in the same region starts a new batch with its own resolver input.
    lookups = key_lookups;
    texture_table_watch_address(other_address, &watch);
    assert(key_lookups == lookups + 1 && watch.address_visits == 2 && watch.shared_choices == 2);
    assert(fresh_deps_dirty(ranges, nodes[6]));
    assert(!original_registration(&fixture.cut.extra[4]).entry);
    assert(fresh_deps_dirty_count(ranges) == 3);
    fresh_deps_destroy(ranges);
}

static void touch_and_custody_checks(void) {
    Fixture fixture;
    reset(&fixture, 0, 0);
    VkNativeImageHold native = {.image = 97, .uses = 4};
    VkTextureTableViewHold held = {.native = &native, .key = {0, 22}};
    publish_native(&native, held.key[1]);
    Tex *entry = add(&fixture, 0, native.image, 1, 0);
    entry->samp_frame = 8;
    Snapshot before = snapshot(&fixture, VK_TABLE_SELECTION_NATIVE, &held);
    install_snapshot(&fixture, before);
    pool_ctx = named_table_preparing = 0;
    assert(!named_table_address_affected(2, NULL));
    assert(entry->checked == submit_epoch && entry->checked_authority == 41 && entry->named_table_selected);
    assert(entry->use_round == look_round && entry->use_frame == gfx_counters.frames && entry->samp_frame == 8);
    assert(!pool_ctx && !named_table_preparing && !content_uses && !material_uses);
    assert(native.uses == 4 && !native.table_selected && *native_image_link(native.image) == &native &&
           custody_locks == 1 && custody_unlocks == 1 && !cmd_lock);
    gfx_counters.frames++;
    assert(!named_table_address_affected(2, NULL));
    assert(entry->use_frame == gfx_counters.frames - 1);
    submit_epoch++;
    assert(!named_table_address_affected(2, NULL));
    assert(entry->checked == submit_epoch && entry->use_frame == gfx_counters.frames);
    submit_epoch++;
    entry->released = 1;
    assert(!named_table_address_affected(2, NULL));
    assert(entry->checked == submit_epoch - 1 && entry->use_frame == gfx_counters.frames);
    entry->released = entry->uploaded = 0;
    gfx_counters.frames++;
    assert(!named_table_address_affected(2, NULL));
    assert(entry->checked == submit_epoch && entry->use_frame == gfx_counters.frames);
    gfx_counters.frames++;
    assert(!named_table_address_affected(2, NULL));
    assert(entry->use_frame == gfx_counters.frames);
    pool_ctx = 1;
}
#endif

int main(void) {
    resolver_matrix();
    audit_signature_checks();
#if !BASELINE_ONLY
    native_checks();
    empty_checks();
    callback_checks();
    shared_native_checks();
    private_virtual_serial_checks();
    mixed_address_checks();
    audit_shaped_transitions();
    unsupported_after_alias_disappears();
    touch_and_custody_checks();
    puts("Production address batches share eligible choices and preserve mixed-row resolver outcomes.");
    printf("Production address predicate passed %u transitions (%u safe skips).\n", candidate_checks, accepted_checks);
#endif
    printf("Production slot resolver and independent ordering agree on %u synthetic cases.\n", oracle_checks);
    return 0;
}
