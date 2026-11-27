#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t VkBuffer;
typedef enum { REGULAR_STORAGE_NATIVE_POOL, REGULAR_STORAGE_NATIVE_MIRROR, REGULAR_STORAGE_NATIVE_IMPORT } VkRegularBufferStorage;
enum { POOL_IMPORT, POOL_PHYS, POOL_VIRT, MS_ON };
enum { RC_REGISTRY_OK, RC_REGISTRY_BLOCKED };
typedef struct { uint64_t backing, offset, size; } RcSourceRange;
typedef struct { uint64_t address, mapping; RcSourceRange range; } RcInterval;
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { VkBuffer buffer; uint64_t offset, range; } VkDescriptorBufferInfo;
typedef struct {
    void *owner;
    VkRegularBufferStorage storage_kind;
    VkDescriptorBufferInfo descriptor;
    uint64_t address, allocation, incarnation;
    RcInterval interval;
    RcRegistryPosition at;
    int ordered_result, initialized;
} VkRegularDeviceRead;
typedef struct { uint64_t allocation, incarnation, offset; } RcRegistryBufferLocation;
typedef struct { RcInterval interval; RcRegistryBufferLocation native; } RcRegistryBufferSpan;
typedef struct {
    unsigned refs, kind, mstate, acc_sub, smap;
    uint64_t import_lo, import_hi, mirror_incarnation, native_publication, size;
    VkBuffer mbuf, buf;
    void *alloc, *mem;
} PoolRec;
typedef struct { VkBuffer buffer; uint64_t offset, avail; void *pool, *alloc; } VkMemSpan;
typedef struct { PoolRec *buf; } pidx_ent;
static unsigned pool_index, pool_lock, reads, projections, references;
static unsigned msub = 12;
static int record_trace, world_trace, resolved_trace, mirror_trace, authoritative = 1;
static pidx_ent installed;
static void plat_mutex_lock_shared(void *lock) { (void)lock; }
static void plat_mutex_unlock_shared(void *lock) { (void)lock; }
static const pidx_ent *pidx_find(void *idx, uint64_t address, uint64_t bytes) {
    assert(idx == &pool_index);
    (void)address; (void)bytes;
    reads++;
    return installed.buf ? &installed : NULL;
}
static int rc_registry_position_valid(RcRegistryPosition pos) { return pos.scene && pos.ordinal; }
static uint64_t vk_exec_recording_fence(void) { return 7; }
static void vk_regular_device_owner_retain(PoolRec *pool, VkRegularBufferStorage kind) {
    (void)kind;
    assert(pool->refs);
    ++pool->refs;
    ++references;
}
static PoolRec *device_read_provider(const PoolRec *pool, uint64_t address, uint64_t bytes,
                                     const VkMemSpan *selected, RcInterval *interval) {
    *interval = (RcInterval){address, 47, {22, selected->offset, bytes}};
    return pool->kind == POOL_PHYS ? (PoolRec *)pool : NULL;
}
static void regular_device_mirror_source(PoolRec *pool, VkRegularDeviceRead *read) {
    projections++;
    assert(pool == read->owner && pool->mirror_incarnation == read->incarnation);
    read->interval = (RcInterval){read->address, 19, {20, read->descriptor.offset, read->descriptor.range}};
    read->initialized = 1;
}
static void *rc_registry_runtime(void) { return &installed; }
static int rc_registry_buffer_preserve_input_at(void *registry, RcRegistryBufferSpan span, RcRegistryPosition at,
                                               int initialized) {
    assert(registry == &installed && span.native.allocation && at.scene == vk_exec_recording_fence());
    assert(span.interval.mapping && (initialized || !span.native.incarnation));
    return authoritative ? RC_REGISTRY_OK : RC_REGISTRY_BLOCKED;
}
static int rt_knob(const char *name, const char *def) {
    (void)def;
    assert(!strcmp(name, "MIRROR_ORIGIN_TRACE"));
    return mirror_trace;
}
static int vk_regular_buffer_trace(void) { return record_trace; }
static int regular_device_world_trace(void) { return world_trace; }

