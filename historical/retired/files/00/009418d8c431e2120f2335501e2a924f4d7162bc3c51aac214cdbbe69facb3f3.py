"""Exercise the native argument receipt against actual backing-map incarnations."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / "runtime/vk_memory.c").read_text()
device = source.index("static int pool_device_span(")
device_end = source.index("\n}", device) + 2
begin = source.index("struct VkMemSpanCapture {")
end = source.index("static PoolRec *pool_image_alias_acquire(", begin)
prefix = r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <vulkan/vulkan.h>
#define RC_BACKING_SINGLE_THREADED 1
#include "resource_core_backing.c"
typedef struct {RcBackingStore *store;RcBackingCapture *capture;} MemBackingCapture;
static int mem_backing_current_range(const MemBackingCapture *c,uint64_t address,uint64_t size) {
    return c && rc_backing_capture_range_current(c->store,c->capture,address,size);
}
typedef struct {
    VkBuffer buffer;
    VkDeviceSize offset,avail;
    void *alloc;
    VkDeviceSize alloc_offset;
    int cls;
    void *pool;
} VkMemSpan;
typedef struct VkMemSpanCapture VkMemSpanCapture;
typedef struct PoolRec {
    uint64_t lo,size,import_lo,mirror_incarnation;
    unsigned refs;
    int kind,mstate;
    volatile int32_t used;
    VkBuffer buf,mbuf;
    void *alloc;
    RcBackingId backing;
    RcBackingMapId map;
    MemBackingCapture *host_backing;
} PoolRec;
enum { POOL_IMPORT,POOL_PHYS,POOL_VIRT,MS_ON,VK_MCLS_DEVICE };
typedef int VkCtx;
typedef struct {PoolRec *buf;} pidx_ent;
static pidx_ent pool_index;
static RcBackingStore *pool_backings;
static int pool_lock, held;
static void plat_mutex_lock_shared(int *lock){assert(lock==&pool_lock&&!held++);}
static void plat_mutex_unlock_shared(int *lock){assert(lock==&pool_lock&&held--==1);}
static void plat_xchg32(volatile int32_t *dst,int32_t v){*dst=v;}
static VkCtx *vk_ctx(void){return NULL;}
static const pidx_ent *pidx_find(const pidx_ent *index,uint64_t address,uint64_t size) {
    assert(held&&index==&pool_index);
    const PoolRec *r=index->buf;
    return r&&address>=r->lo&&address-r->lo<=r->size&&size<=r->size-(address-r->lo)?index:NULL;
}
static void pool_native_acquire(PoolRec *r){assert(held&&r->refs);r->refs++;}
static void destroy_rec(VkCtx *c,PoolRec *r){assert(!c&&!held&&r->refs);r->refs--;}
"""
cases = r"""
int main(void) {
    const uint64_t page=4096, address=0x100000, args=address+page-4, size=sizeof(VkDispatchIndirectCommand);
    pool_backings=rc_backing_store_create((RcBackingConfig){16,16,32,16,32});
    assert(pool_backings);
    PoolRec physical={.kind=POOL_PHYS,.refs=1,.size=page*4,.buf=(VkBuffer)(uintptr_t)43};
    physical.alloc=&physical;
    assert(rc_backing_create(pool_backings,physical.size,(uintptr_t)&physical,&physical.backing)==RC_BACKING_OK);
    PoolRec window={.kind=POOL_VIRT,.refs=1,.lo=address,.size=physical.size};
    assert(rc_backing_map_create(pool_backings,address,physical.size,&window.map)==RC_BACKING_OK);
    for(uint64_t off=0;off<3*page;off+=page)
        assert(rc_backing_map_replace(pool_backings,window.map,address+off,page,physical.backing,off)==RC_BACKING_OK);
    pool_index.buf=&window;
    VkMemSpan selected={physical.buf,page-4,2*page+4,physical.alloc,page-4,VK_MCLS_DEVICE,NULL};
    VkMemSpanCapture *receipt=vk_mem_span_capture(args,size,&selected);
    assert(receipt&&physical.refs==2&&window.refs==2&&vk_mem_span_capture_current(receipt,&selected));
    assert(rc_backing_map_replace(pool_backings,window.map,address+2*page,page,physical.backing,page*3)==RC_BACKING_OK);
    assert(vk_mem_span_capture_current(receipt,NULL)); // another mapping in this very window changed
    assert(rc_backing_map_replace(pool_backings,window.map,address+page,page,physical.backing,page)==RC_BACKING_OK);
    assert(!vk_mem_span_capture_current(receipt,&selected)); // same native handles/offset, new overlapping mapping
    vk_mem_span_capture_release(&receipt);
    assert(!receipt&&physical.refs==1&&window.refs==1);
    assert(rc_backing_map_close(pool_backings,window.map)==RC_BACKING_OK);

    PoolRec imported={.kind=POOL_IMPORT,.mstate=MS_ON,.refs=1,.lo=address,.size=page*4,.import_lo=address,
                     .buf=(VkBuffer)(uintptr_t)55,.mbuf=(VkBuffer)(uintptr_t)56,.mirror_incarnation=11};
    RcBackingMapId host;
    assert(rc_backing_map_create(pool_backings,address,physical.size,&host)==RC_BACKING_OK);
    assert(rc_backing_map_replace(pool_backings,host,address,physical.size,physical.backing,0)==RC_BACKING_OK);
    MemBackingCapture owner={.store=pool_backings};
    assert(rc_backing_capture(pool_backings,host,address,physical.size,RC_BACKING_REQUIRE_MAPPED,&owner.capture)==RC_BACKING_OK);
    imported.host_backing=&owner;pool_index.buf=&imported;
    selected=(VkMemSpan){.buffer=imported.mbuf,.offset=page-4,.avail=3*page+4,.pool=&imported};
    receipt=vk_mem_span_capture(args,size,&selected);
    assert(receipt&&imported.refs==2);
    assert(rc_backing_map_replace(pool_backings,host,address+2*page,page,physical.backing,3*page)==RC_BACKING_OK);
    assert(vk_mem_span_capture_current(receipt,&selected)); // host subrange survives the wider capture's churn
    PoolRec replacement=imported;
    pool_index.buf=&replacement;
    assert(!vk_mem_span_capture_current(receipt,&selected)); // same VA and native values, a different owner
    pool_index.buf=&imported;
    imported.mirror_incarnation++;
    assert(!vk_mem_span_capture_current(receipt,&selected)); // reused same native values after mirror replacement
    vk_mem_span_capture_release(&receipt);
    assert(!receipt&&imported.refs==1);
    rc_backing_capture_release(&owner.capture);
    assert(rc_backing_map_close(pool_backings,host)==RC_BACKING_OK);
    assert(rc_backing_finalize(pool_backings,physical.backing)==RC_BACKING_OK);
    uintptr_t provider=0;
    assert(rc_backing_reclaim(pool_backings,physical.backing,&provider)==RC_BACKING_OK&&provider==(uintptr_t)&physical);
    assert(rc_backing_store_destroy(pool_backings)==RC_BACKING_OK);
    puts("Indirect arguments: exact provider and mapping, subrange churn, reused handles and release passed");
    return 0;
}
"""
cc = Path(os.environ["CC"])
env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
with tempfile.TemporaryDirectory(prefix="indirect-argument-") as directory:
    c = Path(directory) / "check.c"
    c.write_text(prefix + source[device:device_end] + "\n" + source[begin:end] + cases)
    exe = c.with_suffix(".exe")
    subprocess.run([str(cc), "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                    "-fsanitize-trap=all", "-I" + str(ROOT / "runtime"), str(c), "-o", str(exe)],
                   env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)
