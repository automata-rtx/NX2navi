from pathlib import Path
d=Path('build/private-buffer-source/runtime')
p=d/'vk_memory.c'
s=p.read_text()
a='''        if (!window->host_backing && window->host_mapping_cutoff)
            mem_backing_capture(address, size, &capture->host);
        captured = span_capture_match(capture, selected);
    } else if (window && (window->kind == POOL_PHYS || window->kind == POOL_VIRT)) {
        VkMemSpan span = {0};
        captured = pool_device_span(window, address, size, &span, &capture->provider) &&
            span.buffer == selected->buffer && span.offset == selected->offset &&
            span.alloc == selected->alloc && span.alloc_offset == selected->alloc_offset &&
            rc_backing_capture(pool_backings, window->map, address, size, RC_BACKING_REQUIRE_MAPPED,
                               &capture->mapping) == RC_BACKING_OK;
    }'''
b='''        if (!window->host_backing && window->host_mapping_cutoff) {
            RcBackingResult mapped = mem_backing_capture(address, size, &capture->host);
            if (direct_input && (mapped == RC_BACKING_CAPACITY || mapped == RC_BACKING_EXHAUSTED))
                *result = RC_REGISTRY_CAPACITY;
        } else if (direct_input && !window->host_backing) {
            *result = RC_REGISTRY_UNSUPPORTED;
        }
        captured = span_capture_match(capture, selected);
    } else if (window && (window->kind == POOL_PHYS || window->kind == POOL_VIRT)) {
        VkMemSpan span = {0};
        if (pool_device_span(window, address, size, &span, &capture->provider) &&
            span.buffer == selected->buffer && span.offset == selected->offset &&
            span.alloc == selected->alloc && span.alloc_offset == selected->alloc_offset) {
            RcBackingResult mapped = rc_backing_capture(pool_backings, window->map, address, size,
                                                         RC_BACKING_REQUIRE_MAPPED, &capture->mapping);
            captured = mapped == RC_BACKING_OK;
            if (direct_input && (mapped == RC_BACKING_CAPACITY || mapped == RC_BACKING_EXHAUSTED))
                *result = RC_REGISTRY_CAPACITY;
        }
    }'''
assert s.count(a)==1
p.write_text(s.replace(a,b))
p=d/'vk_exec_draw.c'
s=p.read_text()
a='''    if (!mesh) RWT_CALL(RWT_STAGE_VERTEX, bind_vertex_buffers(ex, draw ? &draw->vertices : NULL));'''
b='''    if (!mesh) RWT_CALL(RWT_STAGE_VERTEX, bind_vertex_buffers(ex, draw && !draw->compatibility ? &draw->vertices : NULL));'''
assert s.count(a)==1
s=s.replace(a,b)
# Release a pre-admission stale direct index so retry rechecks the same logical range at the same ordinal.
a='''    if ((draw->index_hold && !vk_mem_span_capture_current(draw->index_hold, &draw->index)) ||
        (draw->indirect_hold && !vk_mem_span_capture_current(draw->indirect_hold, &draw->indirect)))
        return 0;

    int pass_stale'''
b='''    if (draw->indirect_hold && !vk_mem_span_capture_current(draw->indirect_hold, &draw->indirect)) return 0;
    if (draw->index_hold && !vk_mem_span_capture_current(draw->index_hold, &draw->index)) {
        if (!draw->direct_index) return 0;
        vk_mem_span_capture_release(&draw->index_hold);
        draw->direct_index = 0;
    }

    int pass_stale'''
assert s.count(a)==1
s=s.replace(a,b)
p.write_text(s)
