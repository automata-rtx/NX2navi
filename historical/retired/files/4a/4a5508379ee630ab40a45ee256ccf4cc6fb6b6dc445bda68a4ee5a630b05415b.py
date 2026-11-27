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
vectors = source.index("static int host_interval_vectors_match(", end)
vectors_end = source.index("\n}", vectors) + 2
expected = source.index("RcRegistryResult vk_mem_canonical_source_qualify_expected(", vectors_end)
expected_end = source.index("\n}", expected) + 2
protected = source.index("typedef struct {\n    const VkMemSpanCapture *span;")
protected_end = source.index("static uint32_t copy_pool_host_intervals(", protected)
host_write = (ROOT / "runtime/resource_host_write.c").read_text()
slice_start = host_write.index("uint32_t resource_host_interval_slice(")
slice_end = host_write.index("\n}", slice_start) + 2
prefix = r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <vulkan/vulkan.h>
#define RC_BACKING_SINGLE_THREADED 1
#include "resource_core_backing.c"
#define RC_REGISTRY_SINGLE_THREADED 1
#define rc_registry_runtime rc_registry_unused_global
#include "resource_core_registry.c"
#undef rc_registry_runtime
typedef struct {
    RcBackingStore *store;
    RcBackingCapture *capture;
    uint32_t count;
    RcInterval intervals[8];
} MemBackingCapture;
static RcBackingStore *mock_host_store;
static RcBackingMapId mock_host_map;
static uint64_t newer_mapping_address;
static unsigned host_captures;
static RcBackingResult mem_backing_capture(uint64_t address,uint64_t size,MemBackingCapture **out) {
    *out=NULL;
    RcBackingCapture *core=NULL;
    RcBackingResult result=rc_backing_capture(mock_host_store,mock_host_map,address,size,RC_BACKING_REQUIRE_MAPPED,&core);
    if(result!=RC_BACKING_OK)return result;
    MemBackingCapture *capture=calloc(1,sizeof *capture);assert(capture);
    capture->store=mock_host_store;capture->capture=core;
    const RcBackingSegment *segments=rc_backing_capture_segments(core,&capture->count);
    assert(capture->count<=8);
    for(uint32_t i=0;i<capture->count;i++)
        capture->intervals[i]=(RcInterval){segments[i].address,segments[i].mapping,segments[i].range};
    *out=capture;host_captures++;return RC_BACKING_OK;
}
static const RcInterval *mem_backing_intervals(const MemBackingCapture *source,uint32_t *count) {
    *count=source?source->count:0;
    return source?source->intervals:NULL;
}
static void mem_backing_release(MemBackingCapture **owned) {
    if(!*owned)return;
    rc_backing_capture_release(&(*owned)->capture);
    free(*owned);*owned=NULL;host_captures--;
}
static int mem_mapping_range_unchanged(uint64_t address,uint64_t size,uint64_t cutoff) {
    assert(cutoff==1);
    return !newer_mapping_address||newer_mapping_address<address||newer_mapping_address>=address+size;
}
static int nvn_gpu_only(uint64_t address) { (void)address;return 0; }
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
    uint64_t lo,size,import_lo,mirror_incarnation,host_mapping_cutoff;
    unsigned refs;
    int kind,mstate;
    volatile int32_t used;
    VkBuffer buf,mbuf;
    void *alloc, *smap;
    RcBackingId backing;
    RcBackingMapId map;
    MemBackingCapture *host_backing;
} PoolRec;
enum { POOL_IMPORT,POOL_PHYS,POOL_VIRT,MS_ON,VK_MCLS_DEVICE,VK_MCLS_HOST_CACHED,VK_MCLS_HOST_UNC };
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
typedef enum {
    VK_EXEC_HOST_INPUT_READY,
    VK_EXEC_HOST_INPUT_UNSUPPORTED,
    VK_EXEC_HOST_INPUT_BLOCKED,
    VK_EXEC_HOST_INPUT_STALE,
    VK_EXEC_HOST_INPUT_STOPPED,
    VK_EXEC_HOST_INPUT_CAPACITY,
} VkExecHostInputResult;
typedef struct {
    const uint8_t *bytes;
    void *opaque;
} VkExecHostInputRead;
// At the input phase of an ordered operation, borrow readable bytes from the exact retained provider.
// The caller retains span ownership through finish/cancel and consumes CPU results only after successful finish.

