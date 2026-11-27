from pathlib import Path
d=Path('build/private-storage-spans/runtime')
p=d/'vk.h'
s=p.read_text()
marker='int vk_mem_span_record_input(VkMemSpanCapture *, const VkMemSpan *);'
assert s.count(marker)==1
s=s.replace(marker,marker+'''
// Copy a subrange of the prepared provider's mapping. No current address rediscovery.
uint32_t vk_mem_span_input_intervals(const VkMemSpanCapture *, uint64_t address, uint64_t size, RcInterval **);
int vk_mem_span_input_cpu_visible(const VkMemSpanCapture *);''')
p.write_text(s)
p=d/'vk_memory.c'
s=p.read_text()
marker='static uint32_t copy_pool_host_intervals(const PoolRec *pool, uint64_t addr, uint64_t size, RcInterval **out) {'
assert s.count(marker)==1
s=s.replace(marker,'''uint32_t vk_mem_span_input_intervals(const VkMemSpanCapture *span, uint64_t address, uint64_t size,
                                     RcInterval **out) {
    *out = NULL;
    if (!span || !span->native_input || !size || address < span->address ||
        address - span->address >= span->size || size > span->size - (address - span->address)) return 0;
    const PoolRec *pool = span->window;
    if (pool->kind != POOL_IMPORT)
        return resource_host_interval_slice(span->device_intervals, span->device_count, address, size, out);
    const MemBackingCapture *mapping = span->host ? span->host : pool->host_backing;
    uint32_t mapped;
    const RcInterval *intervals = mem_backing_intervals(mapping, &mapped);
    return resource_host_interval_slice(intervals, mapped, address, size, out);
}

int vk_mem_span_input_cpu_visible(const VkMemSpanCapture *span) {
    const PoolRec *pool = span->window;
    return pool->kind == POOL_IMPORT && !pool->smap && !span->mirror_incarnation && !nvn_gpu_only(span->address);
}

'''+marker)
p.write_text(s)
