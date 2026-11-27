#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { MAX_DESC = 32, VK_C0_BYTES = 0x800, GFX_STAGE_VS, GFX_STAGE_FS, GFX_RES_UBO, GFX_RES_SSBO };
enum { VK_PIPELINE_BIND_POINT_GRAPHICS = 1, RC_REGISTRY_OK = 1 };
#define VK_WHOLE_SIZE UINT64_MAX

typedef uint64_t VkCommandBuffer, VkPipeline;
typedef struct { uint64_t buffer, offset, range; } VkDescriptorBufferInfo;
typedef union { VkDescriptorBufferInfo buffer; } VkDescSlot;
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { uint64_t backing, address, bytes; } RcSourceRange;
typedef struct { uint64_t capture, addr, size; } VkUsnapLease;
typedef int RcRegistry;
typedef struct { int unused; } prog_t;
typedef struct { unsigned set, binding, flags, ptr; int slot; } GfxShaderRes;
typedef struct { unsigned kind, stage, count, set, binding; const GfxShaderRes *res; } VkPipeBinding;
typedef struct {
    unsigned pool, bind_point, n_bindings;
    const VkPipeBinding *bindings;
} VkPipeInfo;
typedef struct { uint64_t addr, size; } p_bind_buf;
typedef struct { uint64_t fence, regular_owner; } CbRes;
typedef struct { uint64_t buffer, size; uint8_t *map; } ScratchUse;

typedef enum { REGULAR_BUFFER_UBO, REGULAR_BUFFER_SSBO } VkRegularBufferRole;
enum { REGULAR_STORAGE_SCRATCH = 1, REGULAR_BUFFER_RAW_CAPTURE, REGULAR_BUFFER_PACKED_CAPTURE,
       REGULAR_STORAGE_NATIVE_MIRROR, REGULAR_STORAGE_NATIVE_POOL };
typedef enum { REGULAR_DEVICE_UNIFORM, REGULAR_DEVICE_READONLY_STORAGE } VkRegularDeviceRole;
typedef struct {
    RcRegistryPosition at;
    VkDescriptorBufferInfo descriptor;
    uint64_t address;
    unsigned storage_kind;
    int ordered_result;
} VkRegularDeviceRead;
#include "vk_mirror_word_trace.h"
typedef struct {
    VkRegularDeviceRole role;
    unsigned set, binding;
    VkRegularDeviceRead read;
} ResolvedBufferInput;
typedef struct {
    RcRegistryPosition position;
    uint32_t resolved_count;
    const ResolvedBufferInput *resolved;
} EffectDeclaration;
typedef struct {
    VkRegularBufferRole role;
    unsigned storage_kind, provider;
    uint64_t native_owner, address;
    RcRegistryPosition position;
    const void *storage;
    VkDescriptorBufferInfo descriptor;
} VkRegularBufferRead;

typedef struct VkExec VkExec;
typedef struct {
    struct {
        VkPipeline pipe[1];
        uint64_t c0_buf[2], c0_off[2];
        int c0_valid[2];
        uint8_t c0[2][VK_C0_BYTES];
    } B;
    int mo_ovr_on, sf_mvprev, mfb_stage;
    CbRes *res;
    const VkExec *regular_scope;
    RcRegistryPosition regular_position;
    unsigned regular_count;
    VkRegularBufferRead regular_reads[2];
} DrawCtx;
struct VkExec {
    VkCommandBuffer cb;
    uint64_t fence;
    const prog_t *prog;
    DrawCtx *dc;
    struct { unsigned width; } tonemap_extent;
    p_bind_buf ubo[2][18], ssbo[2][16];
};
typedef struct {
    int immutable, written;
    uint64_t addr;
    VkDescriptorBufferInfo descriptor;
    const uint8_t *bytes;
} EffectStorageCapture;
typedef struct {
    const VkExec *ex;
    RcRegistryPosition read_position;
    int c0_ready;
    unsigned uniforms;
    VkDescriptorBufferInfo uniform[1];
    uint8_t c0[VK_C0_BYTES];
    const EffectStorageCapture *storage;
} EffectInputCapture;
typedef struct { const char *kind; uint64_t topology; } VkPoolImageBufferOrigin;