static RcRegistry *registry;
static RcRegistryPosition position;
static int stop, readable=1, read_held;
static uint64_t replace_on_release;
static RcBackingId replacement_backing;
static RcRegistry *rc_registry_runtime(void){return registry;}
static RcRegistryPosition vk_exec_resource_position(void){return position;}
static int vk_sync_stopping(void){return stop;}
static int vk_device_is_lost(void){return 0;}
static void rt_fatal(const char *msg){fprintf(stderr,"%s\n",msg);abort();}
static int mem_backing_read_hold_at(const MemBackingCapture *mapping,uint64_t address,uint64_t size) {
    assert(!read_held);
    if(!readable||!mem_backing_current_range(mapping,address,size))return 0;
    read_held=1;return 1;
}
static void mem_read_release(void){
    assert(read_held);
    read_held=0;
    if(replace_on_release) {
        assert(rc_backing_map_replace(mock_host_store,mock_host_map,replace_on_release,4096,replacement_backing,4096)==RC_BACKING_OK);
        replace_on_release=0;
    }
}
"""
cases = r"""
static void protected_cpu_input(void) {
    static uint8_t storage[8192];
    uint64_t address=(uint64_t)(uintptr_t)storage;
    const uint64_t page=4096, read=address+page-3, bytes=6;
    storage[page-3]=41;storage[page+2]=57;
    pool_backings=rc_backing_store_create((RcBackingConfig){16,16,32,16,32});
    mock_host_store=pool_backings;
    RcBackingId backing;
    assert(rc_backing_create(pool_backings,4*page,1,&backing)==RC_BACKING_OK);
    assert(rc_backing_create(pool_backings,4*page,2,&replacement_backing)==RC_BACKING_OK);
    assert(rc_backing_map_create(pool_backings,address,sizeof storage,&mock_host_map)==RC_BACKING_OK);
    // VA order is deliberately opposite backing offset order across two mapping incarnations.
    assert(rc_backing_map_replace(pool_backings,mock_host_map,address,page,backing,2*page)==RC_BACKING_OK);
    assert(rc_backing_map_replace(pool_backings,mock_host_map,address+page,page,backing,0)==RC_BACKING_OK);
    PoolRec imported={.kind=POOL_IMPORT,.refs=1,.lo=address,.size=sizeof storage,.import_lo=address,
                      .buf=(VkBuffer)(uintptr_t)75};
    assert(mem_backing_capture(address,sizeof storage,&imported.host_backing)==RC_BACKING_OK);
    pool_index.buf=&imported;
    VkMemSpan selected={.buffer=imported.buf,.offset=page-3,.avail=page+3,.cls=VK_MCLS_HOST_CACHED,.pool=&imported};
    VkMemSpanCapture *span=vk_mem_span_capture(read,bytes,&selected);
    assert(span&&imported.refs==2);
    registry=rc_registry_create((RcRegistryConfig){32,16,2});
    assert(registry);
    RcSourceRange target=imported.host_backing->intervals[1].range;
    target.size=2;
    RcRegistryWrite earlier, later;
    assert(rc_registry_write_begin_at(registry,target,RC_REGISTRY_BUFFER,(RcRegistryPosition){3,3},&earlier)==RC_REGISTRY_OK);
    assert(rc_registry_write_begin_at(registry,target,RC_REGISTRY_BUFFER,(RcRegistryPosition){3,5},&later)==RC_REGISTRY_OK);
    position=(RcRegistryPosition){3,4};
    assert(rc_registry_declare_through(registry,position)==RC_REGISTRY_OK);
    VkExecHostInputRead input={0};
    assert(vk_exec_host_input_begin(span,&selected,read,bytes,position,&input)==VK_EXEC_HOST_INPUT_BLOCKED);
    assert(!input.opaque&&!read_held);
    assert(rc_registry_write_cancel(registry,earlier)==RC_REGISTRY_OK);
    assert(vk_exec_host_input_begin(span,&selected,read,bytes,position,&input)==VK_EXEC_HOST_INPUT_READY);
    assert(read_held&&input.bytes[0]==41&&input.bytes[5]==57);
    assert(vk_exec_host_input_finish(&input)==VK_EXEC_HOST_INPUT_READY);
    assert(!input.bytes&&!input.opaque&&!read_held);
    assert(rc_registry_write_cancel(registry,later)==RC_REGISTRY_OK);

    assert(vk_exec_host_input_begin(span,&selected,read,bytes,position,&input)==VK_EXEC_HOST_INPUT_READY);
    RcRegistryWrite arriving;
    assert(rc_registry_write_begin(registry,target,RC_REGISTRY_BUFFER,&arriving)==RC_REGISTRY_OK);
    assert(rc_registry_write_submit(registry,arriving,3)==RC_REGISTRY_OK);
    assert(rc_registry_write_complete(registry,arriving,1)==RC_REGISTRY_OK);
    assert(vk_exec_host_input_finish(&input)==VK_EXEC_HOST_INPUT_STALE);
    assert(!input.bytes&&!input.opaque&&!read_held);
    readable=0;
    assert(vk_exec_host_input_begin(span,&selected,read,bytes,position,&input)==VK_EXEC_HOST_INPUT_BLOCKED);
    readable=1;
    assert(vk_exec_host_input_begin(span,&selected,read,bytes,position,&input)==VK_EXEC_HOST_INPUT_READY);
    vk_exec_host_input_cancel(&input);
    vk_exec_host_input_cancel(&input);
    assert(!input.bytes&&!input.opaque&&!read_held&&!registry->active_gpu_captures);
    stop=1;
    assert(vk_exec_host_input_begin(span,&selected,read,bytes,position,&input)==VK_EXEC_HOST_INPUT_STOPPED);
    stop=0;
    assert(vk_exec_host_input_begin(span,&selected,read,bytes,position,&input)==VK_EXEC_HOST_INPUT_READY);
    replace_on_release=address+page;
    assert(vk_exec_host_input_finish(&input)==VK_EXEC_HOST_INPUT_STALE);
    assert(vk_exec_host_input_begin(span,&selected,read,bytes,position,&input)==VK_EXEC_HOST_INPUT_STALE);
    assert(!input.bytes&&!input.opaque&&!read_held&&!registry->active_gpu_captures);
    vk_mem_span_capture_release(&span);
    mem_backing_release(&imported.host_backing);
    assert(!host_captures&&imported.refs==1);
    assert(rc_backing_map_close(pool_backings,mock_host_map)==RC_BACKING_OK);
    assert(rc_backing_finalize(pool_backings,backing)==RC_BACKING_OK);
    assert(rc_backing_finalize(pool_backings,replacement_backing)==RC_BACKING_OK);
    uintptr_t provider;
    assert(rc_backing_reclaim(pool_backings,backing,&provider)==RC_BACKING_OK);
    assert(rc_backing_reclaim(pool_backings,replacement_backing,&provider)==RC_BACKING_OK);
    assert(rc_backing_store_destroy(pool_backings)==RC_BACKING_OK);
    rc_registry_destroy(registry);
}
int main(void) {
    protected_cpu_input();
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

    // Outward import alignment runs into a hole; the actual argument range is wholly mapped at the import cutoff.
    assert(rc_backing_map_replace(pool_backings,host,address+page*3,page,(RcBackingId){0},0)==RC_BACKING_OK);
    imported.host_backing=NULL;
    imported.host_mapping_cutoff=1;
    mock_host_store=pool_backings;mock_host_map=host;
    assert(vk_mem_span_capture(address+3*page,size,&selected)==NULL);
    MemBackingCapture *observed=NULL;
    assert(mem_backing_capture(args,size,&observed)==RC_BACKING_OK);
    receipt=vk_mem_span_capture(args,size,&selected);
    assert(receipt&&host_captures==2&&vk_mem_canonical_source_qualify_expected(observed,receipt)==RC_REGISTRY_OK);
    newer_mapping_address=address+page*2;
    assert(vk_mem_canonical_source_qualify_expected(observed,receipt)==RC_REGISTRY_OK);
    newer_mapping_address=args;
    assert(vk_mem_canonical_source_qualify_expected(observed,receipt)==RC_REGISTRY_STALE);
    vk_mem_span_capture_release(&receipt);
    mem_backing_release(&observed);
    assert(!host_captures&&imported.refs==1);
    assert(rc_backing_map_close(pool_backings,host)==RC_BACKING_OK);
    assert(rc_backing_finalize(pool_backings,physical.backing)==RC_BACKING_OK);
    uintptr_t provider=0;
    assert(rc_backing_reclaim(pool_backings,physical.backing,&provider)==RC_BACKING_OK&&provider==(uintptr_t)&physical);
    assert(rc_backing_store_destroy(pool_backings)==RC_BACKING_OK);
    puts("Indirect arguments: exact provider and mapping, subrange churn, reused handles, protected CPU cutoff and release passed");
    return 0;
}
"""
cc = Path(os.environ["CC"])
env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
with tempfile.TemporaryDirectory(prefix="indirect-argument-") as directory:
    c = Path(directory) / "check.c"
    c.write_text(prefix + source[device:device_end] + "\n" + source[begin:end] + "\n" +
                 source[vectors:vectors_end] + "\n" + source[expected:expected_end] + "\n" +
                 host_write[slice_start:slice_end] + "\n" + source[protected:protected_end] + cases)
    exe = c.with_suffix(".exe")
    subprocess.run([str(cc), "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                    "-fsanitize-trap=all", "-I" + str(ROOT / "runtime"), str(c), "-o", str(exe)],
                   env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)
