
#include "group-selection.h"
#include "fresh_deps.h"
#define VK_POOL_TEX 32768
#define VK_POOL_KINDS 3
#include "texture_table_direct.h"
enum { RT_GPU_VA_BASE = 0x9000, RT_GPU_VA_SIZE = 0x9000, TABLE_REGION_SHIFT = 12 };
typedef struct {
    FreshDeps *ranges;
    uint32_t nodes[VK_POOL_TEX][2];
    int (*address_affected)(uintptr_t, void *);
    void (*address_grouped)(uint64_t, VkTextureTableAddressBatch *);
    unsigned observation;
    int exact, capture;
    uint64_t address_visits, shared_choices, group_topology, group_authority;
} TextureTableWatch;
static struct {
    const VkTextureTableCut *cut;
    TextureTableWatch watch;
    uint32_t kinds;
    uint64_t dirty[VK_POOL_TEX / 64], registrations[VK_POOL_TEX];
    VkTableSelection selection[VK_POOL_TEX];
    VkTextureTableViewHold *holds[VK_POOL_TEX * VK_POOL_KINDS];
    RcSourceRange authored[VK_POOL_TEX], resolved[VK_POOL_TEX];
    uint8_t retry[VK_POOL_TEX], compatibility_window[VK_POOL_TEX];
} named_table;
static struct { VkImage image[VK_POOL_TEX * VK_POOL_KINDS]; } PL;
static uint64_t named_table_address_checks, named_table_address_reuses;
static struct { uint64_t address_valid; } named_table_rechecks;
static void route_cadence_event(unsigned k, uint64_t a, uint64_t b, uint64_t c) {
    (void)k; (void)a; (void)b; (void)c;
    assert(0);
}
static void rt_fatal(const char *message) { fputs(message, stderr); abort(); }
#include "group-watch.h"

enum { GROUP_ROWS = 12 };
static VkTextureTableCut cut;
static Tex entry;
static VkNativeImageHold owner;
static VkTextureTableViewHold holds_by_row[GROUP_ROWS + 1];

static ImageTableRegistration *registration(uint32_t row) {
    return row == 1 ? &cut.registration : &cut.extra[row - 2];
}

static void install(uint32_t id) {
    // The installed-cut row uses its own registration and view wrapper. Allocation custody is shared.
    named_address_detach(id);
    const ImageTableRegistration *record = registration(id);
    named_table.registrations[id] = record->handle.id;
    named_table.selection[id] = (VkTableSelection){entry.t.serial, &entry, VK_TABLE_SELECTION_NATIVE};
    named_table.authored[id] = named_table.resolved[id] = (RcSourceRange){1, gpu_address, 64};
    PL.image[id] = owner.image;
    holds_by_row[id] = (VkTextureTableViewHold){.native = &owner, .key = {0, owner.fact.generation}};
    named_table.holds[id] = &holds_by_row[id];
    if (!named_table.watch.nodes[id][0])
        named_table.watch.nodes[id][0] = fresh_deps_add(named_table.watch.ranges, id + 1, gpu_address, 64);
    fresh_deps_clean(named_table.watch.ranges, named_table.watch.nodes[id][0]);
    named_address_attach(id, &cut, 1);
}

static void setup(void) {
    memset(&named_table, 0, sizeof named_table);
    memset(&cut, 0, sizeof cut);
    topology_now = 4;
    gfx_counters.frames = 70;
    submit_epoch = 8;
    entry = (Tex){.t = {.mem = (void *)(uintptr_t)gpu_address, .L = {64}, .serial = 2,
                         .d = {.target = NVN_TEXTURE_TARGET_2D, .format = FORMAT_RGBA, .width = 4, .height = 4}},
        .pub = {.addr = gpu_address, .image = 98}, .uploaded = 1, .checked = submit_epoch, .named_table_selected = 1};
    make_key(&entry.t, &entry.key);
    exact_entry = address_head = &entry;
    owner = (VkNativeImageHold){.image = entry.pub.image};
    publish_native(&owner, 77);
    cut.current = cut.present = 1;
    cut.live = cut.published = UINT16_MAX;
    for (uint32_t id = 1; id <= GROUP_ROWS; ++id)
        *registration(id) = (ImageTableRegistration){.descriptor = entry.t, .handle = {100 + id}};
    named_table.cut = &cut;
    named_table.kinds = 1;
    named_table.watch = (TextureTableWatch){.ranges = fresh_deps_create_start_indexed(32, TABLE_REGION_SHIFT),
        .exact = 1, .address_affected = named_table_address_affected, .address_grouped = named_address_visit,
        .group_topology = topology_now, .group_authority = rc_registry_authority_epoch(rc_registry_runtime())};
    assert(named_table.watch.ranges);
    for (uint32_t id = 1; id <= GROUP_ROWS; ++id) install(id);
    assert(named_address_groups->groups[named_address_groups->members[1].group].clean == GROUP_ROWS);
}

