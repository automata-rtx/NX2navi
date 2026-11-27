from pathlib import Path
import difflib
root=Path('.')
out=Path('build/private-storage-pointer-source')
patch=[]
def once(s,a,b):
 assert s.count(a)==1,(s.count(a),a[:135]);return s.replace(a,b,1)
def edit(name,fn):
 p=Path(name);a=p.read_text();b=fn(a);assert a!=b
 q=out/p;q.parent.mkdir(parents=True,exist_ok=True);q.write_text(b,encoding='utf-8')
 patch.extend(difflib.unified_diff(a.splitlines(keepends=True),b.splitlines(keepends=True),'a/'+name,'b/'+name))

def header(s):
 s=once(s,'    VK_EXEC_HOST_INPUT_CAPACITY,','    VK_EXEC_HOST_INPUT_CAPACITY,\n    VK_EXEC_HOST_INPUT_ABSENT,')
 a='void vk_exec_host_input_cancel(VkExecHostInputRead *);'
 return once(s,a,a+'''
// Translate an NVN storage pointer from its canonical logical bytes. Only a current host import with
// ordered, visible contents qualifies. This never represents a live mirror's native byte view.
VkExecHostInputResult vk_exec_host_pointer_read(uint64_t address, RcRegistryPosition, uint64_t *value);''')

def memory(s):
 s=once(s,'''VkExecHostInputResult vk_exec_host_input_begin(const VkMemSpanCapture *span, const VkMemSpan *selected,
                                              uint64_t address, uint64_t size, RcRegistryPosition position,
                                              VkExecHostInputRead *out) {''','''static VkExecHostInputResult host_input_begin(const VkMemSpanCapture *span, const VkMemSpan *selected,
                                              uint64_t address, uint64_t size, RcRegistryPosition position,
                                              VkExecHostInputRead *out, int logical_pointer) {''')
 s=once(s,'''    if (pool->kind != POOL_IMPORT || pool->smap || span->mirror_incarnation ||
        selected->alloc || nvn_gpu_only(address) ||''','''    if (pool->kind != POOL_IMPORT || (!logical_pointer && (pool->smap || span->mirror_incarnation)) ||
        selected->alloc || nvn_gpu_only(address) ||''')
 i=s.index('VkExecHostInputResult vk_exec_host_input_finish(')
 s=s[:i]+'''VkExecHostInputResult vk_exec_host_input_begin(const VkMemSpanCapture *span, const VkMemSpan *selected,
                                              uint64_t address, uint64_t size, RcRegistryPosition position,
                                              VkExecHostInputRead *out) {
    return host_input_begin(span, selected, address, size, position, out, 0);
}

'''+s[i:]
 i=s.index('uint32_t vk_mem_span_input_intervals(')
 s=s[:i]+'''VkExecHostInputResult vk_exec_host_pointer_read(uint64_t address, RcRegistryPosition position, uint64_t *value) {
    if (!value || !rc_registry_position_valid(position) || sizeof *value > UINT64_MAX - address)
        return VK_EXEC_HOST_INPUT_UNSUPPORTED;
    if (vk_sync_stopping() || vk_device_is_lost()) return VK_EXEC_HOST_INPUT_STOPPED;
    VkMemSpan selected;
    if (!vk_mem_lookup(address, sizeof *value, &selected)) return VK_EXEC_HOST_INPUT_ABSENT;
    if (nvn_gpu_only(address) || selected.alloc) return VK_EXEC_HOST_INPUT_UNSUPPORTED;
    RcRegistryResult captured;
    VkMemSpanCapture *span = span_capture_create(address, sizeof *value, &selected, 0, &captured);
    if (!span) return host_input_result(captured);
    // Translation consumes the logical pointer, not the raw bytes of a selected mirror descriptor. The
    // retained import still needs exact CPU visibility of every earlier overlapping GPU producer.
    VkExecHostInputRead input = {0};
    VkExecHostInputResult result = host_input_begin(span, &selected, address, sizeof *value, position, &input, 1);
    if (result == VK_EXEC_HOST_INPUT_READY) {
        uint64_t sampled;
        memcpy(&sampled, input.bytes, sizeof sampled);
        result = vk_exec_host_input_finish(&input);
        if (result == VK_EXEC_HOST_INPUT_READY) *value = sampled;
    }
    vk_mem_span_capture_release(&span);
    return result;
}

'''+s[i:]
 return s

