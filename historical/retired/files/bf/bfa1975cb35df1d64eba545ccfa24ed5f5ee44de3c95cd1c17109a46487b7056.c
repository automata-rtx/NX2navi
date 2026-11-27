#include <assert.h>
#include <stdint.h>
#include <stdio.h>

enum { POOL_PHYS, POOL_IMPORT };
typedef uint64_t VkBuffer, VkDeviceMemory, VmaAllocation;
typedef struct { VkDeviceMemory deviceMemory; uint64_t size, offset; } VmaAllocationInfo;
typedef struct { VkBuffer buffer; uint64_t offset, avail; VmaAllocation alloc; uint64_t alloc_offset; int cls; void *pool; } VkMemSpan;
typedef struct { VkDeviceMemory memory; uint64_t offset, size; int external; } VkGpaNativeRange;
typedef struct { int kind, smap, salloc; VkDeviceMemory mem; VkBuffer buf; uint64_t import_hi, import_lo; } PoolRec;
typedef struct { void *vma; } VkCtx;

static VkCtx context;
static VkCtx *vk_ctx(void) { return &context; }
static VmaAllocationInfo exact_binding = {.deviceMemory=200, .size=96, .offset=2048};
static void vmaGetAllocationInfo(void *vma, VmaAllocation allocation, VmaAllocationInfo *out) {
    (void)vma;
    assert(allocation==11);
    *out = exact_binding;
}
static int pool_lock;
static void plat_mutex_lock_shared(int *lock) { assert(!(*lock)++); }
static void plat_mutex_unlock_shared(int *lock) { assert((*lock)-- == 1); }

#include "selected_buffer_footprint.inc"

int main(void) {
    PoolRec external = {.kind=POOL_IMPORT,.mem=100,.buf=7,.import_lo=0x80000,.import_hi=0x80100};
    VkMemSpan host = {.buffer=7,.offset=12,.avail=64,.pool=&external};
    VkGpaNativeRange actual;
    assert(vk_mem_physical_buffer_write(&host,32,&actual) && actual.memory==100 &&
           actual.offset==12 && actual.size==32 && actual.external==1);
    assert(!vk_mem_physical_buffer_write(&host,65,&actual) && !vk_mem_physical_buffer_write(&host,0,&actual));
    host.buffer=9;
    assert(!vk_mem_physical_buffer_write(&host,32,&actual)); // a selected mirror could have a second writeback carrier
    host.buffer=7;
    external.smap=1;
    assert(!vk_mem_physical_buffer_write(&host,32,&actual));
    external.smap=0;
    external.import_hi=external.import_lo+32;
    assert(!vk_mem_physical_buffer_write(&host,32,&actual));
    assert(!pool_lock);
    VkMemSpan gpu = {.buffer=12,.offset=32,.avail=80,.alloc=11,.alloc_offset=32};
    assert(vk_mem_physical_buffer_write(&gpu,64,&actual) && actual.memory==200 &&
           actual.offset==2080 && actual.size==64 && !actual.external);
    assert(!vk_mem_physical_buffer_write(&gpu,65,&actual));
    gpu.alloc_offset=30;
    assert(!vk_mem_physical_buffer_write(&gpu,32,&actual));
    gpu.alloc_offset=gpu.offset=32;
    exact_binding.offset=UINT64_MAX-31;
    assert(!vk_mem_physical_buffer_write(&gpu,32,&actual));
    puts("10 actual selected-buffer footprint conditions passed");
}
