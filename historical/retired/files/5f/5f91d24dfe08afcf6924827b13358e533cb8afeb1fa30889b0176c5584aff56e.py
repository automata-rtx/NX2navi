from pathlib import Path
d = Path('build/private-buffer-source')
p = d/'tests/indirect_span_capture_check.py'
s = p.read_text()
s = s.replace('expected_end = source.index("\\n}", expected) + 2',
'''expected_end = source.index("\\n}", expected) + 2
protected = source.index("typedef struct {\\n    const VkMemSpanCapture *span;")
protected_end = source.index("static uint32_t copy_pool_host_intervals(", protected)
host_write = (ROOT / "runtime/resource_host_write.c").read_text()
slice_start = host_write.index("uint32_t resource_host_interval_slice(")
slice_end = host_write.index("\\n}", slice_start) + 2''')
s = s.replace('#include "resource_core_registry.h"', '#define RC_REGISTRY_SINGLE_THREADED 1\n#include "resource_core_registry.c"')
s = s.replace('    void *alloc;\n    RcBackingId backing;', '    void *alloc, *smap;\n    RcBackingId backing;')
s = s.replace('MS_ON,VK_MCLS_DEVICE };','MS_ON,VK_MCLS_DEVICE,VK_MCLS_HOST_CACHED,VK_MCLS_HOST_UNC };')
declarations = (d/'runtime/vk.h').read_text().split('typedef enum {\n    VK_EXEC_HOST_INPUT_READY,',1)[1].split('VkExecHostInputResult vk_exec_host_input_begin',1)[0]
s = s.replace('"""\ncases = r"""',
'''typedef enum {
    VK_EXEC_HOST_INPUT_READY,'''+declarations+'''
static RcRegistry *registry;
static RcRegistryPosition position;
static int stop, readable=1, read_held;
static uint64_t replace_on_release;
static RcBackingId replacement_backing;
static RcRegistry *rc_registry_runtime(void){return registry;}
static RcRegistryPosition vk_exec_resource_position(void){return position;}
static int vk_sync_stopping(void){return stop;}
static int vk_device_is_lost(void){return 0;}
static void rt_fatal(const char *msg){fprintf(stderr,"%s\\n",msg);abort();}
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
cases = r"""''')
s = s.replace('int main(void) {','''static void protected_cpu_input(void) {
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
    protected_cpu_input();''')
s=s.replace('source[expected:expected_end] + cases',
            'source[expected:expected_end] + "\\n" +\n                 host_write[slice_start:slice_end] + "\\n" + source[protected:protected_end] + cases')
s=s.replace('reused handles and release passed','reused handles, protected CPU cutoff and release passed')
p.write_text(s)
