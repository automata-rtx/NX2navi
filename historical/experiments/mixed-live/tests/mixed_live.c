#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct { uint64_t buffer, offset, range; } VkDescriptorBufferInfo;
typedef struct { uint64_t capture, addr, size, align; uint32_t region, reserved; } VkUsnapLease;
typedef struct { uint64_t lo, hi, off, dropped; } Reg;
typedef struct { uint64_t buf; unsigned refs; uint8_t bytes[128]; } Arena;
static Arena arenas[2] = {{.buf = 902}, {.buf = 541}};
static struct { int on, nreg; Reg reg[6]; uint64_t capture, hits; Arena *arena; } U;
static uint64_t epoch, mixed_snapshot_samples, mixed_snapshot_searches_saved;
static unsigned searches;
static int route_cadence_work_capture;
static uint64_t vk_exec_epoch(int future) { assert(future == 0); return epoch; }
/* SEARCH */
/* BASE_LOOKUP */
/* CANDIDATE_LOOKUP */

enum { NVN_STAGE_VS, NVN_STAGE_FS = 4, VK_MUSE_UBO = 10, VK_MCLS_SCRATCH, REGULAR_DEVICE_UNIFORM,
       REGULAR_BUFFER_UBO, REGULAR_BUFFER_SUBMIT_SNAPSHOT, REGULAR_STORAGE_ARENA };
typedef uint64_t RcRegistryPosition;
typedef int RcRegistry;
typedef struct { uint64_t addr, size; } p_bind_buf;
typedef struct {
    uint64_t regular_capture, regular_owner;
    Arena *regular_arena;
} CbRes;
typedef struct {
    uint64_t address, bytes, snapshot, native_owner, position;
    uint32_t role, provider, slot, storage_kind;
    VkDescriptorBufferInfo descriptor;
    Arena *storage;
} VkRegularBufferRead;
typedef struct VkExec VkExec;
typedef struct {
    const VkExec *regular_scope;
    RcRegistryPosition regular_position;
    unsigned regular_count, resolved_descriptor_binding;
    VkRegularBufferRead regular_reads[32];
    int mo_ovr_on, regular_graphics, sf_mvprev, mfb_stage;
    VkDescriptorBufferInfo mo_ovr[8][32];
    struct { uint8_t *c0[3]; } B;
    VkUsnapLease *prep_capture;
} DrawCtx;
struct VkExec {
    DrawCtx *dc;
    int prog;
    p_bind_buf ubo[8][18];
    struct { unsigned width; } tonemap_extent;
    CbRes owner;
};
typedef struct {
    VkUsnapLease lease;
    VkDescriptorBufferInfo descriptor;
    uint64_t at, owner, authority, ordered, mapping, protection, observed_bytes, scope;
} UboCaptureWitness;
static struct { uint64_t checks, allowed, checked_ns, raced; } ubo_capture_totals;
static struct { uint64_t frames; } gfx_counters;
static struct { uint64_t ubo_max, ubo_align; } LIM = {32, 16};

static unsigned scans, permissions, counts, records, inline_reads, live_reads, events_n;
static unsigned char events[512];
static int permission, capture_override, resolved_input, inline_enabled, drop_in_permissions;
static void event(unsigned char value) { assert(events_n < sizeof events); events[events_n++] = value; }
static int regular_scope_ready(const VkExec *ex) {
    return ex->dc->regular_graphics && ex->dc->regular_scope == ex && epoch &&
        ex->dc->regular_position == epoch && !ex->dc->mo_ovr_on && !ex->tonemap_extent.width;
}
static VkRegularBufferRead *regular_lookup(VkExec *ex, int role, uint32_t member, uint64_t address, uint64_t bytes) {
    ++scans;
    DrawCtx *cx = ex->dc;
    if (cx->regular_scope != ex || cx->regular_position != epoch) {
        cx->regular_count = 0;
        cx->regular_scope = ex;
        cx->regular_position = epoch;
    }
    for (unsigned i = 0; i < cx->regular_count; i++) {
        VkRegularBufferRead *read = &cx->regular_reads[i];
        if (read->role == (unsigned)role && read->slot == member && read->address == address && read->bytes == bytes)
            return read;
    }
    return NULL;
}
static int regular_room(const DrawCtx *cx) { return cx->regular_count < 32; }
static RcRegistryPosition vk_exec_resource_position(void) { return epoch; }
static unsigned ubo_capture_bucket(const VkUsnapLease *lease, RcRegistryPosition at) { return (lease != 0) + (at != 0); }
static RcRegistry *rc_registry_runtime(void) { static RcRegistry reg; return &reg; }
static uint64_t rc_registry_authority_epoch(RcRegistry *reg) { return 90u + (reg != NULL); }
static uint64_t rc_registry_ordered_epoch(RcRegistry *reg) { return 19u + (reg != NULL); }
static uint64_t kern_now_ns(void) { return 10; }
static void ubo_capture_report(uint64_t frames) { (void)frames; }
static uint64_t mem_mapping_serial(void) { return 1; }
static uint64_t mem_protection_serial(void) { return 2; }
static uint64_t vk_mem_dependency_serial(void) { return 3; }
static void ubo_capture_observe(unsigned bucket, const UboCaptureWitness *read, uint64_t elapsed) {
    assert(bucket < 128 && read->owner && elapsed == 0);
}
static int regular_permissions(uint64_t address, uint64_t bytes, RcRegistryPosition at, int check_operation) {
    assert(address && bytes && at == epoch && check_operation);
    if (drop_in_permissions) U.reg[0].dropped = epoch;
    ++permissions;
    event('P');
    return permission;
}
static CbRes *cb_res(VkExec *ex) { event('O'); return &ex->owner; }
static uint64_t regular_owner(CbRes *owner) { return owner->regular_owner = 42; }
static int vk_usnap_lease_valid(const VkUsnapLease *lease) {
    const Reg *region = &U.reg[lease->region];
    event('V');
    return U.on && lease->capture == U.capture && !(region->dropped && region->dropped <= epoch);
}
static void *vk_regular_snapshot_hold(const VkUsnapLease *lease, VkDescriptorBufferInfo descriptor) {
    event('H');
    if (!vk_usnap_lease_valid(lease) || descriptor.buffer != U.arena->buf || descriptor.range != lease->size)
        return NULL;
    U.arena->refs++;
    return U.arena;
}
/* BASE_SUBMIT */
/* CANDIDATE_SUBMIT */

