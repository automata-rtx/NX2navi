from pathlib import Path
import difflib
root=Path('.')
out=root/'build/private-inline-update-backing'
patch=[]
def edit(name,fn):
 a=(root/name).read_text(); b=fn(a); assert a!=b
 p=out/name;p.parent.mkdir(parents=True,exist_ok=True);p.write_text(b,encoding='utf-8',newline='\n')
 patch.extend(difflib.unified_diff(a.splitlines(keepends=True),b.splitlines(keepends=True),'a/'+name,'b/'+name))
def once(s,a,b):
 assert s.count(a)==1,(s.count(a),a[:120]);return s.replace(a,b,1)

def header(s):
 return once(s,'''VkResult vk_exec_draw_update_prepare(VkExec *ex, const p_update_ub *op, VkDrawScratchUpdate **out,
                                    RcVmaDependency *dependency);''','''typedef struct {
    VkMemSpan span;
    VkMemSpanCapture *hold;
    RcInterval *writes;
    uint32_t count;
    int backed;
} VkExecUpdateDestination;
RcRegistryResult vk_exec_draw_update_select(const p_update_ub *, VkExecUpdateDestination *);
void vk_exec_draw_update_drop(VkExecUpdateDestination *);
VkResult vk_exec_draw_update_prepare(VkExec *ex, const p_update_ub *op, VkExecUpdateDestination *,
                                     VkDrawScratchUpdate **out, RcVmaDependency *dependency);''')

