#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "resource_core_registry.h"
#include "mem_import_backing.h"

typedef unsigned PlatMutex;
#define PLAT_MUTEX_INIT 0
static void plat_mutex_lock(PlatMutex *mutex) { (void)mutex; }
static void plat_mutex_unlock(PlatMutex *mutex) { (void)mutex; }
#define plat_mutex_lock_shared plat_mutex_lock
#define plat_mutex_unlock_shared plat_mutex_unlock
#define RT_ADDRESS_LIMIT (UINT64_C(1) << 39)
static void rt_log(const char *format, ...) { (void)format; }
#define rt_knob(option, fallback) 0
static PlatMutex lock;
static int readable_locked(uint64_t address, uint64_t size) { return address && size; }
RcRegistry *rc_registry_runtime(void) { return NULL; }
RcRegistryResult rc_registry_range_gone(RcRegistry *registry, RcSourceRange range) {
    (void)registry;
    assert(range.backing && range.size);
    return RC_REGISTRY_OK;
}
#include "mem_import_backing.inc"

typedef struct TextureEffectPart {
    uint32_t refs;
    int state;
    uint64_t point, epoch;
} TextureEffectPart;
typedef struct {
    const MemBackingCapture *host_backing;
    uint64_t import_lo, import_hi, mirror_incarnation, native_publication, mgen, mbuf, wb_fence;
    unsigned native_refs, wb_kept;
    struct MirrorCopyFact *mirror_origin_facts, *mirror_origin_recording;
    struct MirrorOriginSpan *mirror_origin_dirty, *mirror_origin_unknown;
    uint32_t mirror_origin_synced, mirror_origin_dirty_count, mirror_origin_dirty_capacity;
    uint32_t mirror_origin_unknown_count, mirror_origin_unknown_capacity, mirror_origin_unknown_sub;
#ifdef FOCUSED_GRAPHICS_FRONTIER
    RcRegistryGraphicsStamp mirror_origin_graphics;
#else
    uint64_t mirror_origin_point;
#endif
    uint64_t mirror_origin_generation;
    uint8_t mirror_origin_full, mirror_origin_broken;
} PoolRec;
typedef struct {
    struct { uint64_t offset, range; } descriptor;
    uint64_t incarnation, source_generation;
#ifdef FOCUSED_GRAPHICS_FRONTIER
    RcRegistryGraphicsStamp origin;
#else
    uint64_t origin_queue;
#endif
} VkRegularDeviceRead;
typedef enum { REGULAR_MIRROR_NONE, REGULAR_MIRROR_UNMAPPED, REGULAR_MIRROR_NONAFFINE, REGULAR_MIRROR_COPY_PENDING,
    REGULAR_MIRROR_HISTORY_GAP, REGULAR_MIRROR_READY } VkRegularMirrorOrigin;
enum { REGULAR_STORAGE_NATIVE_MIRROR = 1 };
static uint32_t msub;
static TextureEffectPart parts[16];
static uint64_t vk_sync_fence_done(void) { return 8; }
#ifdef FOCUSED_GRAPHICS_FRONTIER
static uint64_t graphics_epoch = 1;
static uint64_t vk_sync_graphics_queue_epoch(void) { return graphics_epoch; }
#define QUEUE_POINT(read) (read).origin.point
#else
#define QUEUE_POINT(read) (read).origin_queue
#endif

static TextureEffectPart *vk_texture_effect_part_reference(uint64_t scene) {
    assert(scene > 0 && scene < 16);
    parts[scene].refs++;
    return parts + scene;
}
static void vk_texture_effect_part_release(TextureEffectPart *part) {
    if (part) { assert(part->refs); part->refs--; }
}
#ifdef FOCUSED_GRAPHICS_FRONTIER
static int vk_texture_effect_part_status(TextureEffectPart *part, RcRegistryGraphicsStamp *stamp) {
    *stamp = part->state > 0 ? (RcRegistryGraphicsStamp){part->epoch ? part->epoch : 1, part->point,
        (uint64_t)(part - parts)} :
        (RcRegistryGraphicsStamp){0};
    return part->state;
}
#else
static int vk_texture_effect_part_status(TextureEffectPart *part, uint64_t *point) {
    *point = part->point;
    return part->state;
}
#endif
static void vk_regular_device_owner_retain(PoolRec *pool, int kind) {
    assert(kind == REGULAR_STORAGE_NATIVE_MIRROR && pool->native_refs < 3);
    pool->native_refs++;
}
static void vk_regular_device_owner_release(PoolRec *pool, int kind) {
    assert(kind == REGULAR_STORAGE_NATIVE_MIRROR && pool->native_refs > 1);
    pool->native_refs--;
}
static void vk_regular_buffer_part_use(uint64_t scene, PoolRec *pool, int kind, uint64_t buffer) {
    assert(scene && pool->native_refs == 2 && kind == REGULAR_STORAGE_NATIVE_MIRROR && buffer == pool->mbuf);
}
#include "vk_mirror_origin.inc"

static int mirror_origin_initialized(PoolRec *pool, VkRegularDeviceRead *read) {
    return mirror_origin_status(pool, read) == REGULAR_MIRROR_READY;
}

