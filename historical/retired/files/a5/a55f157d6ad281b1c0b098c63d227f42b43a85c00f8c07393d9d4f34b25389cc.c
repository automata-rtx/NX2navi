#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "resource_core_registry.h"
#include "resource_core_backing.h"

typedef uintptr_t VkBuffer;
typedef struct { VkBuffer buffer; uint64_t offset, range; } VkDescriptorBufferInfo;
typedef struct {
    void *pool, *alloc;
    VkBuffer buffer;
    uint64_t offset, avail;
} VkMemSpan;
typedef enum { REGULAR_STORAGE_NATIVE_POOL, REGULAR_STORAGE_NATIVE_MIRROR } VkRegularBufferStorage;
#include "vk_regular_device_buffer.h"

enum { POOL_IMPORT, POOL_PHYS, POOL_VIRT, MS_ON, NVN_VPOOL_PAGE = 65536 };
typedef struct Pool PoolRec;
typedef struct { PoolRec *phys; } VPage;
struct Pool {
    uint64_t lo, size, import_lo, import_hi, native_publication, mirror_incarnation, acc_sub, npages;
    uint32_t native_refs, mirror_use_refs;
    RcBackingId placement_backing;
    RcBackingMapId placement_window;
    void *smap, *alloc;
    VPage *pt;
    VkBuffer buf, mbuf;
    int kind, mstate;
};

typedef struct { PoolRec *buf; } pidx_ent;
static pidx_ent selected;
static int pool_index, pool_lock, lock_live;
static RcBackingStore *placement_topology;
static uint64_t msub = 3;
static uint64_t collected;

static void plat_mutex_lock_shared(int *lock) {
    assert(lock == &pool_lock && !lock_live);
    lock_live = 1;
}
static void plat_mutex_unlock_shared(int *lock) {
    assert(lock == &pool_lock && lock_live);
    lock_live = 0;
}
static const pidx_ent *pidx_find(int *index, uint64_t address, uint64_t size) {
    assert(index == &pool_index && lock_live);
    PoolRec *r = selected.buf;
    return r && address >= r->lo && address - r->lo < r->size && size <= r->size - (address - r->lo) ?
        &selected : NULL;
}
static void *vk_ctx(void) { return NULL; }
static void destroy_rec(void *device, PoolRec *pool) {
    (void)device;
    assert(pool->native_refs);
    if (!--pool->native_refs) {
        assert(!pool->mirror_use_refs);
        collected = pool->native_publication;
    }
}
static uint64_t vk_exec_recording_fence(void) { return 4; }
static void rt_fatal(const char *message) { fputs(message, stderr); abort(); }

#include "vk_regular_device_memory.inc"