static struct { uint64_t ubo_max, ubo_align; } LIM = {128, 4};
static struct { uint64_t sbuf_align; } vk_caps = {16};
static struct { uint64_t zbuf; } Z = {1};
static RcRegistryPosition position = {5, 10};
static EffectDeclaration effect = {{5, 11}};
static EffectInputCapture *capture;
static RcRegistry registry;
static uint64_t authority = 7, mapping = 8, protection = 9, topology = 10;
static uint64_t expect_raw_base, last_ordered_address;
static int ordered = 1, operation_allows = 1, frozen = 1, holds, mirror, changed_during_raw;
static int leases_live = 1, changed_during_snapshot;
static uint8_t arena[256];
static unsigned producer_probes, producer_at_draw = VK_MIRROR_WORD_PENDING;

static const EffectDeclaration *effect_for_program(VkExec *ex) { return &effect; }
static RcRegistryPosition vk_exec_resource_position(void) { return position; }
static RcRegistry *rc_registry_runtime(void) { return &registry; }
static uint64_t rc_registry_authority_epoch(RcRegistry *r) { return authority; }
static int rc_registry_position_valid(RcRegistryPosition a) { return a.scene && a.ordinal; }
static int rc_registry_position_compare(RcRegistryPosition a, RcRegistryPosition b) {
    return a.scene != b.scene || a.ordinal != b.ordinal;
}
static int nvn_stage_of(unsigned stage) { return stage == GFX_STAGE_FS; }
static int vk_usnap_lease_valid(const VkUsnapLease *lease) { return leases_live && lease->capture == 1; }
static int vk_usnap_find_lease(uint64_t addr, uint64_t extent, uint64_t align, VkDescriptorBufferInfo *info,
                              VkUsnapLease *lease) {
    if (addr != 0x400 || extent != 128 || align != 4) return 0;
    *info = (VkDescriptorBufferInfo){11, 12, extent};
    *lease = (VkUsnapLease){1, addr, extent};
    return 1;
}
static const uint8_t *vk_usnap_map(void) {
    if (changed_during_snapshot) leases_live = 0;
    return arena;
}
static uint64_t mem_mapping_serial(void) { return mapping; }
static uint64_t mem_protection_serial(void) { return protection; }
static uint64_t vk_native_effect_topology(void) { return topology; }
static int vk_exec_effects_read_allowed(uint64_t address, uint64_t bytes) { return operation_allows; }
static int rc_registry_read_range_at(RcRegistry *r, RcSourceRange range, RcRegistryPosition at) {
    assert(r == &registry && !rc_registry_position_compare(at, position) && range.backing == 1 && range.bytes == 4);
    last_ordered_address = range.address;
    return ordered ? RC_REGISTRY_OK : 0;
}
static int pool_domain_same_buffer(VkDescriptorBufferInfo a, VkDescriptorBufferInfo b) {
    return a.buffer == b.buffer && a.offset == b.offset && a.range == b.range;
}
static EffectInputCapture *effect_active_capture(VkExec *ex, int stage) { return capture; }
static const EffectStorageCapture *effect_storage_find(EffectInputCapture *c, unsigned set, unsigned binding) {
    return set == 0 && binding == 18 ? c->storage : NULL;
}
static int ubo_ptr_res(const GfxShaderRes *r) { return 0; }
static int ssbo_slot(const GfxShaderRes *r, int stage, int *ubo) { *ubo = 0; return r->slot; }
static VkPoolImageBufferOrigin vk_pool_image_buffer_origin(uint64_t base, VkDescriptorBufferInfo descriptor) {
    if (base != expect_raw_base || descriptor.buffer != 22 || descriptor.offset != 32)
        return (VkPoolImageBufferOrigin){"unmatched", topology};
    return (VkPoolImageBufferOrigin){mirror ? "device-mirror" : "raw-import", topology};
}
static int mem_read_hold(uint64_t address, uint64_t bytes) { assert(bytes == 4 && !holds); return ++holds; }
static int mem_frozen_stable(uint64_t address) { assert(holds); return frozen; }
static int mem_mapping_range_unchanged(uint64_t address, uint64_t size, uint64_t before) {
    if (changed_during_raw) mapping++;
    return before == mapping;
}
static int mem_protection_range_unchanged(uint64_t address, uint64_t size, uint64_t before) {
    return before == protection;
}
static void mem_read_release(void) { assert(holds); --holds; }