int main(void) {
    const uint64_t base = 0x102000, span = 16384, page = 4096;
    MemBackingCapture *backing;
    host_backing_init();
    host_backing_publish(base, span);
    assert(mem_backing_capture(base, span, &backing) == RC_BACKING_OK);
    uint32_t count;
    const RcInterval before = mem_backing_intervals(backing, &count)[0];
    assert(count == 1 && before.mapping && before.range.backing > 1);
    PoolRec pool = {.host_backing = backing, .import_lo = base, .import_hi = base + span,
        .mirror_incarnation = 5, .native_publication = 9, .mbuf = 11, .native_refs = 1, .mgen = 444};
    VkRegularDeviceRead left = {.descriptor = {0, 12}, .incarnation = 5};
    VkRegularDeviceRead right = {.descriptor = {page, 12}, .incarnation = 5};

    msub = 1;
    mirror_origin_dirty(&pool, 0, span);
    mirror_origin_queue(&pool);
    assert(!mirror_origin_initialized(&pool, &left));
    mirror_origin_record(&pool, page, span - page, 2);
    mirror_origin_record(&pool, 0, page, 1);
    vk_mem_mirror_part_seal(1);
    assert(!mirror_origin_initialized(&pool, &left) && parts[1].refs == 1);
    parts[1].state = 1;
    parts[1].point = 21;
    assert(mirror_origin_initialized(&pool, &left) && QUEUE_POINT(left) == 21 &&
        left.source_generation == 444 && parts[1].refs == 0);
    assert(mirror_origin_initialized(&pool, &right));

    msub = 2;
    pool.mgen = 445;
    mirror_origin_dirty(&pool, 0, page);
    mirror_origin_queue(&pool);
    assert(!mirror_origin_initialized(&pool, &left) && mirror_origin_initialized(&pool, &right));
    mirror_origin_record(&pool, 0, page, 1);
    vk_mem_mirror_part_seal(2);
    parts[2].state = -1;
    assert(!mirror_origin_initialized(&pool, &left) && mirror_origin_initialized(&pool, &right) && !parts[2].refs);
    msub = 3;
    pool.mgen = 446;
    mirror_origin_dirty(&pool, 0, page);
    mirror_origin_queue(&pool);
    mirror_origin_record(&pool, 0, page, 1);
    vk_mem_mirror_part_seal(3);
    parts[3].state = 1;
    parts[3].point = 24;
    assert(mirror_origin_initialized(&pool, &left) && QUEUE_POINT(left) == 24 &&
        left.source_generation == 446 && !parts[3].refs);

    msub = 4;
    mirror_origin_dirty(&pool, page, page);
    mirror_origin_queue(&pool);
    mirror_origin_record(&pool, page, page, 1);
    vk_mem_mirror_part_seal(4);
    parts[4].state = 1;
    parts[4].point = 25;
    msub = 5;
    mirror_origin_unknown(&pool, page, page);
    mirror_origin_queue(&pool);
    assert(!mirror_origin_initialized(&pool, &right) && mirror_origin_initialized(&pool, &left));
    assert(!parts[4].refs);
#ifdef FOCUSED_GRAPHICS_FRONTIER
    assert(left.origin.epoch == 1 && left.origin.part == 4);
#ifdef FOCUSED_ORDERED_IMPORT
    msub = 6;
    pool.wb_fence = 99;
    mirror_origin_dirty(&pool, page, page);
    mirror_origin_queue(&pool);
    mirror_origin_record(&pool, page, page, MIRROR_SOURCE_IMPORT);
    vk_mem_mirror_part_seal(6);
    parts[6].state = 1;
    parts[6].point = 27;
    assert(mirror_origin_initialized(&pool, &right) && right.origin.part == 6);

    msub = 7;
    mirror_origin_dirty(&pool, 0, page);
    mirror_origin_queue(&pool);
    mirror_origin_record(&pool, 0, page, MIRROR_SOURCE_SNAPSHOT);
    vk_mem_mirror_part_seal(7);
    parts[7].state = 1;
    parts[7].point = 28;
    assert(!mirror_origin_initialized(&pool, &left) && mirror_origin_initialized(&pool, &right));
#endif
    graphics_epoch++;
    assert(!mirror_origin_initialized(&pool, &right));
#ifdef FOCUSED_ORDERED_IMPORT
    mirror_origin_reset(&pool);
    pool.mirror_incarnation = 6;
    pool.native_publication++;
    msub = 8;
    mirror_origin_dirty(&pool, 0, span);
    mirror_origin_queue(&pool);
    mirror_origin_record(&pool, 0, span, MIRROR_SOURCE_IMPORT);
    vk_mem_mirror_part_seal(8);
    parts[8] = (TextureEffectPart){.refs = 1, .state = 1, .point = 31, .epoch = 2};
    assert(!mirror_origin_initialized(&pool, &right));
    right.incarnation = 6;
    assert(mirror_origin_initialized(&pool, &right) && right.origin.epoch == 2 &&
        right.origin.part == 8 && right.origin.point == 31 && !parts[8].refs);
#endif
#endif

    host_backing_invalidate(base + page, page);
    assert(!mem_backing_current_range(backing, base + page, page));
    assert(mem_backing_current_range(backing, base + 2 * page, page));
    host_backing_publish(base + page, page);
    MemBackingCapture *changed;
    assert(mem_backing_capture(base + page, page, &changed) == RC_BACKING_OK);
    const RcInterval after = mem_backing_intervals(changed, &count)[0];
    assert(count == 1 && after.mapping != before.mapping && after.range.backing != before.range.backing);
    assert(!mem_backing_current_range(backing, base + page, page));
    assert(mem_backing_current_range(changed, base + page, page));
    mirror_origin_reset(&pool);
    assert(!mirror_origin_initialized(&pool, &left) && pool.native_refs == 1);
    mem_backing_release(&backing);
    mem_backing_release(&changed);
    rc_backing_store_destroy(host_backing_store);
    puts("mirror origin host checks passed");
    return 0;
}