int main(void) {
    PoolRec source = {.lo = 0x4000, .size = 0x2000, .import_lo = 0x4000, .import_hi = 0x6000,
        .native_publication = 27, .mirror_incarnation = 32, .acc_sub = msub, .native_refs = 1,
        .buf = 11, .mbuf = 12, .kind = POOL_IMPORT, .mstate = MS_ON};
    selected.buf = &source;
    VkMemSpan actual = {.pool = &source, .buffer = source.mbuf, .offset = 0x80, .avail = 0x800};
    VkRegularDeviceRead read;
    assert(vk_regular_device_read(0x4080, 64, &actual, (RcRegistryPosition){4, 8}, &read));
    assert(read.owner == &source && read.incarnation == 32 && read.allocation == 27 &&
           read.descriptor.buffer == 12 && read.descriptor.offset == 0x80 && !read.interval.mapping);
    assert(source.native_refs == 2 && source.mirror_use_refs == 1);
    vk_regular_device_owner_retain(read.owner, read.storage_kind);
    vk_regular_device_owner_release(read.owner, read.storage_kind);
    selected.buf = NULL;
    destroy_rec(NULL, &source);     // Compatibility detached the original pool; the recorded part still owns it.
    assert(!collected && source.native_refs == 1 && source.mirror_use_refs == 1);

    PoolRec replacement = source;
    replacement.native_publication = 28;
    replacement.mirror_incarnation = 33;
    replacement.native_refs = 1;
    replacement.mirror_use_refs = 0;
    replacement.mbuf = 14;
    selected.buf = &replacement;
    VkRegularDeviceRead current;
    assert(!vk_regular_device_read(0x4080, 64, &actual, (RcRegistryPosition){4, 10}, &current));
    actual.pool = &replacement;
    actual.buffer = replacement.buf;
    assert(!vk_regular_device_read(0x4080, 64, &actual, (RcRegistryPosition){4, 10}, &current));
    actual.buffer = replacement.mbuf;
    assert(!vk_regular_device_read(0x4080, 64, &actual, (RcRegistryPosition){4, 11}, &current));
    assert(vk_regular_device_read(0x4080, 64, &actual, (RcRegistryPosition){4, 12}, &current));
    assert(current.allocation == 28 && current.incarnation == 33 && current.descriptor.buffer == 14);
    vk_regular_device_owner_release(read.owner, read.storage_kind);
    assert(collected == 27 && replacement.native_refs == 2);
    vk_regular_device_owner_release(current.owner, current.storage_kind);

    PoolRec physical = {.lo = 0x10000, .size = 0x10000, .native_publication = 35, .native_refs = 1, .buf = 21,
        .kind = POOL_PHYS, .placement_backing = {45}, .alloc = &physical};
    selected.buf = &physical;
    actual = (VkMemSpan){.buffer = physical.buf, .offset = 0x20, .avail = 0xffe0, .alloc = physical.alloc};
    assert(vk_regular_device_read(0x10020, 12, &actual, (RcRegistryPosition){4, 14}, &current));
    assert(current.allocation == 35 && !current.incarnation && current.interval.mapping == 45 &&
           current.interval.range.backing == 45 && current.interval.range.offset == 32 &&
           current.interval.range.size == 12);
    vk_regular_device_owner_release(current.owner, current.storage_kind);
    actual.offset += 4;
    assert(!vk_regular_device_read(0x10020, 12, &actual, (RcRegistryPosition){4, 14}, &current));
    placement_topology = rc_backing_store_create((RcBackingConfig){4, 4, 16, 2, 8});
    assert(placement_topology);
    assert(rc_backing_create(placement_topology, physical.size, (uintptr_t)&physical, &physical.placement_backing) == RC_BACKING_OK);
    VPage page = {&physical};
    PoolRec window = {.lo = 0x30000, .size = NVN_VPOOL_PAGE, .pt = &page, .npages = 1, .kind = POOL_VIRT};
    assert(rc_backing_map_create(placement_topology, window.lo, window.size, &window.placement_window) == RC_BACKING_OK);
    assert(rc_backing_map_replace(placement_topology, window.placement_window, window.lo, window.size,
           physical.placement_backing, 0) == RC_BACKING_OK);
    selected.buf = &window;
    actual.offset = 32;
    assert(vk_regular_device_read(0x30020, 12, &actual, (RcRegistryPosition){4, 16}, &current));
    assert(current.owner == &physical && current.interval.mapping && current.interval.address == 0x30020 &&
           current.interval.range.backing == physical.placement_backing.id && current.interval.range.offset == 32);
    assert(rc_backing_map_replace(placement_topology, window.placement_window, window.lo, window.size,
           (RcBackingId){0}, 0) == RC_BACKING_OK);
    assert(!vk_regular_device_read(0x30020, 12, &actual, (RcRegistryPosition){4, 18}, &read));
    destroy_rec(NULL, &physical);
    assert(collected == 27 && physical.native_refs == 1);
    vk_regular_device_owner_release(current.owner, current.storage_kind);
    assert(collected == 35);
    assert(rc_backing_map_close(placement_topology, window.placement_window) == RC_BACKING_OK);
    assert(rc_backing_finalize(placement_topology, physical.placement_backing) == RC_BACKING_OK);
    uintptr_t provider;
    assert(rc_backing_reclaim(placement_topology, physical.placement_backing, &provider) == RC_BACKING_OK &&
           provider == (uintptr_t)&physical);
    assert(rc_backing_store_destroy(placement_topology) == RC_BACKING_OK);
    puts("native carrier custody passed mirror replacement, stale rejection, actual map-range withdrawal and final owner release");
}