VkMirrorWordTrace vk_mem_mirror_word_trace(const VkRegularDeviceRead *read, VkDescriptorBufferInfo selected,
                                          uint64_t byte_offset) {
    assert(read->address == expect_raw_base && pool_domain_same_buffer(read->descriptor, selected));
    assert(read->storage_kind == REGULAR_STORAGE_NATIVE_MIRROR && byte_offset == 4 && !holds);
    assert(!rc_registry_position_compare(read->at, position));
    producer_probes++;
    return (VkMirrorWordTrace){.interval_id = 99, .ticket = producer_probes, .status = (uint8_t)producer_at_draw,
                               .source = VK_MIRROR_WORD_COPY_IMPORT, .outcome = VK_MIRROR_WORD_HANDED};
}

#include "vk_finite_handle_source.inc"

int main(void) {
    enum { SENTINEL = 0x1207, EXPECTED = 0x78563412 };
    const prog_t program = {0};
    DrawCtx draw = {.B = {.pipe = {2}, .c0_buf = {0, 8}, .c0_off = {0, 64}, .c0_valid = {0, 1}}};
    VkExec ex = {.cb = 3, .fence = 5, .prog = &program, .dc = &draw};
    ex.ubo[1][1] = (p_bind_buf){0x400, 256};
    _Alignas(16) uint8_t raw[64] = {0};
    expect_raw_base = (uintptr_t)raw;
    ex.ssbo[1][0] = (p_bind_buf){(uintptr_t)raw + 4, 60};
    const unsigned char bytes[] = {0x12, 0x34, 0x56, 0x78};
    memcpy(draw.B.c0[1] + 0x540, bytes, 4);
    memcpy(arena + 12 + 124, bytes, 4);
    memcpy(raw + 4, bytes, 4);
    GfxShaderRes c0 = {.binding = 26, .slot = 0}, ubo = {.binding = 24, .slot = 4};
    GfxShaderRes ssbo = {.binding = 18, .slot = 0}, other = {.binding = 18};
    const VkPipeBinding bindings[] = {
        {GFX_RES_SSBO, GFX_STAGE_VS, 2, 0, 18, &other},
        {GFX_RES_UBO, GFX_STAGE_FS, 1, 1, 34, &c0},
        {GFX_RES_UBO, GFX_STAGE_FS, 1, 1, 32, &ubo},
        {GFX_RES_SSBO, GFX_STAGE_FS, 1, 1, 19, &ssbo},
    };
    VkDescSlot packed[] = {{{0}}, {{0}}, {{8, 64, VK_C0_BYTES}}, {{11, 12, 128}}, {{22, 32, 64}}};
    VkPipeInfo info = {1, VK_PIPELINE_BIND_POINT_GRAPHICS, sizeof bindings / sizeof *bindings, bindings};
    FiniteHandleSource s;
    uint32_t word = SENTINEL;
#define BEGIN() assert(finite_handle_source_begin(&s, &ex, &info, packed, 5, GFX_STAGE_FS))
#define WORD(kind, binding, off) finite_handle_source_word(&s, kind, 0, binding, off, &word)
#define REFUSE(kind, binding, off, reason) do { \
    word = SENTINEL; \
    assert(!WORD(kind, binding, off) && word == SENTINEL && s.refusal == reason); \
    assert(!finite_handle_source_current(&s) && !holds); \
} while (0)
    BEGIN();
    assert(WORD(FINITE_HANDLE_UBO, 26, 0x540) && word == EXPECTED);
    assert(WORD(FINITE_HANDLE_UBO, 24, 124) && word == EXPECTED && last_ordered_address == 0x47c);
    assert(WORD(FINITE_HANDLE_SSBO, 18, 4) && word == EXPECTED && last_ordered_address == expect_raw_base + 4);
    assert(s.evidence.guest_slot == 0 && s.evidence.backing == FH_BACKING_RAW_IMPORT && s.evidence.gate == FH_GATE_OPEN);
    assert(finite_handle_source_current(&s) && !holds);
    leases_live = 0;
    assert(!finite_handle_source_current(&s));
    leases_live = 1;
    topology++;
    assert(!finite_handle_source_current(&s));
    BEGIN();
    REFUSE(FINITE_HANDLE_UBO, 24, 128, FINITE_HANDLE_OUTSIDE);
    BEGIN();
    REFUSE(FINITE_HANDLE_UBO, 24, UINT64_MAX, FINITE_HANDLE_OUTSIDE);
    BEGIN();
    REFUSE(FINITE_HANDLE_UBO, 24, 125, FINITE_HANDLE_OUTSIDE);
    BEGIN();
    REFUSE(FINITE_HANDLE_UBO, 32, 124, FINITE_HANDLE_BINDING_MISSING); // Native binding is not the shader's binding.
    BEGIN();
    assert(!finite_handle_source_word(&s, FINITE_HANDLE_UBO, 1, 24, 124, &word));
    assert(s.refusal == FINITE_HANDLE_BINDING_MISSING);
    info.n_bindings--;
    BEGIN();
    REFUSE(FINITE_HANDLE_UBO, 24, 124, FINITE_HANDLE_BINDING_MISSING);
    info.n_bindings++;
    packed[3].buffer.buffer = 12;
    BEGIN();
    REFUSE(FINITE_HANDLE_UBO, 24, 124, FINITE_HANDLE_NON_HOST);
    assert(s.evidence.guest_slot == 1 && s.evidence.backing == FH_BACKING_UNMATCHED);
    ex.ubo[1][1] = (p_bind_buf){expect_raw_base, 64};
    packed[3].buffer = packed[4].buffer;
    BEGIN();
    assert(WORD(FINITE_HANDLE_UBO, 24, 4) && word == EXPECTED && last_ordered_address == expect_raw_base + 4);
    assert(s.evidence.guest_slot == 1 && s.evidence.backing == FH_BACKING_RAW_IMPORT);
    operation_allows = 0;
    BEGIN();
    REFUSE(FINITE_HANDLE_UBO, 24, 4, FINITE_HANDLE_UNORDERED);
    assert(s.evidence.gate == FH_GATE_CURRENT_WRITE);
    operation_allows = 1;
    frozen = 0;
    BEGIN();
    REFUSE(FINITE_HANDLE_UBO, 24, 4, FINITE_HANDLE_NOT_FROZEN);
    frozen = 1;
    ex.ubo[1][1] = (p_bind_buf){0x400, 256};
    packed[3].buffer = (VkDescriptorBufferInfo){11, 12, 128};
    packed[3].buffer.buffer = 11;
    changed_during_snapshot = 1;
    BEGIN();
    REFUSE(FINITE_HANDLE_UBO, 24, 124, FINITE_HANDLE_LEASE_STALE);
    leases_live = 1;
    changed_during_snapshot = 0;
    ordered = 0;
    BEGIN();
    REFUSE(FINITE_HANDLE_UBO, 24, 124, FINITE_HANDLE_UNORDERED);
    BEGIN();
    REFUSE(FINITE_HANDLE_SSBO, 18, 4, FINITE_HANDLE_UNORDERED);
    ordered = 1;
    operation_allows = 0;
    BEGIN();
    REFUSE(FINITE_HANDLE_SSBO, 18, 4, FINITE_HANDLE_UNORDERED);
    operation_allows = 1;
    mirror = 1;
    ResolvedBufferInput resolved = {.role = REGULAR_DEVICE_READONLY_STORAGE, .set = 1, .binding = 18,
        .read = {.at = position, .descriptor = packed[4].buffer, .storage_kind = REGULAR_STORAGE_NATIVE_MIRROR,
                 .address = expect_raw_base, .ordered_result = 1}};
    effect.resolved = &resolved;
    effect.resolved_count = 1;
    BEGIN();
    REFUSE(FINITE_HANDLE_SSBO, 18, 4, FINITE_HANDLE_NON_HOST);
    assert(s.evidence.backing == FH_BACKING_DEVICE_MIRROR && s.evidence.carrier == FH_CARRIER_ORDERED_RESULT &&
           s.evidence.gate == FH_GATE_OPEN);
    assert(producer_probes == 1 && s.evidence.mirror.interval_id == 99 &&
           s.evidence.mirror.status == VK_MIRROR_WORD_PENDING);
    producer_at_draw = VK_MIRROR_WORD_READY;
    BEGIN();
    REFUSE(FINITE_HANDLE_SSBO, 18, 4, FINITE_HANDLE_NON_HOST);
    assert(producer_probes == 2 && s.evidence.mirror.status == VK_MIRROR_WORD_READY);
    resolved.read.address += 4;
    BEGIN();
    REFUSE(FINITE_HANDLE_SSBO, 18, 4, FINITE_HANDLE_NON_HOST);
    assert(producer_probes == 2 && !s.evidence.mirror.ticket);
    resolved.read.address = expect_raw_base;
    resolved.read.descriptor.offset += 4;
    BEGIN();
    REFUSE(FINITE_HANDLE_SSBO, 18, 4, FINITE_HANDLE_NON_HOST);
    assert(producer_probes == 2 && !s.evidence.mirror.ticket);
    resolved.read.descriptor = packed[4].buffer;
    ordered = 0;
    BEGIN();
    REFUSE(FINITE_HANDLE_SSBO, 18, 4, FINITE_HANDLE_NON_HOST);
    assert(s.evidence.gate == FH_GATE_ORDERED_PRODUCER_OR_UNSEALED);
    assert(!WORD(FINITE_HANDLE_UBO, 26, 0x540) && s.evidence.kind == FINITE_HANDLE_SSBO);
    assert(producer_probes == 3);
    ordered = 1;
    effect.resolved_count = 0;
    mirror = 0;
    frozen = 0;
    BEGIN();
    REFUSE(FINITE_HANDLE_SSBO, 18, 4, FINITE_HANDLE_NOT_FROZEN);
    frozen = 1;
    changed_during_raw = 1;
    BEGIN();
    REFUSE(FINITE_HANDLE_SSBO, 18, 4, FINITE_HANDLE_NOT_FROZEN);
    changed_during_raw = 0;
    ssbo.flags = 1;
    BEGIN();
    REFUSE(FINITE_HANDLE_SSBO, 18, 4, FINITE_HANDLE_BINDING_MISSING);
    ssbo.flags = 0;
    ssbo.ptr = 1;
    BEGIN();
    REFUSE(FINITE_HANDLE_SSBO, 18, 4, FINITE_HANDLE_NO_SOURCE);

    EffectStorageCapture storage = {.immutable = 1, .addr = expect_raw_base, .descriptor = packed[4].buffer,
                                    .bytes = raw};
    EffectInputCapture active = {.ex = &ex, .read_position = position, .storage = &storage};
    capture = &active;
    BEGIN();
    assert(WORD(FINITE_HANDLE_SSBO, 18, 4) && word == EXPECTED);
    storage.written = 1;
    BEGIN();
    REFUSE(FINITE_HANDLE_SSBO, 18, 4, FINITE_HANDLE_NO_SOURCE);
    capture = NULL;
    ssbo.ptr = 0;
    CbRes owner = {.fence = 5, .regular_owner = 6};
    draw.res = &owner;
    draw.regular_scope = &ex;
    draw.regular_position = position;
    draw.regular_count = 1;
    packed[4].buffer = (VkDescriptorBufferInfo){44, 16, 64};
    ScratchUse scratch = {.buffer = 44, .size = sizeof arena, .map = arena};
    memcpy(arena + 16 + 4, bytes, 4);
    draw.regular_reads[0] = (VkRegularBufferRead){.role = REGULAR_BUFFER_SSBO, .storage_kind = REGULAR_STORAGE_SCRATCH,
        .provider = REGULAR_BUFFER_RAW_CAPTURE, .native_owner = 6, .address = expect_raw_base, .position = position,
        .storage = &scratch, .descriptor = packed[4].buffer};
    BEGIN();
    assert(WORD(FINITE_HANDLE_SSBO, 18, 4) && word == EXPECTED);
    ex.cb++;
    assert(!finite_handle_source_current(&s));
    owner.regular_owner++;
    BEGIN();
    REFUSE(FINITE_HANDLE_SSBO, 18, 4, FINITE_HANDLE_NON_HOST);
    BEGIN();
    authority++;
    REFUSE(FINITE_HANDLE_UBO, 26, 0x540, FINITE_HANDLE_SCOPE_CHANGED);
    assert(!holds);
    puts("Mirror producer receipts preserve the original host-byte refusal");
}
