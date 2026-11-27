
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
typedef void *VkBuffer;
typedef struct { VkBuffer buffer; uint64_t offset, range; } VkDescriptorBufferInfo;
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { uint64_t address, mapping; struct { uint64_t backing, offset, size; } range; } RcInterval;
typedef enum { REGULAR_STORAGE_NATIVE_POOL, REGULAR_STORAGE_NATIVE_MIRROR } VkRegularBufferStorage;
typedef struct {
    void *owner;
    VkRegularBufferStorage storage_kind;
    VkDescriptorBufferInfo descriptor;
    uint64_t address, allocation, incarnation;
    RcInterval interval;
    RcRegistryPosition at;
    int ordered_result;
} VkRegularDeviceRead;
typedef struct {
    VkRegularDeviceRead carrier;
    RcRegistryPosition output;
    uint64_t mapping_cutoff, command, part;
    int memory_class;
} VkRegularInlineUpdate;
enum { POOL_IMPORT=1, MS_ON=2 };
typedef struct {
 int kind, mstate, smap, acc_sub, refs;
 uint64_t native_publication, mirror_incarnation, import_lo, import_hi;
 VkBuffer mbuf;
} PoolRec;
typedef struct { PoolRec *buf; } pidx_ent;
static pidx_ent entry;
static int pool_index, pool_lock;
static uint32_t mapping_queries;
static uint64_t live_mapping=71, stamp_flip_after;
static int msub=9;
static int rc_registry_position_valid(RcRegistryPosition a) { return a.scene && a.ordinal; }
static int rc_registry_position_compare(RcRegistryPosition a, RcRegistryPosition b) {
 if (a.scene != b.scene) return a.scene < b.scene ? -1 : 1;
 return (a.ordinal > b.ordinal) - (a.ordinal < b.ordinal);
}
static int mem_mapping_range_unchanged(uint64_t address, uint64_t bytes, uint64_t observed) {
 if (++mapping_queries == stamp_flip_after) ++live_mapping;
 return address && bytes && observed == live_mapping;
}
static void plat_mutex_lock_shared(int *lock){ assert(!(*lock));++(*lock); }
static void plat_mutex_unlock_shared(int *lock){ assert((*lock)==1);--(*lock); }
static const pidx_ent *pidx_find(int *index, uint64_t address, uint64_t bytes) {
 assert(index == &pool_index && pool_lock == 1);
 return address && bytes && entry.buf ? &entry : NULL;
}
static void vk_regular_device_owner_retain(void *p, VkRegularBufferStorage k){
 assert(pool_lock == 1 && k == REGULAR_STORAGE_NATIVE_MIRROR);
 ((PoolRec *)p)->refs++;
}
static void vk_regular_device_owner_release(void *p, VkRegularBufferStorage k){
 assert(k == REGULAR_STORAGE_NATIVE_MIRROR && ((PoolRec *)p)->refs>0);
 ((PoolRec *)p)->refs--;
}
typedef struct { uint64_t fence; } VkExec;
#define UPD_N 8
static struct { uint64_t fence; unsigned n; struct { VkRegularInlineUpdate native; } u[UPD_N]; } UPD;
static int worker;
static uint64_t command=32;
static int vk_exec_in_chunk(void){ return worker; }
static uint64_t vk_exec_recording_command(void){ return command; }
int vk_regular_inline_uniform_read(const VkRegularInlineUpdate *write, uint64_t address, uint64_t bytes,
                                   uint64_t alignment, RcRegistryPosition at, VkRegularDeviceRead *out) {
    const VkRegularDeviceRead *prior = &write->carrier;
    *out = (VkRegularDeviceRead){0};
    if (!address || !bytes || !alignment || address > UINT64_MAX - bytes || !write->mapping_cutoff ||
        !rc_registry_position_valid(at) || (at.ordinal & 1) || write->output.scene != at.scene ||
        rc_registry_position_compare(write->output, at) >= 0 || !prior->owner ||
        prior->storage_kind != REGULAR_STORAGE_NATIVE_MIRROR || !prior->descriptor.range ||
        prior->address < address || prior->address - address >= bytes ||
        prior->descriptor.range > bytes - (prior->address - address) ||
        !mem_mapping_range_unchanged(address, bytes, write->mapping_cutoff))
        return 0;
    plat_mutex_lock_shared(&pool_lock);
    const pidx_ent *entry = pidx_find(&pool_index, address, bytes);
    PoolRec *pool = entry ? entry->buf : NULL;
    if (pool && pool == prior->owner && pool->kind == POOL_IMPORT && !pool->smap && pool->mstate == MS_ON &&
        pool->acc_sub == msub && pool->native_publication == prior->allocation &&
        pool->mirror_incarnation == prior->incarnation && pool->mbuf == prior->descriptor.buffer &&
        address >= pool->import_lo && address < pool->import_hi && bytes <= pool->import_hi - address &&
        (address - pool->import_lo) % alignment == 0 &&
        prior->descriptor.offset == prior->address - pool->import_lo) {
        vk_regular_device_owner_retain(pool, REGULAR_STORAGE_NATIVE_MIRROR);
        *out = (VkRegularDeviceRead){.owner = pool, .storage_kind = REGULAR_STORAGE_NATIVE_MIRROR,
            .descriptor = {pool->mbuf, address - pool->import_lo, bytes}, .at = at, .address = address,
            .allocation = pool->native_publication, .incarnation = pool->mirror_incarnation};
    }
    plat_mutex_unlock_shared(&pool_lock);
    if (out->owner && !mem_mapping_range_unchanged(address, bytes, write->mapping_cutoff)) {
        vk_regular_device_owner_release(out->owner, out->storage_kind);
        *out = (VkRegularDeviceRead){0};
    }
    return out->owner != NULL;
}
static const VkRegularInlineUpdate *inline_uniform_update(const VkExec *ex) {
    // Workers inherit the old byte journal but have different native command ordering.
    if (vk_exec_in_chunk() || UPD.fence != ex->fence || !UPD.n) return NULL;
    const VkRegularInlineUpdate *write = &UPD.u[(UPD.n - 1) % UPD_N].native;
    return write->part && write->command == vk_exec_recording_command() ? write : NULL;
}
static int inline_uniform_overlap(const VkRegularInlineUpdate *write, uint64_t address, uint64_t bytes) {
    const uint64_t start = write->carrier.address;
    return address && bytes && start >= address && start - address < bytes &&
        write->carrier.descriptor.range <= bytes - (start - address);
}
int main(void) {
    uintptr_t address=0x40000; uint64_t extent=65536;
    PoolRec a={.kind=POOL_IMPORT,.mstate=MS_ON,.acc_sub=msub,.native_publication=105,
        .mirror_incarnation=82,.import_lo=address,.import_hi=address+extent,.mbuf=(void *)0x1234};
    PoolRec b=a;
    VkRegularInlineUpdate write={.carrier={.owner=&a,.storage_kind=REGULAR_STORAGE_NATIVE_MIRROR,
        .address=address+32,.allocation=a.native_publication,.incarnation=a.mirror_incarnation,
        .descriptor={a.mbuf,32,64}},.output={457,51},.mapping_cutoff=live_mapping,.command=command,.part=12};
    VkRegularDeviceRead read;
    RcRegistryPosition at={457,58};
    entry.buf=&a;
    assert(vk_regular_inline_uniform_read(&write,address,extent,256,at,&read));
    assert(read.owner==&a && a.refs==1 && read.descriptor.buffer==a.mbuf && !read.descriptor.offset &&
        read.descriptor.range == extent && read.allocation==105 && read.incarnation==82);
    vk_regular_device_owner_release(read.owner,read.storage_kind);
    assert(inline_uniform_overlap(&write,address,extent));
    assert(!inline_uniform_overlap(&write,address+33,extent-33));
    assert(!vk_regular_inline_uniform_read(&write,address,64,256,at,&read) && !read.owner);
    assert(!vk_regular_inline_uniform_read(&write,address+16,extent-16,256,at,&read) && !read.owner);
    assert(!vk_regular_inline_uniform_read(&write,address,extent,256,(RcRegistryPosition){457,50},&read));
    assert(!vk_regular_inline_uniform_read(&write,address,extent,256,(RcRegistryPosition){458,58},&read));
    entry.buf=&b;
    assert(!vk_regular_inline_uniform_read(&write,address,extent,256,at,&read) && !read.owner);
    entry.buf=&a;
    ++a.mirror_incarnation;
    assert(!vk_regular_inline_uniform_read(&write,address,extent,256,at,&read) && !read.owner);
    --a.mirror_incarnation;
    a.smap=1;
    assert(!vk_regular_inline_uniform_read(&write,address,extent,256,at,&read) && !read.owner);
    a.smap=0;
    --a.acc_sub;
    assert(!vk_regular_inline_uniform_read(&write,address,extent,256,at,&read) && !read.owner);
    ++a.acc_sub;
    stamp_flip_after=mapping_queries+2;
    assert(!vk_regular_inline_uniform_read(&write,address,extent,256,at,&read) && !read.owner && !a.refs);
    UPD.fence=457; UPD.n=2;
    UPD.u[1].native=write;
    VkExec ex={.fence=457};
    assert(inline_uniform_update(&ex)==&UPD.u[1].native);
    ++command;
    assert(!inline_uniform_update(&ex));
    --command; worker=1;
    assert(!inline_uniform_update(&ex));
    worker=0; ++ex.fence;
    assert(!inline_uniform_update(&ex));
    --ex.fence; UPD.u[1].native.part=0;
    assert(!inline_uniform_update(&ex));
    puts("inline uniform: partial mirror range and owner, alignment/bounds, original cut, replacement, ABA, remap during acquire and old recording checked");
    return 0;
}