static int c0_on(void) { return 0; }
static VkDescriptorBufferInfo zero_info(uint64_t n) { return (VkDescriptorBufferInfo){0, 0, n}; }
static VkDescriptorBufferInfo c0_info(VkExec *ex, int st) { (void)ex; (void)st; return zero_info(0); }
static void limits_init(void) { assert(0); }
static int effect_uniform_descriptor(VkExec *ex, int st, int slot, VkDescriptorBufferInfo *out) {
    (void)ex; (void)st; (void)slot;
    if (!capture_override) return 0;
    *out = (VkDescriptorBufferInfo){620, 32, 24};
    return 1;
}
static void effect_uniform_record(VkExec *ex, int st, int slot, VkDescriptorBufferInfo descriptor, const uint8_t *bytes) {
    (void)ex; (void)st; (void)slot;
    assert(bytes == U.arena->bytes + descriptor.offset);
    ++records;
    event('E');
}
static int find_stage(DrawCtx *cx, int prog, int st, const uint8_t **ctl, const uint8_t **code, uint32_t *len) {
    (void)cx; (void)prog; (void)st; (void)ctl; (void)code; (void)len;
    return 0;
}
static uint32_t ctl_c1(const uint8_t *ctl, uint32_t len) { (void)ctl; (void)len; return 0; }
static int ctl_nvn2(const uint8_t *ctl) { (void)ctl; return 0; }
static int bind_range(VkExec *ex, uint64_t addr, uint64_t size, uint64_t align, uint64_t max, int use,
                      int writable, uint32_t member, int role, VkDescriptorBufferInfo *out) {
    (void)ex; (void)addr; (void)align; (void)member;
    assert(use == VK_MUSE_UBO && !writable && role == REGULAR_DEVICE_UNIFORM);
    ++live_reads;
    event('L');
    *out = (VkDescriptorBufferInfo){361, 0, size < max ? size : max};
    return 1;
}
static int resolved_input_reuse(VkExec *ex, uint64_t addr, uint64_t size, uint64_t align, uint64_t max,
                                int kind, VkDescriptorBufferInfo *out) {
    (void)ex; (void)addr; (void)align; (void)max; (void)kind;
    if (!resolved_input) return 0;
    *out = (VkDescriptorBufferInfo){898, 0, size};
    event('R');
    return 1;
}
static int inline_uniform_input(VkExec *ex, unsigned member, uint64_t address, uint64_t size, uint64_t align,
                                VkDescriptorBufferInfo *out) {
    (void)ex; (void)member; (void)address; (void)align;
    if (!inline_enabled) return 0;
    ++inline_reads;
    event('I');
    *out = (VkDescriptorBufferInfo){741, 0, size};
    return 1;
}
static void count_use(DrawCtx *cx, int kind, int use, uint64_t n) {
    (void)cx; assert(kind == VK_MCLS_SCRATCH && use == VK_MUSE_UBO && n);
    ++counts;
    event('C');
}
static const uint8_t *vk_usnap_map(void) { return U.arena->bytes; }
/* BASE_UBO */
/* CANDIDATE_UBO */

typedef struct {
    VkDescriptorBufferInfo descriptor[24];
    VkUsnapLease lease[24];
    unsigned searches, scans, permissions, counts, records, inline_reads, live_reads, events_n, holds;
    unsigned char events[512];
} Result;

