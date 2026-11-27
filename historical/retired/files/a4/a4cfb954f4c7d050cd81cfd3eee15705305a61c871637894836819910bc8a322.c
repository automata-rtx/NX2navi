typedef struct {
    const VkMemSpanCapture *span;
    RcRegistryPosition position;
    RcRegistryGpuCapture producer;
    uint32_t count;
    int mapped;
    RcSourceRange ranges[];
} HostInputRead;

static int host_input_range_compare(const void *left, const void *right) {
    const RcSourceRange *a = left, *b = right;
    if (a->backing != b->backing) return a->backing < b->backing ? -1 : 1;
    return a->offset < b->offset ? -1 : a->offset > b->offset;
}

static uint32_t host_input_range_normalize(RcSourceRange *ranges, uint32_t count) {
    if (count < 2) return count;
    qsort(ranges, count, sizeof *ranges, host_input_range_compare);
    uint32_t used = 1;
    for (uint32_t i = 1; i < count; i++) {
        RcSourceRange *previous = &ranges[used - 1], next = ranges[i];
        if (previous->backing == next.backing && next.offset <= previous->offset + previous->size) {
            uint64_t end = next.offset + next.size;
            if (end > previous->offset + previous->size) previous->size = end - previous->offset;
        } else ranges[used++] = next;
    }
    return used;
}

static VkExecHostInputResult host_input_result(RcRegistryResult result) {
    switch (result) {
    case RC_REGISTRY_OK: return VK_EXEC_HOST_INPUT_READY;
    case RC_REGISTRY_BLOCKED: return VK_EXEC_HOST_INPUT_BLOCKED;
    case RC_REGISTRY_STALE: return VK_EXEC_HOST_INPUT_STALE;
    case RC_REGISTRY_CAPACITY: case RC_REGISTRY_EXHAUSTED: return VK_EXEC_HOST_INPUT_CAPACITY;
    default: return VK_EXEC_HOST_INPUT_UNSUPPORTED;
    }
}

static VkExecHostInputResult host_input_current(const HostInputRead *read) {
    if (vk_sync_stopping() || vk_device_is_lost()) return VK_EXEC_HOST_INPUT_STOPPED;
    if (rc_registry_position_compare(read->position, vk_exec_resource_position()) ||
        !vk_mem_span_capture_current(read->span, NULL)) return VK_EXEC_HOST_INPUT_STALE;
    return host_input_result(rc_registry_gpu_capture_read_at(rc_registry_runtime(), read->producer,
                                                             read->ranges, read->count, read->position));
}

static void host_input_dispose(HostInputRead *read) {
    if (!read) return;
    if (read->mapped) mem_read_release();
    if (read->producer.id && rc_registry_gpu_capture_end(rc_registry_runtime(), &read->producer) != RC_REGISTRY_OK)
        rt_fatal("vk: protected host input lost its producer observation");
    free(read);
}

VkExecHostInputResult vk_exec_host_input_begin(const VkMemSpanCapture *span, const VkMemSpan *selected,
                                              uint64_t address, uint64_t size, RcRegistryPosition position,
                                              VkExecHostInputRead *out) {
    if (!out || out->opaque || out->bytes || !span || !selected || !size || size > UINT64_MAX - address ||
        address < span->address || address - span->address >= span->size ||
        size > span->size - (address - span->address) || !rc_registry_position_valid(position))
        return VK_EXEC_HOST_INPUT_UNSUPPORTED;
    if (vk_sync_stopping() || vk_device_is_lost()) return VK_EXEC_HOST_INPUT_STOPPED;
    const PoolRec *pool = span->window;
    if (pool->kind != POOL_IMPORT || pool->smap || span->mirror_incarnation ||
        selected->alloc || nvn_gpu_only(address) ||
        (selected->cls != VK_MCLS_HOST_CACHED && selected->cls != VK_MCLS_HOST_UNC))
        return VK_EXEC_HOST_INPUT_UNSUPPORTED;
    if (!vk_mem_span_capture_current(span, selected) ||
        rc_registry_position_compare(position, vk_exec_resource_position())) return VK_EXEC_HOST_INPUT_STALE;
    const MemBackingCapture *mapping = span->host ? span->host : pool->host_backing;
    uint32_t mapped;
    const RcInterval *intervals = mem_backing_intervals(mapping, &mapped);
    RcInterval *clipped;
    uint32_t count = resource_host_interval_slice(intervals, mapped, address, size, &clipped);
    if (!count || (uint64_t)count * sizeof(RcSourceRange) > SIZE_MAX - sizeof(HostInputRead)) {
        free(clipped);
        return VK_EXEC_HOST_INPUT_CAPACITY;
    }
    HostInputRead *read = calloc(1, sizeof *read + count * sizeof *read->ranges);
    if (!read) { free(clipped); return VK_EXEC_HOST_INPUT_CAPACITY; }
    read->span = span;
    read->position = position;
    for (uint32_t i = 0; i < count; i++) read->ranges[i] = clipped[i].range;
    free(clipped);
    read->count = host_input_range_normalize(read->ranges, count);
    VkExecHostInputResult result = host_input_result(rc_registry_gpu_capture_begin(rc_registry_runtime(), read->ranges,
                                                                                    read->count, &read->producer));
    if (result == VK_EXEC_HOST_INPUT_READY) result = host_input_current(read);
    if (result == VK_EXEC_HOST_INPUT_READY && !mem_backing_read_hold_at(mapping, address, size))
        result = vk_mem_span_capture_current(span, selected) ? VK_EXEC_HOST_INPUT_BLOCKED : VK_EXEC_HOST_INPUT_STALE;
    if (result != VK_EXEC_HOST_INPUT_READY) { host_input_dispose(read); return result; }
    read->mapped = 1;
    *out = (VkExecHostInputRead){(const uint8_t *)(uintptr_t)address, read};
    return VK_EXEC_HOST_INPUT_READY;
}

VkExecHostInputResult vk_exec_host_input_finish(VkExecHostInputRead *owned) {
    if (!owned || !owned->opaque) return VK_EXEC_HOST_INPUT_UNSUPPORTED;
    HostInputRead *read = owned->opaque;
    *owned = (VkExecHostInputRead){0};
    mem_read_release();
    read->mapped = 0;
    VkExecHostInputResult result = host_input_current(read);
    host_input_dispose(read);
    return result;
}

void vk_exec_host_input_cancel(VkExecHostInputRead *owned) {
    if (!owned) return;
    host_input_dispose(owned->opaque);
    *owned = (VkExecHostInputRead){0};
}