static void teardown(void) {
    named_address_forget();
    assert(!named_address_groups);
    fresh_deps_destroy(named_table.watch.ranges);
    clear_native(owner.image);
}

static void differential(unsigned fault) {
    setup();
    entry.t.serial = 9;
    switch (fault) {
        case 1: entry.wr_fence = gfx_counters.frames + 1; break;
        case 2: refuse_effect = 1; break;
        case 3: publish_native(&owner, 78); break;
        case 4: entry.released = 1; break;
        case 5: entry.checked = submit_epoch - 1; break;
        case 6: named_table.watch.group_topology++; break;
        case 7: named_table.watch.group_authority++; break;
        case 8: named_table.watch.group_topology = 0; break;
        case 9: entry.up_retry = 1; break;
        case 10: owner.retired = 1; break;
        case 11: fresh_deps_mark(named_table.watch.ranges, named_table.watch.nodes[3][0]); break;
    }
    uint64_t serials[GROUP_ROWS + 1] = {0};
    uint32_t dirty = 0;
    VkTextureTableAddressBatch batch = {0};
    const uint64_t checked = entry.checked;
    for (uint32_t id = 1; id <= GROUP_ROWS; ++id) {
        VkTableSelection before = named_table.selection[id];
        uint64_t after = 0;
        if (fault == 11 && id == 3) dirty |= 1u << id;
        else if (!vk_texture_table_selection_unchanged_locked(&cut, id, named_table.registrations[id], before,
            named_table.resolved[id], owner.image, &holds_by_row[id], &batch, &after, NULL)) dirty |= 1u << id;
        serials[id] = after ? after : before.serial;
    }
    entry.checked = checked;
    const uint64_t callbacks = named_table_address_checks;
    const uint64_t avoided = named_address_group_work.avoided;
    texture_table_watch_address(gpu_address, &named_table.watch);
    uint32_t got_dirty = 0;
    for (uint32_t node = fresh_deps_first(named_table.watch.ranges); node;
        node = fresh_deps_next(named_table.watch.ranges, node)) got_dirty |= 1u << (fresh_deps_owner(named_table.watch.ranges, node) - 1);
    assert(got_dirty == dirty);
    for (uint32_t id = 1; id <= GROUP_ROWS; ++id)
        if (!(dirty & (1u << id))) assert(named_table_effective_selection(id).serial == serials[id]);
    if (!fault || fault == 11) {
        assert(named_table_address_checks == callbacks);
        assert(named_address_group_work.avoided == avoided + GROUP_ROWS - (fault == 11));
        // Force ordinary callbacks after a group proof. The fallback must consume the
        // shared serial and cannot perform the old serial-transition permission check.
        named_table.watch.group_topology = 0;
        const uint64_t checks = effect_checks;
        texture_table_watch_address(gpu_address, &named_table.watch);
        assert(effect_checks == checks);
        assert(named_table_address_checks == callbacks + GROUP_ROWS - (fault == 11));
    } else assert(named_table_address_checks == callbacks + GROUP_ROWS);
    teardown();
    refuse_effect = 0;
}

#if TEST_VIRTUAL_GROUPS
#include "virtual_group_runtime_cases.inc"
#endif

int main(void) {
    for (unsigned fault = 0; fault <= 11; ++fault) differential(fault);
    setup();
    entry.t.serial = 11;
    texture_table_watch_address(gpu_address, &named_table.watch);
    for (uint32_t id = 1; id < GROUP_ROWS; ++id) {
        named_address_detach(id);
        assert(named_table.selection[id].serial == 11);
        fresh_deps_remove(named_table.watch.ranges, named_table.watch.nodes[id][0]);
        named_table.watch.nodes[id][0] = 0;
        named_table.holds[id] = NULL;
    }
    uint64_t callbacks = named_table_address_checks;
    texture_table_watch_address(gpu_address, &named_table.watch);
    assert(named_table_address_checks == callbacks + 1);
    install(1);
    fresh_deps_mark_range(named_table.watch.ranges, gpu_address + 1, 3);
    assert(fresh_deps_dirty_count(named_table.watch.ranges) == 2);
    texture_table_watch_address(gpu_address, &named_table.watch);
    assert(named_table_address_checks == callbacks + 1);
    teardown();
#if TEST_VIRTUAL_GROUPS
    virtual_runtime_checks();
#endif
    puts("Production address groups matched row proof, lazy serial, range invalidation, custody and teardown.");
}