#include "under-test.inc"

static void compare_and_release(VkRegularDeviceRead a, VkRegularDeviceRead b) {
    assert(a.owner == b.owner && a.storage_kind == b.storage_kind && a.allocation == b.allocation &&
        a.incarnation == b.incarnation && a.address == b.address && a.at.scene == b.at.scene &&
        a.at.ordinal == b.at.ordinal && a.descriptor.buffer == b.descriptor.buffer &&
        a.descriptor.offset == b.descriptor.offset && a.descriptor.range == b.descriptor.range);
    PoolRec *owner = a.owner;
    assert(owner && owner->refs >= 3);
    owner->refs -= 2;
}

int main(void) {
    const RcRegistryPosition at = {7, 2};
    PoolRec mirror = {.refs = 1, .kind = POOL_IMPORT, .mstate = MS_ON, .acc_sub = msub, .import_lo = 4096,
        .import_hi = 8192, .mirror_incarnation = 4, .native_publication = 37, .mbuf = 71};
    installed.buf = &mirror;
    VkMemSpan span = {.buffer = 71, .offset = 64, .avail = 100, .pool = &mirror};
    VkRegularDeviceRead normal, diagnostic;
    assert(regular_device_prepare_binding(4160, 32, &span, at, 0, &normal));
    assert(projections == 0 && !normal.ordered_result);
    resolved_trace = 1;
    assert(regular_device_prepare_binding(4160, 32, &span, at, resolved_trace, &diagnostic));
    assert(projections == 1 && diagnostic.ordered_result);
    compare_and_release(normal, diagnostic);

    // A newly declared GPU write changes proof, while ordinary binding keeps the same retained carrier.
    authoritative = 0;
    assert(regular_device_prepare_binding(4160, 32, &span, at, 0, &normal));
    world_trace = 1;
    assert(regular_device_prepare_binding(4160, 32, &span, at, 0, &diagnostic));
    assert(projections == 2 && !diagnostic.ordered_result && !mesh_argument_can_prefetch(&diagnostic));
    compare_and_release(normal, diagnostic);
    assert(regular_device_prepare_input(4160, 32, &span, at, &diagnostic) && !diagnostic.ordered_result);
    --mirror.refs;
    authoritative = 1;
    assert(regular_device_prepare_input(4160, 32, &span, at, &diagnostic) &&
        diagnostic.ordered_result && mesh_argument_can_prefetch(&diagnostic));
    --mirror.refs;

    // Rebinding to a new incarnation rejects the old VkMemSpan in both modes.
    ++mirror.mirror_incarnation;
    mirror.mbuf = 72;
    world_trace = 0;
    assert(!regular_device_prepare_binding(4160, 32, &span, at, 0, &normal));
    assert(!regular_device_prepare_binding(4160, 32, &span, at, 1, &diagnostic));
    assert(!normal.owner && !diagnostic.owner && mirror.refs == 1);
    span.buffer = 72;
    assert(regular_device_prepare_binding(4160, 32, &span, at, 0, &normal));
    record_trace = 1;
    assert(regular_device_prepare_binding(4160, 32, &span, at, 0, &diagnostic));
    assert(normal.incarnation == 5);
    compare_and_release(normal, diagnostic);
    record_trace = 0;

    for (unsigned i = 0; i < 100000; ++i) {
        assert(regular_device_prepare_binding(4160, 32, &span, at, 0, &normal));
        assert(normal.descriptor.buffer == 72 && normal.incarnation == 5 && mirror.refs == 2);
        --mirror.refs;
    }
    assert(projections == 5 && reads == 100010 && references == 100008);
    puts("Physical draw inputs preserved carrier identity and references with diagnostics on and off; mesh/copy still require proof");
    return 0;
}