def draw(s):
 s=once(s,'''    uint32_t opcode;
    int fresh, protected_span;
};''','''    uint32_t opcode;
    int fresh, protected_span, declared;
    VkExecUpdateDestination destination;
};''')
 s=once(s,'''    UpdateSlab *unused = r->update_pending.fresh ? r->update_pending.slab : NULL;
    r->update_pending =''','''    UpdateSlab *unused = r->update_pending.fresh ? r->update_pending.slab : NULL;
    vk_exec_draw_update_drop(&r->update_pending.destination);
    r->update_pending =''')
 mark='static VkResult scratch_grant_prepare('
 i=s.index(mark)
 s=s[:i]+'''void vk_exec_draw_update_drop(VkExecUpdateDestination *destination) {
    vk_mem_span_capture_release(&destination->hold);
    free(destination->writes);
    *destination = (VkExecUpdateDestination){0};
}

RcRegistryResult vk_exec_draw_update_select(const p_update_ub *update, VkExecUpdateDestination *destination) {
    if (!update->size || !update->dst) return RC_REGISTRY_OK;
    if (update->size > UINT64_MAX - update->dst) return RC_REGISTRY_INVALID;
    // UpdateUniformBuffer previously picked an already-installed mirror. Before scratch admission it can
    // commit to the same cold import for this scene without creating a mirror or changing the GPA table.
    RcRegistryResult result = vk_mem_span_prepare_native_input(update->dst, update->size, 0, VK_MEM_MIRROR_IMPORT,
                                                               &destination->span, &destination->hold);
    if (result == RC_REGISTRY_UNSUPPORTED) {
        VkMemSpan compatibility;
        destination->backed = vk_mem_lookup(update->dst, update->size, &compatibility);
        return RC_REGISTRY_OK;
    }
    if (result != RC_REGISTRY_OK) return result;
    destination->backed = 1;
    destination->count = vk_mem_span_input_intervals(destination->hold, update->dst, update->size,
                                                     &destination->writes);
    if (!destination->count) {
        vk_exec_draw_update_drop(destination);
        return RC_REGISTRY_CAPACITY;
    }
    return RC_REGISTRY_OK;
}

'''+s[i:]
 s=once(s,'''                                      uint64_t requested, VkDrawScratchUpdate **grant, RcVmaDependency *dependency) {''','''                                      uint64_t requested, VkExecUpdateDestination *destination,
                                      VkDrawScratchUpdate **grant, RcVmaDependency *dependency) {''')
 s=once(s,'''    VkMemSpan destination;
    if (opcode == OP_DRAW || vk_mem_lookup(dst, requested, &destination)) {''','''    if (destination && destination->hold && !vk_mem_span_capture_current(destination->hold, &destination->span))
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!destination || destination->backed) {''')
 s=once(s,'''    // An unbacked update destination is a no-op at its preparation boundary. No buffer
    // lookup or payload copy from a refused attempt survives a pressure wait.''','''    // A hole owns no scratch. A backed update carries its selected incarnation through a refused
    // attempt and through actual output declaration. Guest command bytes remain in the recording.''')
 s=once(s,'''    *grant = &r->update_pending;
    return VK_SUCCESS;
}

VkResult vk_exec_draw_update_prepare(VkExec *ex, const p_update_ub *u, VkDrawScratchUpdate **grant,
                                     RcVmaDependency *dependency) {
    return scratch_grant_prepare(ex, OP_UPDATE_UB, u, u->dst, u->size, grant, dependency);
}''','''    if (destination) {
        r->update_pending.destination = *destination;
        *destination = (VkExecUpdateDestination){0};
    }
    *grant = &r->update_pending;
    return VK_SUCCESS;
}

VkResult vk_exec_draw_update_prepare(VkExec *ex, const p_update_ub *u, VkExecUpdateDestination *destination,
                                     VkDrawScratchUpdate **grant, RcVmaDependency *dependency) {
    return scratch_grant_prepare(ex, OP_UPDATE_UB, u, u->dst, u->size, destination, grant, dependency);
}''')
 s=once(s,'scratch_grant_prepare(ex, OP_DRAW, d, 0, nvn_generated_draw_index_bytes(d), grant, dependency);',
          'scratch_grant_prepare(ex, OP_DRAW, d, 0, nvn_generated_draw_index_bytes(d), NULL, grant, dependency);')
 s=once(s,'''static void update_emit(VkExec *ex, const p_update_ub *u, VkMemSpan sp, VkBuffer buffer, VkDeviceSize offset) {
    VK_MEM_PICK(sp);
    VkBufferCopy cp = {offset, sp.offset, u->size};
    note_written(ex, u->dst, u->size, &sp);''','''static void update_emit(VkExec *ex, const p_update_ub *u, VkMemSpan sp, VkExecUpdateDestination *destination,
                        VkBuffer buffer, VkDeviceSize offset) {
    if (destination->hold) {
        int visible = vk_mem_span_input_cpu_visible(destination->hold);
        note_buffer_written(ex, u->dst, u->size, &sp, visible, destination->writes, destination->count);
        vk_exec_record_native_input_provider(ex, &destination->hold);
    } else {
        VK_MEM_PICK(sp);
        note_written(ex, u->dst, u->size, &sp);
    }
    VkBufferCopy cp = {offset, sp.offset, u->size};''')
 s=once(s,'''    VkMemSpan destination;
    if ((!grant->slab && !grant->protected_span) || !vk_mem_resolve(u->dst, u->size, &destination)) {
        update_cancel_pending(r);
        warn_once(W_UB, "UpdateUniformBuffer to %#llx is not backed: dropped", (unsigned long long)u->dst);
        return;
    }
    VkBuffer buffer;''','''    VkExecUpdateDestination *selected = &grant->destination;
    VkMemSpan destination = selected->span;
    if (selected->hold) {
        int visible = vk_mem_span_input_cpu_visible(selected->hold);
        if (!grant->declared || !vk_mem_span_record_input(selected->hold, &destination) ||
            !resource_effects_buffer_prepare_intervals(selected->writes, selected->count, visible) ||
            !resource_effects_buffer_prepare(u->dst, u->size, visible)) {
            update_cancel_pending(r);
            vk_exec_required_graphics_unavailable(ex, OP_UPDATE_UB, "retained inline uniform destination changed");
            return;
        }
    } else if (!selected->backed || !vk_mem_resolve(u->dst, u->size, &destination)) {
        int newly_backed = !selected->backed && vk_mem_lookup(u->dst, u->size, &destination);
        update_cancel_pending(r);
        if (newly_backed)
            vk_exec_required_graphics_unavailable(ex, OP_UPDATE_UB, "unmapped inline uniform destination changed");
        else warn_once(W_UB, "UpdateUniformBuffer to %#llx is not backed: dropped", (unsigned long long)u->dst);
        return;
    }
    VkExecUpdateDestination ownership = *selected;
    VkBuffer buffer;''')
 s=once(s,'''    update_emit(ex, u, destination, buffer, offset);''','''    update_emit(ex, u, destination, &ownership, buffer, offset);
    vk_exec_draw_update_drop(&ownership);''')
 mark='void *vk_exec_effects_declare(VkExec *ex,uint32_t opcode,'
 i=s.index(mark)
 s=s[:i]+'''static RcRegistryResult update_declare(VkExec *ex, const p_update_ub *update, ResourceCommandEffects *effects) {
    if (!update->size) return RC_REGISTRY_OK;
    CbRes *r = update_current(ex);
    VkDrawScratchUpdate *grant = r ? &r->update_pending : NULL;
    if (!grant || grant->opcode != OP_UPDATE_UB || grant->payload != update || grant->ordinal != ex->resource_op)
        return RC_REGISTRY_INVALID;
    VkExecUpdateDestination *destination = &grant->destination;
    if (!destination->backed) return RC_REGISTRY_OK;
    if (!destination->hold) return RC_REGISTRY_UNSUPPORTED;
    if (!vk_mem_span_capture_current(destination->hold, &destination->span)) return RC_REGISTRY_STALE;
    RcRegistryResult result = resource_effects_add_intervals(effects, destination->writes, destination->count,
                                                             destination->writes, destination->count, RC_REGISTRY_BUFFER);
    if (result == RC_REGISTRY_OK) {
        RcSourceRange range = {RC_GUEST_COMPATIBILITY_BACKING, update->dst, update->size};
        resource_effects_add(effects, range, range, RC_REGISTRY_BUFFER);
        grant->declared = 1;
    }
    return result;
}

'''+s[i:]
 s=once(s,'''        RcRegistryResult transfer = opcode == OP_COPY_B2B || opcode == OP_CLEAR_BUF ?
            vk_exec_buffer_transfer_prepare(opcode, payload, &d->buffer_transfer) : RC_REGISTRY_UNSUPPORTED;
        if (transfer == RC_REGISTRY_OK) {''','''        RcRegistryResult transfer = RC_REGISTRY_UNSUPPORTED;
        if (opcode == OP_COPY_B2B || opcode == OP_CLEAR_BUF)
            transfer = vk_exec_buffer_transfer_prepare(opcode, payload, &d->buffer_transfer);
        else if (opcode == OP_UPDATE_UB) transfer = update_declare(ex, payload, d->commands);
        if (transfer == RC_REGISTRY_OK && d->buffer_transfer) {''')
 s=once(s,'''        } else if (transfer != RC_REGISTRY_UNSUPPORTED) {
            vk_exec_required_graphics_unavailable(ex, opcode, "buffer transfer backing capture unavailable");''','''        } else if (transfer != RC_REGISTRY_OK && transfer != RC_REGISTRY_UNSUPPORTED) {
            vk_exec_required_graphics_unavailable(ex, opcode, "buffer output backing capture unavailable");''')
 return s

