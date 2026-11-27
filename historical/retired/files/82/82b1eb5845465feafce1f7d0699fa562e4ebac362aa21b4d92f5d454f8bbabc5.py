from pathlib import Path
import difflib
base=Path('build/private-inline-native-proof');patch=[]
def once(s,a,b):
 assert s.count(a)==1,(s.count(a),a[:120]);return s.replace(a,b,1)
def edit(name,fn):
 p=Path(name);a=p.read_text();b=fn(a);assert a!=b
 dest=base/p;dest.parent.mkdir(parents=True,exist_ok=True);dest.write_text(b,encoding='utf-8')
 patch.extend(difflib.unified_diff(a.splitlines(keepends=True),b.splitlines(keepends=True),'a/'+name,'b/'+name))

def header(s):
 a='VkExecUniformUpdateRead upd_read_uniform(const VkExec *, uint64_t address, uint64_t bytes, void *out);'
 return once(s,a,a+'''
// A whole native descriptor may consume an inline write only if that write fully covers the selected
// backing and provider at this read position. The caller keeps the exact span through native binding.
VkExecUniformUpdateRead vk_exec_uniform_update_native(const VkExec *, uint64_t address, uint64_t size,
                                                      const VkMemSpan *, const VkMemSpanCapture *);''')

def draw(s):
 a='''VkExecUniformUpdateRead upd_read_uniform(const VkExec *ex, uint64_t address, uint64_t bytes, void *out) {
    if (UPD.fence != ex->fence || !UPD.n || !bytes || bytes > UINT64_MAX - address) return VK_EXEC_UNIFORM_UPDATE_NONE;
    uint32_t top = vk_exec_upd_top(UPD.n);
    VkMemSpan span = {0};
    VkMemSpanCapture *hold = NULL;
    uint32_t count = 0;
    RcInterval *ranges = NULL;
    if (vk_mem_span_native_input(address, bytes, 0, &span, &hold) == RC_REGISTRY_OK)
        count = vk_mem_span_input_intervals(hold, address, bytes, &ranges);'''
 s=once(s,a,'''static VkExecUniformUpdateRead upd_resolve(const VkExec *ex, uint64_t address, uint64_t bytes,
                                         const VkMemSpan *span, const VkMemSpanCapture *hold, void *out) {
    if (UPD.fence != ex->fence || !UPD.n || !bytes || bytes > UINT64_MAX - address) return VK_EXEC_UNIFORM_UPDATE_NONE;
    uint32_t top = vk_exec_upd_top(UPD.n);
    RcInterval *ranges = NULL;
    uint32_t count = span && hold ? vk_mem_span_input_intervals(hold, address, bytes, &ranges) : 0;''')
 s=once(s,'upd_match(entry, &span, ranges, count, address, bytes, &offset)',
          'upd_match(entry, span, ranges, count, address, bytes, &offset)')
 s=once(s,'''            if (!UPD.watched || !vk_mem_span_capture_current(hold, &span) ||
                rc_registry_read_produced_at(rc_registry_runtime(), ranges, count, entry->written, read) != RC_REGISTRY_OK ||
                !vk_mem_span_capture_current(hold, &span)) result = VK_EXEC_UNIFORM_UPDATE_STALE;
            else memcpy(out, entry->data + offset, (size_t)bytes);''','''            if (!UPD.watched || !vk_mem_span_capture_current(hold, span) ||
                rc_registry_read_produced_at(rc_registry_runtime(), ranges, count, entry->written, read) != RC_REGISTRY_OK ||
                !vk_mem_span_capture_current(hold, span)) result = VK_EXEC_UNIFORM_UPDATE_STALE;
            else if (out) memcpy(out, entry->data + offset, (size_t)bytes);''')
 return once(s,'''    free(ranges);
    vk_mem_span_capture_release(&hold);
    return result;
}

static int uniform_pointer_value''','''    free(ranges);
    return result;
}

VkExecUniformUpdateRead upd_read_uniform(const VkExec *ex, uint64_t address, uint64_t bytes, void *out) {
    if (UPD.fence != ex->fence || !UPD.n || !bytes || bytes > UINT64_MAX - address) return VK_EXEC_UNIFORM_UPDATE_NONE;
    VkMemSpan span = {0};
    VkMemSpanCapture *hold = NULL;
    vk_mem_span_native_input(address, bytes, 0, &span, &hold);
    VkExecUniformUpdateRead result = upd_resolve(ex, address, bytes, &span, hold, out);
    vk_mem_span_capture_release(&hold);
    return result;
}

VkExecUniformUpdateRead vk_exec_uniform_update_native(const VkExec *ex, uint64_t address, uint64_t bytes,
                                                      const VkMemSpan *span, const VkMemSpanCapture *hold) {
    return upd_resolve(ex, address, bytes, span, hold, NULL);
}

static int uniform_pointer_value''')