def draw(s):
 a='''    // Non-inline pointer tables are still the legacy storage provider. They never retry after a claimed
    // inline producer loses its exact mapping or write order.
    VkMemSpan sp;
    if (vk_mem_lookup(address, sizeof *out, &sp)) memcpy(out, (const void *)(uintptr_t)address, sizeof *out);
    return 1;'''
 return once(s,a,'''    if (ubo) return uniform_pointer_value(ex, b, offset, out);
    VkExecHostInputResult proof = vk_exec_host_pointer_read(address, vk_exec_resource_position(), out);
    return proof == VK_EXEC_HOST_INPUT_READY || proof == VK_EXEC_HOST_INPUT_ABSENT;''')

def fixture(s):
 s=once(s,'    VK_EXEC_HOST_INPUT_CAPACITY,','    VK_EXEC_HOST_INPUT_CAPACITY,\n    VK_EXEC_HOST_INPUT_ABSENT,')
 a='''    assert(!input.bytes&&!input.opaque&&!read_held);
    assert(rc_registry_write_cancel(registry,later)==RC_REGISTRY_OK);'''
 s=once(s,a,a+'''

    // The translated storage pointer needs logical bytes. A coherent current import can supply them even
    // when the native GPU span uses a shadow or mirror, provided actual earlier GPU writes settled.
    const uint64_t pointer_address=read-1, pointer=UINT64_C(0x64321abcde50);
    memcpy((void *)(uintptr_t)pointer_address,&pointer,sizeof pointer);
    uint64_t observed=0;
    imported.smap=storage;
    assert(vk_exec_host_input_begin(span,&selected,read,bytes,position,&input)==VK_EXEC_HOST_INPUT_UNSUPPORTED);
    assert(vk_exec_host_pointer_read(pointer_address,position,&observed)==VK_EXEC_HOST_INPUT_READY&&observed==pointer);
    imported.smap=NULL;
    RcRegistryWrite authored;
    assert(rc_registry_write_begin(registry,target,RC_REGISTRY_BUFFER,&authored)==RC_REGISTRY_OK);
    assert(rc_registry_write_submit(registry,authored,3)==RC_REGISTRY_OK);
    observed=1;
    assert(vk_exec_host_pointer_read(pointer_address,position,&observed)==VK_EXEC_HOST_INPUT_BLOCKED&&observed==1);
    assert(rc_registry_write_complete(registry,authored,0)==RC_REGISTRY_OK);
    assert(vk_exec_host_pointer_read(pointer_address,position,&observed)==VK_EXEC_HOST_INPUT_BLOCKED&&observed==1);
    uint64_t changed=pointer^UINT64_C(0x0000010000000000);
    memcpy((void *)(uintptr_t)pointer_address,&changed,sizeof changed);
    assert(rc_registry_reconcile_cpu(registry,target)==RC_REGISTRY_OK);
    assert(vk_exec_host_pointer_read(pointer_address,position,&observed)==VK_EXEC_HOST_INPUT_READY&&observed==changed);
    assert(!read_held&&!registry->active_gpu_captures);''')
 a='''    assert(vk_exec_host_input_begin(span,&selected,read,bytes,position,&input)==VK_EXEC_HOST_INPUT_STALE);
    assert(!input.bytes&&!input.opaque&&!read_held&&!registry->active_gpu_captures);'''
 s=once(s,a,a+'''
    assert(vk_exec_host_pointer_read(pointer_address,position,&observed)==VK_EXEC_HOST_INPUT_STALE&&observed==changed);
    assert(vk_exec_host_pointer_read(address-8,position,&observed)==VK_EXEC_HOST_INPUT_ABSENT&&observed==changed);''')
 a='    assert(vk_mem_span_record_input(inputs[0],&exact));\n    assert(lookups==25); // Exact record path never resolves guest VA again.'
 return once(s,a,'''    int before_record=lookups;
    assert(vk_mem_span_record_input(inputs[0],&exact));
    assert(lookups==before_record); // Exact record path never resolves guest VA again.
    uint64_t device_value=42;
    assert(vk_exec_host_pointer_read(args,position,&device_value)==VK_EXEC_HOST_INPUT_UNSUPPORTED&&device_value==42);''')

edit('runtime/vk.h',header)
edit('runtime/vk_memory.c',memory)
edit('runtime/vk_exec_draw.c',draw)
edit('tests/indirect_span_capture_check.py',fixture)
(out/'reviewed.patch').write_bytes(''.join(patch).encode())