def replay(s):
 a=s.index('static int prepare_ordered_scratch('); b=s.index('\n}\n',a)+3
 x=s[a:b]
 x=once(x,'''    const char *operation = update ? "UpdateUniformBuffer" : "generated draw indices";''','''    const char *operation = update ? "UpdateUniformBuffer" : "generated draw indices";
    if (vk_sync_stopping() || vk_device_is_lost()) return 0;
    VkExecUpdateDestination destination = {0};
    if (update && vk_exec_draw_update_select(payload, &destination) != RC_REGISTRY_OK) {
        vk_exec_required_graphics_unavailable(ex, h->op, "inline uniform destination capture unavailable");
        return 0;
    }''')
 x=once(x,'        if (vk_sync_stopping() || vk_device_is_lost()) return 0;', '        if (vk_sync_stopping() || vk_device_is_lost()) break;')
 x=once(x,'vk_exec_draw_update_prepare(ex, payload, grant, &dependency)','vk_exec_draw_update_prepare(ex, payload, &destination, grant, &dependency)')
 x=once(x,'            *grant = NULL;\n            return 0;', '            *grant = NULL;\n            break;')
 x=once(x,'''        if (result != VK_NOT_READY)
            rt_fatal''','''        if (result != VK_NOT_READY) {
            int stale_destination = update && destination.hold &&
                !vk_mem_span_capture_current(destination.hold, &destination.span);
            vk_exec_draw_update_drop(&destination);
            if (stale_destination) {
                vk_exec_required_graphics_unavailable(ex, h->op, "inline uniform destination changed during scratch preparation");
                return 0;
            }
            rt_fatal''')
 x=once(x,'                     operation, (unsigned long long)bytes, (int)result);','                     operation, (unsigned long long)bytes, (int)result);\n        }')
 x=once(x,'if (advanced == VK_SYNC_PROGRESS_STOPPED || vk_sync_stopping() || vk_device_is_lost()) return 0;',
         'if (advanced == VK_SYNC_PROGRESS_STOPPED || vk_sync_stopping() || vk_device_is_lost()) break;')
 x=once(x,'                vk_sync_stopping() || vk_device_is_lost()) return 0;', '                vk_sync_stopping() || vk_device_is_lost()) break;')
 x=once(x,'if (advanced == VK_SYNC_PROGRESS_STOPPED) return 0;', 'if (advanced == VK_SYNC_PROGRESS_STOPPED) break;\n        vk_exec_draw_update_drop(&destination);')
 x=x[:-2]+'''    vk_exec_draw_update_drop(&destination);
    return 0;
}
'''
 return s[:a]+x+s[b:]

edit('runtime/vk_exec.h',header)
edit('runtime/vk_exec_draw.c',draw)
edit('runtime/vk_exec.c',replay)
(out/'destination.patch').write_bytes(''.join(patch).encode())