def fixture(s):
 s=s.replace('vk_mem_span_capture_current(VkMemSpanCapture *capture,','vk_mem_span_capture_current(const VkMemSpanCapture *capture,')
 s=s.replace('vk_mem_span_input_intervals(VkMemSpanCapture *capture,','vk_mem_span_input_intervals(const VkMemSpanCapture *capture,')
 a='''    assert(upd_read_uniform(&ex,0x2004,8,bytes)==VK_EXEC_UNIFORM_UPDATE_READY && !memcmp(bytes,command.data+4,8));'''
 s=once(s,a,a+'''
    VkMemSpan bound;
    VkMemSpanCapture *held=NULL;
    OK(vk_mem_span_native_input(0x2000,16,0,&bound,&held));
    assert(vk_exec_uniform_update_native(&ex,0x2000,16,&bound,held)==VK_EXEC_UNIFORM_UPDATE_READY);
    VkMemSpan wrong=bound;wrong.buffer++;
    assert(vk_exec_uniform_update_native(&ex,0x2000,16,&wrong,held)==VK_EXEC_UNIFORM_UPDATE_STALE);
    vk_mem_span_capture_release(&held);
    OK(vk_mem_span_native_input(0x2000,20,0,&bound,&held));
    assert(vk_exec_uniform_update_native(&ex,0x2000,20,&bound,held)==VK_EXEC_UNIFORM_UPDATE_STALE);
    vk_mem_span_capture_release(&held);''')
 a='''    position.ordinal=8;assert(upd_read_uniform(&ex,0x2004,8,bytes)==VK_EXEC_UNIFORM_UPDATE_READY);
    position.ordinal=10;assert(upd_read_uniform(&ex,0x2004,8,bytes)==VK_EXEC_UNIFORM_UPDATE_STALE);
    OK(rc_registry_write_cancel(r,interferes));
    assert(upd_read_uniform(&ex,0x2004,8,bytes)==VK_EXEC_UNIFORM_UPDATE_READY);'''
 return once(s,a,'''    position.ordinal=8;assert(upd_read_uniform(&ex,0x2004,8,bytes)==VK_EXEC_UNIFORM_UPDATE_READY);
    OK(vk_mem_span_native_input(0x2000,16,0,&bound,&held));
    assert(vk_exec_uniform_update_native(&ex,0x2000,16,&bound,held)==VK_EXEC_UNIFORM_UPDATE_READY);
    position.ordinal=10;assert(upd_read_uniform(&ex,0x2004,8,bytes)==VK_EXEC_UNIFORM_UPDATE_STALE);
    assert(vk_exec_uniform_update_native(&ex,0x2000,16,&bound,held)==VK_EXEC_UNIFORM_UPDATE_STALE);
    OK(rc_registry_write_cancel(r,interferes));
    assert(upd_read_uniform(&ex,0x2004,8,bytes)==VK_EXEC_UNIFORM_UPDATE_READY);
    assert(vk_exec_uniform_update_native(&ex,0x2000,16,&bound,held)==VK_EXEC_UNIFORM_UPDATE_READY);
    vk_mem_span_capture_release(&held);''')

edit('runtime/vk_exec.h',header)
edit('runtime/vk_exec_draw.c',draw)
edit('tests/inline_uniform_backing_check.py',fixture)
(base/'reviewed.patch').write_bytes(''.join(patch).encode())
