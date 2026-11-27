from pathlib import Path
p=Path('build/private-storage-spans/runtime/vk_exec_draw.c')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)

one('''static void note_written(VkExec *ex, uint64_t addr, uint64_t size, const VkMemSpan *span) {
    CbRes *r = cb_res(ex);
    int visible = vk_mem_cpu_visible_span(span, addr, size);''','''static void note_buffer_written(VkExec *ex, uint64_t addr, uint64_t size, const VkMemSpan *span,
                                int visible, const RcInterval *captured, uint32_t captured_count) {
    CbRes *r = cb_res(ex);''')
one('''    uint32_t count = canonical ? vk_mem_writer_intervals(span, addr, size, &intervals) : 0;
    int canonical_declared = count && resource_effects_buffer_prepare_intervals(intervals, count, visible);''',
    '''    uint32_t count = captured ? captured_count : canonical ? vk_mem_writer_intervals(span, addr, size, &intervals) : 0;
    int canonical_declared = count &&
        resource_effects_buffer_prepare_intervals(captured ? captured : intervals, count, visible);''')
one('''        if ((!declared && !w->authority.id) ||
            (canonical && !canonical_declared && !w->host.tickets && !w->host.guard.id)) continue;''',
    '''        if (captured && (!declared || !canonical_declared)) continue;
        if ((!declared && !w->authority.id) ||
            (canonical && !canonical_declared && !w->host.tickets && !w->host.guard.id)) continue;''')
one('''    if (canonical) w->host = resource_host_write_prepare(intervals, count, RC_REGISTRY_BUFFER, canonical_declared);''',
    '''    if (captured && !canonical_declared) {
        intervals = calloc(count, sizeof *intervals);
        if (intervals) memcpy(intervals, captured, count * sizeof *intervals);
        else count = 0;
    }
    if (canonical && (!captured || !canonical_declared))
        w->host = resource_host_write_prepare(intervals, count, RC_REGISTRY_BUFFER, canonical_declared);''')
one('''    vk_mem_gpu_pending(addr, size);
}

static void cancel_unrecorded_writes(VkExec *ex) {''','''    vk_mem_gpu_pending(addr, size);
}

static void note_written(VkExec *ex, uint64_t addr, uint64_t size, const VkMemSpan *span) {
    note_buffer_written(ex, addr, size, span, vk_mem_cpu_visible_span(span, addr, size), NULL, 0);
}

static void cancel_unrecorded_writes(VkExec *ex) {''')
one('''    const uint8_t *bytes;
    int immutable,written;
} EffectStorageCapture;''','''    const uint8_t *bytes;
    const GfxShaderRes *resource;
    VkMemSpanCapture *native;
    RcInterval *mapped;
    uint32_t mapped_count;
    int immutable,written,visible,recorded;
} EffectStorageCapture;''')
one('''    uint32_t storage_count,storage_capacity;
    RcRegistryPosition read_position;''','''    uint32_t storage_count,storage_capacity,native_storage;
    RcRegistryPosition read_position;''')
p.write_text(s)