static Result exercise(int candidate) {
    Result result = {0};
    VkUsnapLease capture = {0}, seed;
    uint32_t hints[18] = {0};
    DrawCtx cx = {.regular_graphics = 1, .prep_capture = &capture};
    VkExec ex = {.dc = &cx};
    ex.ubo[0][0] = (p_bind_buf){0x1000, 32};
    ex.ubo[0][1] = (p_bind_buf){0x3000, 16};
    U.on = 1;
    U.capture = 44;
    U.arena = &arenas[0];
    U.nreg = 3;
    U.reg[0] = (Reg){0x1000, 0x1040, 0, 0};
    U.reg[1] = (Reg){0x2000, 0x2020, 48, 0};
    U.reg[2] = (Reg){0x3000, 0x3040, 80, 0};
    epoch = 1;
    VkDescriptorBufferInfo seed_descriptor;
    if (candidate) assert(vk_usnap_find_lease(0x1000, 16, 16, &seed_descriptor, &seed));
    else assert(base_find(0x1000, 16, 16, &seed_descriptor, &seed));
    arenas[0].refs = arenas[1].refs = 0;
    searches = scans = permissions = counts = records = inline_reads = live_reads = events_n = 0;
    permission = inline_enabled = 1;
    capture_override = resolved_input = drop_in_permissions = 0;
    unsigned i = 0;
#define DRAW(slot) do { \
    capture = (VkUsnapLease){0}; \
    result.descriptor[i] = candidate ? ubo_info_with_hint(&ex, 0, slot, &hints[slot - 3]) \
                                     : base_ubo_info(&ex, 0, slot); \
    result.lease[i++] = capture; \
} while (0)
    for (; epoch <= 4; epoch++) { DRAW(3); DRAW(4); }
    DRAW(3);
    DRAW(3); // Same operation receipt: use it with no additional permission or effect capture.
    U.reg[0].dropped = epoch + 1;
    DRAW(4); // Nonoverlapping sibling still captured.
    ++epoch;
    DRAW(3); // Earlier writer drops the captured extent, given an inline fallback.
    inline_enabled = 0;
    DRAW(3); // Missing inline fallback resolves live.
    ++epoch;
    capture_override = 1;
    DRAW(4);
    capture_override = 0;
    resolved_input = 1;
    DRAW(4);
    resolved_input = 0;
    U.capture++;
    U.arena = &arenas[1];
    U.reg[0].dropped = 0;
    U.reg[2].off = 64;
    ++epoch;
    DRAW(4); // Wrong owner capture still denies issue custody, but finds the current descriptor.
    ex.owner = (CbRes){0};
    drop_in_permissions = 1;
    DRAW(3); // Drop between descriptor lookup and owner retain must refuse the receipt.
    drop_in_permissions = 0;
    ++epoch;
    U.reg[0].dropped = 0;
    permission = 0;
    DRAW(3); // A current capture still cannot authorize an earlier/overlapping ordered producer.
    permission = 1;
    U.on = 0;
    DRAW(3);
    U.on = 1;
    ex.ubo[0][1] = (p_bind_buf){0x3038, 16};
    DRAW(4); // Same region hint cannot ignore the end bound.
    ex.ubo[0][1] = (p_bind_buf){0x3002, 16};
    DRAW(4); // Same region hint cannot ignore alignment.
    ex.ubo[0][1] = (p_bind_buf){UINT64_MAX - 7, 16};
    DRAW(4); // Cannot overflow the range.
    ex.ubo[0][1] = (p_bind_buf){0x2000, 16};
    DRAW(4); // Remapped slot must lookup the new region and exact arena.
    assert(i <= 24);
#undef DRAW
    result.searches = searches;
    result.scans = scans;
    result.permissions = permissions;
    result.counts = counts;
    result.records = records;
    result.inline_reads = inline_reads;
    result.live_reads = live_reads;
    result.events_n = events_n;
    result.holds = arenas[0].refs + arenas[1].refs;
    memcpy(result.events, events, events_n);
    return result;
}

int main(void) {
    Result old = exercise(0), candidate = exercise(1);
    assert(!memcmp(old.descriptor, candidate.descriptor, sizeof old.descriptor));
    assert(!memcmp(old.lease, candidate.lease, sizeof old.lease));
    assert(old.permissions == candidate.permissions && old.counts == candidate.counts &&
           old.records == candidate.records && old.inline_reads == candidate.inline_reads &&
           old.live_reads == candidate.live_reads && old.holds == candidate.holds);
    assert(old.events_n == candidate.events_n && !memcmp(old.events, candidate.events, old.events_n));
    assert(old.searches > candidate.searches && old.scans > candidate.scans);
    printf("Mixed UBO differential passed. Binary searches %u -> %u, same-op scans %u -> %u, "
           "%u ordered permission checks and %u snapshot effects preserved.\n",
           old.searches, candidate.searches, old.scans, candidate.scans, candidate.permissions, candidate.records);
    return 0;
}
