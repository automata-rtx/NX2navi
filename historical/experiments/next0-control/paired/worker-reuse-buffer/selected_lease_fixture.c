#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>

typedef struct { uint64_t lo, hi, off, dropped; } Reg;
typedef struct { uint64_t capture, addr, size, align; uint32_t region, pad; } VkUsnapLease;
typedef struct { uint64_t buffer, offset, range; } VkDescriptorBufferInfo;
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef enum { REGULAR_BUFFER_UBO, REGULAR_BUFFER_SUBMIT_SNAPSHOT, REGULAR_STORAGE_ARENA } Key;
typedef struct {
    RcRegistryPosition position;
    uint64_t address, bytes, snapshot, native_owner;
    VkDescriptorBufferInfo descriptor;
    Key role, provider;
    uint32_t slot;
    void *storage;
    Key storage_kind;
} VkRegularBufferRead;
typedef struct { unsigned regular_count; VkRegularBufferRead regular_reads[4]; } DrawCtx;
typedef struct { void *regular_arena; uint64_t regular_capture; } CbRes;
typedef struct { DrawCtx *dc; CbRes *cb; } VkExec;
typedef struct { unsigned checks, allowed, checked_ns, raced; } CaptureTotals;
typedef struct {
    VkUsnapLease lease;
    VkDescriptorBufferInfo descriptor;
    RcRegistryPosition at;
    uint64_t owner, authority, ordered, mapping, protection, observed_bytes, scope;
} UboCaptureWitness;
typedef void RcRegistry;

static int route_cadence_work_capture;
static CaptureTotals ubo_capture_totals;
static struct { uint64_t frames; } gfx_counters;
static struct { int on, reuse_selection, nreg; uint64_t capture; Reg *reg; } U;
static uint64_t epoch;
static int allow, drop_during_permission;
static unsigned permissions, holds;
static uint64_t vk_exec_epoch(int write) { (void)write; return epoch; }
static int regular_scope_ready(VkExec *ex) { return ex && ex->cb; }
static int regular_room(DrawCtx *dc) { return dc->regular_count < 4; }
static int regular_lookup(VkExec *ex, Key role, uint32_t slot, uint64_t addr, uint64_t size) {
    DrawCtx *dc = ex->dc;
    for (unsigned i = 0; i < dc->regular_count; ++i) {
        VkRegularBufferRead *read = &dc->regular_reads[i];
        if (read->role == role && read->slot == slot && read->address == addr && read->bytes == size) return 1;
    }
    return 0;
}
static RcRegistryPosition vk_exec_resource_position(void) { return (RcRegistryPosition){32, 15}; }
static unsigned ubo_capture_bucket(const VkUsnapLease *lease, RcRegistryPosition at) { (void)lease; (void)at; return 128; }
static RcRegistry *rc_registry_runtime(void) { return NULL; }
static uint64_t rc_registry_authority_epoch(RcRegistry *registry) { (void)registry; return 0; }
static uint64_t rc_registry_ordered_epoch(RcRegistry *registry) { (void)registry; return 0; }
static uint64_t kern_now_ns(void) { return 0; }
static int regular_permissions(uint64_t addr, uint64_t size, RcRegistryPosition at, int check_operation) {
    assert(addr && size && at.ordinal == 15 && check_operation);
    ++permissions;
    if (drop_during_permission) U.reg[0].dropped = epoch;
    return allow;
}
static void ubo_capture_report(uint64_t frame) { (void)frame; }
static CbRes *cb_res(VkExec *ex) { return ex->cb; }
static uint64_t regular_owner(CbRes *owner) { assert(owner->regular_arena); return 55; }
static uint64_t mem_mapping_serial(void) { return 0; }
static uint64_t mem_protection_serial(void) { return 0; }
static uint64_t vk_mem_dependency_serial(void) { return 0; }
static void ubo_capture_observe(unsigned k, const UboCaptureWitness *w, uint64_t t) { (void)k; (void)w; (void)t; }

/* VALIDATORS */

static void *vk_regular_snapshot_hold(const VkUsnapLease *lease, VkDescriptorBufferInfo descriptor) {
    ++holds;
    if (!vk_usnap_lease_valid(lease) || descriptor.buffer != 32 || descriptor.range != lease->size ||
        descriptor.offset != U.reg[lease->region].off + lease->addr - U.reg[lease->region].lo) return NULL;
    return &U;
}

/* BINDERS */

static Reg sample = {4096, 8192, 0, 0};

