from pathlib import Path
from hashlib import sha256
from difflib import unified_diff
import json
base=Path('build/private-buffer-producer')
changes={
'runtime/resource_command_effects.h':[
    ('''int resource_effects_buffer_prepare_intervals(const RcInterval *, uint32_t count, int cpu_visible);''',
'''int resource_effects_buffer_prepare_intervals(const RcInterval *, uint32_t count, int cpu_visible);
void resource_effects_buffer_prepare_native(const RcInterval *, uint32_t count, uint64_t address,
                                            RcRegistryBufferLocation);''')],
'runtime/resource_command_effects.c':[
    ('''    int prepared, recorded, visible, owned;
} EffectActual;''',
'''    int prepared, recorded, visible, owned;
    RcRegistryBufferLocation native_buffer;
    int native_buffer_conflict;
} EffectActual;'''),
    ('''void resource_effects_buffers_commit(void) {
    for (EffectClaim *c=current?current->claims:NULL;c;c=c->next)
        if (c->kind==RC_REGISTRY_BUFFER)
            for (EffectActual *a=c->actual;a;a=a->next) if (a->prepared) a->recorded=1;
}''',
'''void resource_effects_buffer_prepare_native(const RcInterval *intervals, uint32_t count, uint64_t address,
                                            RcRegistryBufferLocation location) {
    if (!current || !location.allocation) return;
    for (EffectClaim *c=current->claims;c;c=c->next) {
        if (c->kind!=RC_REGISTRY_BUFFER || c->opaque || !c->effect.mapping || !c->ticket.id) continue;
        for (uint32_t i=0;i<count;i++) {
            if (!contains(intervals[i],c->effect) || c->effect.address<address) continue;
            uint64_t delta=c->effect.address-address;
            if (delta>UINT64_MAX-location.offset) continue;
            for (EffectActual *a=c->actual;a;a=a->next) {
                if (a->prepared && a->interval.address==c->effect.address &&
                    rc_range_equal(a->interval.range,c->effect.range)) {
                    RcRegistryBufferLocation tagged=location;
                    tagged.offset+=delta;
                    if (a->native_buffer.allocation && (a->native_buffer.allocation!=tagged.allocation ||
                        a->native_buffer.incarnation!=tagged.incarnation || a->native_buffer.offset!=tagged.offset))
                        a->native_buffer_conflict=1;
                    a->native_buffer=tagged;
                }
            }
        }
    }
}
void resource_effects_buffers_commit(void) {
    for (EffectClaim *c=current?current->claims:NULL;c;c=c->next)
        if (c->kind==RC_REGISTRY_BUFFER)
            for (EffectActual *a=c->actual;a;a=a->next) if (a->prepared) {
                if (!a->recorded && a->native_buffer.allocation && !a->native_buffer_conflict)
                    rc_registry_buffer_write_record(rc_registry_runtime(),c->ticket,
                        (RcRegistryBufferSpan){a->interval,a->native_buffer},current->position);
                a->recorded=1;
            }
}''')],
'runtime/vk.h':[
    ('''int vk_mem_span_input_cpu_visible(const VkMemSpanCapture *);''',
'''int vk_mem_span_input_cpu_visible(const VkMemSpanCapture *);
// Value identity only, from this exact original allocation rather than a new VA selection.
int vk_mem_span_buffer_location(const VkMemSpanCapture *, const VkMemSpan *, RcRegistryBufferLocation *);
// The caller keeps the captured provider alive and proves/reuses the same span when recording the transfer.
RcRegistryResult vk_mem_span_buffer_fragments(const VkMemSpanCapture *, const VkMemSpan *,
    uint64_t address, uint64_t size, RcRegistryGpuCapture, RcRegistryPosition,
    RcRegistryBufferFragment *, uint32_t capacity, uint32_t *fragment_count);''')],
'runtime/vk_memory.c':[
    ('''uint32_t vk_mem_span_input_intervals(const VkMemSpanCapture *span, uint64_t address, uint64_t size,''',
'''int vk_mem_span_buffer_location(const VkMemSpanCapture *capture, const VkMemSpan *selected,
                                RcRegistryBufferLocation *location) {
    if (!location) return 0;
    *location = (RcRegistryBufferLocation){0};
    if (!capture || !capture->native_input || !selected) return 0;
    plat_mutex_lock_shared(&pool_lock);
    int current = span_capture_match(capture, selected);
    if (current)
        *location = (RcRegistryBufferLocation){capture->provider->publication, capture->mirror_incarnation,
                                              selected->offset};
    plat_mutex_unlock_shared(&pool_lock);
    return current && location->allocation;
}

RcRegistryResult vk_mem_span_buffer_fragments(const VkMemSpanCapture *capture, const VkMemSpan *selected,
    uint64_t address, uint64_t size, RcRegistryGpuCapture token, RcRegistryPosition read,
    RcRegistryBufferFragment *out, uint32_t capacity, uint32_t *fragment_count) {
    if (fragment_count) *fragment_count = 0;
    if (!fragment_count || !capture || !selected || (capacity && !out) || !size || size > UINT64_MAX - address ||
        address < capture->address || address - capture->address > capture->size ||
        size > capture->size - (address - capture->address) || rc_registry_position_compare(read, vk_exec_resource_position()))
        return RC_REGISTRY_INVALID;
    RcRegistryBufferLocation base;
    if (!vk_mem_span_buffer_location(capture, selected, &base)) return RC_REGISTRY_STALE;
    RcInterval *intervals = NULL;
    uint32_t count = vk_mem_span_input_intervals(capture, address, size, &intervals);
    RcRegistryBufferSpan *demand = count ? calloc(count, sizeof *demand) : NULL;
    if (!demand) {
        free(intervals);
        return count ? RC_REGISTRY_CAPACITY : RC_REGISTRY_UNSUPPORTED;
    }
    RcRegistryResult result = RC_REGISTRY_OK;
    uint64_t covered = address;
    const uint64_t end = address + size;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t delta = intervals[i].address - capture->address;
        if (intervals[i].address != covered || intervals[i].range.size > end - covered ||
            delta > UINT64_MAX - base.offset) { result = RC_REGISTRY_INVALID; break; }
        covered += intervals[i].range.size;
        demand[i] = (RcRegistryBufferSpan){intervals[i], {base.allocation, base.incarnation, base.offset + delta}};
    }
    if (covered != end) result = RC_REGISTRY_INVALID;
    uint32_t used = 0;
    RcRegistry *registry = rc_registry_runtime();
    if (result == RC_REGISTRY_OK)
        result = rc_registry_gpu_capture_buffer_fragments(registry, token, demand, count, read, out, capacity, &used);
    free(demand);
    free(intervals);
    if (result != RC_REGISTRY_OK) return result;
    if (!vk_mem_span_capture_current(capture, selected)) return RC_REGISTRY_STALE;
    if (used && !(nvn_gpu_only(address) && capture->provider->kind == POOL_PHYS)) {
        // A mirrored producer and donor share the same synchronization scene. A host-writable import can
        // only be copied from earlier work recorded into this still-unhanded native part; later host stores
        // could otherwise change an already executed output before the copy.
        int local_mirror = 0;
        if (base.incarnation) {
            plat_mutex_lock_shared(&pool_lock);
            local_mirror = span_capture_match(capture, selected) && capture->provider->acc_sub == msub;
            plat_mutex_unlock_shared(&pool_lock);
            if (!local_mirror) return RC_REGISTRY_STALE;
        }
        for (uint32_t i = 0; i < used; i++) {
            RcRegistryPosition output = out[i].output;
            if (output.scene != read.scene || (!local_mirror && !rc_registry_position_open(registry, output)))
                return RC_REGISTRY_UNSUPPORTED;
        }
    }
    *fragment_count = used;
    return RC_REGISTRY_OK;
}

uint32_t vk_mem_span_input_intervals(const VkMemSpanCapture *span, uint64_t address, uint64_t size,''')],
'runtime/vk_exec_xfer.c':[
    ('''            vk_exec_required_graphics_unavailable(ex, transfer->opcode, "retained buffer transfer span or write changed");
            return;
        }
    }
    transfer->recorded = 1;''',
'''            vk_exec_required_graphics_unavailable(ex, transfer->opcode, "retained buffer transfer span or write changed");
            return;
        }
        RcRegistryBufferLocation native;
        if (vk_mem_span_buffer_location(leg->destination_hold, &leg->destination, &native))
            resource_effects_buffer_prepare_native(leg->writes, leg->write_count, leg->dst, native);
    }
    transfer->recorded = 1;''')],
'runtime/vk_exec_draw.c':[
    ('''        note_buffer_written(ex, u->dst, u->size, &sp, visible, destination->writes, destination->count);
        vk_exec_record_native_input_provider(ex, &destination->hold);''',
'''        note_buffer_written(ex, u->dst, u->size, &sp, visible, destination->writes, destination->count);
        RcRegistryBufferLocation native;
        if (vk_mem_span_buffer_location(destination->hold, &sp, &native))
            resource_effects_buffer_prepare_native(destination->writes, destination->count, u->dst, native);
        vk_exec_record_native_input_provider(ex, &destination->hold);''')]}
digests={}
patch=[]
for name,edits in changes.items():
    source=Path(name).read_bytes()
    text=source.decode()
    change=text
    for anchor,substitute in edits:
        assert change.count(anchor)==1,(name,anchor)
        change=change.replace(anchor,substitute,1)
    path=base/'edit'/name
    path.parent.mkdir(parents=True,exist_ok=True)
    path.write_bytes(change.encode())
    digests[name]=[sha256(source).hexdigest(),sha256(path.read_bytes()).hexdigest()]
    patch.extend(unified_diff(text.splitlines(keepends=True),change.splitlines(keepends=True),'a/'+name,'b/'+name))
(base/'adapters.patch').write_bytes(''.join(patch).encode())
digests['patch']=sha256((base/'adapters.patch').read_bytes()).hexdigest()
(base/'adapter-hashes.json').write_text(json.dumps(digests,indent=2)+'\n')
print(json.dumps(digests,indent=2))
