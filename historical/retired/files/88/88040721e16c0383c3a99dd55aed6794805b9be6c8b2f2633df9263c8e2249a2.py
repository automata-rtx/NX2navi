from pathlib import Path
import difflib,hashlib,json
base=Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-world/worktree-frozen")
stage=Path("build/private-device-pointer-attribution")
changes={}
def edit(name,s,index,replacements):
    i=s.index(index)
    start,s=s[:i],s[i:]
    for a,b in replacements:
        assert s.count(a)==1,(name,s.count(a),a)
        s=s.replace(a,b,1)
    return start+s
p='runtime/vk_exec.c'
q='runtime/vk_exec_draw.c'
def core(s):
    return edit(p,s,'static int device_pointer_current(',[
('''static int device_pointer_current(const VkMemSpan *span, const VkMemSpanCapture *capture,
                                  const RcInterval *ranges, uint32_t count, RcRegistryPosition read) {
    return !rc_registry_position_compare(read, vk_exec_resource_position()) &&
        vk_mem_span_capture_current(capture, span) &&
        rc_registry_read_device_buffer_at(rc_registry_runtime(), ranges, count, read) == RC_REGISTRY_OK;
}''',
'''static int device_pointer_current(const VkMemSpan *span, const VkMemSpanCapture *capture,
                                  const RcInterval *ranges, uint32_t count, RcRegistryPosition read) {
    RcRegistryPosition actual = vk_exec_resource_position();
    int ordered = !rc_registry_position_compare(read, actual);
    int mapped = ordered && vk_mem_span_capture_current(capture, span);
    RcRegistryResult proof = mapped ? rc_registry_read_device_buffer_at(rc_registry_runtime(), ranges, count, read) :
                                      RC_REGISTRY_INVALID;
    if (proof == RC_REGISTRY_OK) return 1;
    rt_log("vk: device pointer source proof refused at %llu/%llu actual %llu/%llu mapped %d proof %d backing %llu:%#llx+%#llx",
           (unsigned long long)read.scene, (unsigned long long)read.ordinal, (unsigned long long)actual.scene,
           (unsigned long long)actual.ordinal, mapped, proof, (unsigned long long)ranges[0].range.backing,
           (unsigned long long)ranges[0].range.offset, (unsigned long long)ranges[0].range.size);
    if (proof == RC_REGISTRY_BLOCKED) {
        RcRegistryReadBlocker blocker;
        if (rc_registry_diagnose_read_blocker(rc_registry_runtime(), ranges[0].range, read, &blocker))
            rt_log("vk: device pointer blocker %d guard %u kind %d state %d producer %llu/%llu",
                   blocker.reason, blocker.guard_reason, blocker.sample.kind, blocker.sample.state,
                   (unsigned long long)blocker.origin_position.scene, (unsigned long long)blocker.origin_position.ordinal);
    }
    return 0;
}'''),
('''        !rc_registry_provisional_read_current(rc_registry_runtime(), read)) return VK_SYNC_PROGRESS_UNAVAILABLE;''',
'''        !rc_registry_provisional_read_current(rc_registry_runtime(), read)) {
        rt_log("vk: device pointer recorder gate refused %#llx at %llu/%llu: owner %d worker %u class %d allocation %d intervals %u align %d",
               (unsigned long long)address, (unsigned long long)read.scene, (unsigned long long)read.ordinal,
               x_cur == ex, (unsigned)rw_chunk, span ? span->cls : -1, span && span->alloc, count,
               span ? (int)(span->offset & 3) : -1);
        return VK_SYNC_PROGRESS_UNAVAILABLE;
    }'''),
('''        if (staged == VK_ERROR_DEVICE_LOST) vk_device_lost_check(staged, "preparing ordered storage pointer readback");''',
'''        if (staged != VK_SUCCESS) rt_log("vk: device pointer staging refused (%d)", (int)staged);
        if (staged == VK_ERROR_DEVICE_LOST) vk_device_lost_check(staged, "preparing ordered storage pointer readback");'''),
('''    VkSyncProgressResult progress = vk_exec_graphics_pool_progress(ex, 0);
    if (progress == VK_SYNC_PROGRESS_COMPLETE) {''',
'''    VkSyncProgressResult progress = vk_exec_graphics_pool_progress(ex, 0);
    if (progress != VK_SYNC_PROGRESS_COMPLETE)
        rt_log("vk: device pointer native progress refused (%d)", progress);
    if (progress == VK_SYNC_PROGRESS_COMPLETE) {'''),
('''        else vk_device_lost_check(visible, "invalidating ordered storage pointer readback");''',
'''        else {
            rt_log("vk: device pointer native visibility refused (%d)", (int)visible);
            vk_device_lost_check(visible, "invalidating ordered storage pointer readback");
        }''')
])
def draw(s):
    j=s.index('static VkExecGraphicsResult dispatch_device_pointers_prepare(')
    k=s.index('void vk_exec_dispatch_validate(',j)
    x=edit(q,s[j:k],'static VkExecGraphicsResult dispatch_device_pointers_prepare(',[
('''        if (vk_mem_span_native_input(address, size, 0, &pointer.span, &pointer.capture) != RC_REGISTRY_OK)
            return VK_EXEC_GRAPHICS_UNAVAILABLE;''',
'''        RcRegistryResult captured = vk_mem_span_native_input(address, size, 0, &pointer.span, &pointer.capture);
        if (captured != RC_REGISTRY_OK) {
            rt_log("vk: dispatch device pointer backing %#llx was refused (%d)", (unsigned long long)address, captured);
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        }'''),
('''        if (staged != VK_SYNC_PROGRESS_COMPLETE) {
            vk_mem_span_capture_release''',
'''        if (staged != VK_SYNC_PROGRESS_COMPLETE) {
            rt_log("vk: dispatch device pointer %#llx at %llu/%llu did not complete (%d), intervals %u, native class %d",
                   (unsigned long long)address, (unsigned long long)pointer.read.scene, (unsigned long long)pointer.read.ordinal,
                   staged, pointer.count, pointer.span.cls);
            vk_mem_span_capture_release'''),
('''    if (result == VK_EXEC_GRAPHICS_READY && !dispatch_read_current(ex, dispatch)) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    return result;''',
'''    if (result == VK_EXEC_GRAPHICS_READY && !dispatch_read_current(ex, dispatch)) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    if (dispatch->selection->pointer_count && result != VK_EXEC_GRAPHICS_READY)
        rt_log("vk: dispatch preparation after retained device pointer refused (%d)", result);
    return result;''')
])
    return s[:j]+x+s[k:]
parts=[]
for name,fn in ((p,core),(q,draw)):
    src=(base/name).read_bytes()
    a=src.decode().replace("\r\n","\n")
    b=fn(a)
    new=b.replace("\n","\r\n" if b"\r\n" in src else "\n").encode()
    (stage/name).write_bytes(new)
    changes[name]={"input":hashlib.sha256(src).hexdigest(),"replacement":hashlib.sha256(new).hexdigest()}
    parts.extend(difflib.unified_diff(a.splitlines(keepends=True),b.splitlines(keepends=True),'a/'+name,'b/'+name))
patch=''.join(parts).encode()
(stage/'on-666e7a5d.patch').write_bytes(patch)
(stage/'hashes.json').write_text(json.dumps({'patch':hashlib.sha256(patch).hexdigest(),'sources':changes},indent=2)+'\n')