typedef struct {
    unsigned reads, hold_calls, permission_calls;
    CbRes cb;
    VkRegularBufferRead read;
} Result;

static Result run(int candidate, int live_lookup, int already_held, uint64_t dropped,
                  uint64_t selected_capture, uint64_t owner_capture, uint64_t bytes,
                  uint64_t align, int allowed, int concurrent_drop) {
    DrawCtx dc = {0};
    CbRes cb = {already_held ? &U : NULL, owner_capture};
    VkExec ex = {&dc, &cb};
    VkUsnapLease lease = {8, 4352, bytes, align, 0, 0};
    VkDescriptorBufferInfo desc = {32, 256, bytes};
    sample.dropped = dropped;
    U.capture = selected_capture;
    U.reg = &sample;
    U.nreg = 1;
    U.on = selected_capture != 0;
    U.reuse_selection = 1;
    epoch = 17;
    allow = allowed;
    drop_during_permission = concurrent_drop;
    holds = permissions = 0;
    if (candidate) regular_submit_snapshot(&ex, 1, 4, &lease, desc, live_lookup);
    else original_submit_snapshot(&ex, 1, 4, &lease, desc, live_lookup);
    return (Result){dc.regular_count, holds, permissions, cb, dc.regular_reads[0]};
}

static void sentence(Result a, Result b) {
    assert(a.reads == b.reads && a.hold_calls == b.hold_calls && a.permission_calls == b.permission_calls);
    assert(a.cb.regular_arena == b.cb.regular_arena && a.cb.regular_capture == b.cb.regular_capture);
    assert(a.read.native_owner == b.read.native_owner && a.read.slot == b.read.slot && a.read.bytes == b.read.bytes);
    assert(!memcmp(&a.read.descriptor, &b.read.descriptor, sizeof a.read.descriptor));
    assert(a.read.position.ordinal == b.read.position.ordinal && a.read.snapshot == b.read.snapshot);
}

static void differential(void) {
    for (uint64_t drops = 15; drops <= 19; ++drops)
        for (int retained = 0; retained <= 1; ++retained)
            for (int permitted = 0; permitted <= 1; ++permitted)
                for (int during = 0; during <= 1; ++during)
                    for (uint64_t capture = 7; capture <= 9; ++capture)
                        for (uint64_t owner = 7; owner <= 9; ++owner)
                            sentence(run(0, 1, retained, drops, capture, owner, 64, 256, permitted, during),
                                     run(1, 1, retained, drops, capture, owner, 64, 256, permitted, during));
    // Old saved/malformed leases never use the fresh selector entry point.
    sentence(run(0, 0, 1, 0, 8, 8, 65536, 256, 1, 0), run(1, 0, 1, 0, 8, 8, 65536, 256, 1, 0));
    sentence(run(0, 0, 1, 0, 8, 8, 32, 511, 1, 0), run(1, 0, 1, 0, 8, 8, 32, 511, 1, 0));
    assert(!run(1, 0, 1, 0, 8, 8, 32, 511, 1, 0).reads);
    assert(!run(1, 1, 1, 0, 8, 8, 32, 256, 1, 1).reads);
    assert(run(1, 1, 1, 18, 8, 8, 32, 256, 1, 0).reads == 1);
}

static volatile uint64_t sink;
static double time_validator(int fast) {
    LARGE_INTEGER begin, end, frequency;
    int sum = 0;
    Reg region = {4096, 8192, 0, 0};
    U.reg = &region;
    U.nreg = 1;
    U.capture = 8;
    U.on = 1;
    U.reuse_selection = 1;
    epoch = 17;
    volatile uint64_t dynamic_align = 256;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&begin);
    for (int i = 0; i < 3000000; ++i) {
        VkUsnapLease lease = {8, 4096 + (i & 7) * 256, 32, dynamic_align, 0, 0};
        sum += fast ? vk_usnap_selected_lease_current(&lease) : vk_usnap_lease_valid(&lease);
    }
    QueryPerformanceCounter(&end);
    sink += sum;
    return (end.QuadPart - begin.QuadPart) * 1e9 / frequency.QuadPart / 3000000;
}

int main(int argc, char **argv) {
    differential();
    if (argc > 1 && !strcmp(argv[1], "--check")) return 0;
    for (int i = 0; i < 7; ++i) {
        double original, changed;
        if (i & 1) { changed = time_validator(1); original = time_validator(0); }
        else { original = time_validator(0); changed = time_validator(1); }
        printf("%.3f %.3f\n", original, changed);
    }
}
