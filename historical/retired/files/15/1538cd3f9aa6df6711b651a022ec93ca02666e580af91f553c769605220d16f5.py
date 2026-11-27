from pathlib import Path
p=Path('build/private-buffer-source/runtime/vk_exec_draw.c')
s=p.read_text()
def one(old,new):
    global s
    assert s.count(old)==1, (old,s.count(old))
    s=s.replace(old,new)
one('    uint64_t vgen;\n    int vb_valid;', '    uint64_t vgen;\n    uint32_t vlegacy;\n    int vb_valid;')
marker='static void bind_vertex_buffers(VkExec *ex) {'
one(marker,'''typedef struct {
    NVNbufferRange input;
    VkMemSpan span;
    VkMemSpanCapture *hold;
} GraphicsVertex;

typedef struct {
    GraphicsVertex *streams;
    uint32_t used;
    uint32_t exact;
} GraphicsVertices;

static void bind_vertex_buffers(VkExec *ex, const GraphicsVertices *inputs) {''')
one('''    int same_gen = held->vb_valid && held->vgen == gen;
    // Most draws change no stream at all: with every range as it was bound and no pool or mirror change, the loop
    // below would take each buffer from B again and return at the compare after it.
    if (same_gen && !memcmp(held->vin, ex->vbuf, sizeof held->vin)) {''',
'''    int same_gen = held->vb_valid && held->vgen == gen;
    uint32_t legacy = inputs ? inputs->used & ~inputs->exact : 0xffffu;
    // Only compatibility inputs use the address-generation memo. An exact input binds the prepared span.
    if (legacy == 0xffffu && held->vlegacy == legacy && same_gen &&
        !memcmp(held->vin, ex->vbuf, sizeof held->vin)) {''')
one('''    for (int b = 0; b < 17; b++) {
        vb[b] = Z.zbuf, vo[b] = 0, vsz[b] = ZERO_BYTES, vstr[b] = b < 16 ? ex->pipe.vstream[b].stride : 0;
        if (b == VK_PIPE_ZERO_BINDING) continue;
        const NVNbufferRange *r = &ex->vbuf[b];
        if (same_gen && held->vin[b].address == r->address && held->vin[b].size == r->size) {''',
'''    const GraphicsVertex *vertex = inputs ? inputs->streams : NULL;
    for (int b = 0; b < 17; b++) {
        vb[b] = Z.zbuf, vo[b] = 0, vsz[b] = ZERO_BYTES, vstr[b] = b < 16 ? ex->pipe.vstream[b].stride : 0;
        uint32_t bit = 1u << b;
        if (inputs && (inputs->used & bit)) {
            const VkMemSpan *span = &vertex++->span;
            if (inputs->exact & bit) {
                vb[b] = span->buffer, vo[b] = span->offset, vsz[b] = span->avail;
                vcls[b] = span->cls, vpool[b] = span->pool;
                continue;
            }
        }
        if (!(legacy & bit)) continue;
        const NVNbufferRange *r = &ex->vbuf[b];
        if (same_gen && (held->vlegacy & bit) && held->vin[b].address == r->address && held->vin[b].size == r->size) {''')
one('''    memcpy(held->vin, ex->vbuf, sizeof held->vin);
    held->vgen = gen;''','''    memcpy(held->vin, ex->vbuf, sizeof held->vin);
    held->vgen = gen;
    held->vlegacy = legacy;''')
one('''    VkMemSpan index, indirect;
    VkMemSpanCapture *index_hold, *indirect_hold;''','''    VkMemSpan index, indirect;
    VkMemSpanCapture *index_hold, *indirect_hold;
    GraphicsVertices vertices;
    int direct_index;''')
one('''static int graphics_argument_use(VkExec *ex, uint32_t opcode, uint64_t address, uint64_t size,''',
'''static void graphics_argument_record(VkExec *ex, VkMemSpanCapture **hold) {
    vk_completion_add_owned(ex->fence, graphics_argument_release, graphics_argument_cancel, *hold);
    *hold = NULL;
}

static int graphics_argument_use(VkExec *ex, uint32_t opcode, uint64_t address, uint64_t size,''')
one('''    vk_completion_add_owned(ex->fence, graphics_argument_release, graphics_argument_cancel, *hold);
    *hold = NULL;
    return 1;''','''    graphics_argument_record(ex, hold);
    return 1;''')
one('''        uint32_t size = 1u << d->itype;
        if (!graphics_argument_span(d->ibuf, (uint64_t)d->count * size, size, &draw->index, &draw->index_hold) ||
            (size == 1 && draw->index.alloc))
            return VK_EXEC_GRAPHICS_COMPAT;''','''        uint32_t size = 1u << d->itype;
        uint64_t bytes = (uint64_t)d->count * size;
        if (!draw->index_hold && size > 1) {
            RcRegistryResult selected = vk_mem_span_native_input(d->ibuf, bytes, 0, &draw->index, &draw->index_hold);
            if (selected == RC_REGISTRY_OK) draw->direct_index = 1;
            else if (selected == RC_REGISTRY_STALE) return VK_EXEC_GRAPHICS_INVALIDATED;
            else if (selected == RC_REGISTRY_CAPACITY) return VK_EXEC_GRAPHICS_UNAVAILABLE;
        }
        if (!graphics_argument_span(d->ibuf, bytes, size, &draw->index, &draw->index_hold) ||
            draw->index.offset % size || (size == 1 && draw->index.alloc))
            return VK_EXEC_GRAPHICS_COMPAT;''')
marker='typedef struct {\n    VkExec *ex;\n    int stage, present;'
one(marker,'''static uint32_t graphics_vertex_stream_mask(const VkPipeState *state, const VkPipeInfo *info) {
    uint32_t mask = 0;
    for (uint32_t loc = 0; loc < 16; loc++) {
        if (!(info->vs_inputs & (1u << loc))) continue;
        va_st attribute;
        memcpy(&attribute, &state->vattr[loc], sizeof attribute);
        if (attribute.stream < 16 && attribute.fmt && vk_vertex_format(attribute.fmt, NULL) != VK_FORMAT_UNDEFINED)
            mask |= 1u << attribute.stream;
    }
    return mask;
}

static VkExecGraphicsResult graphics_vertices_select(const VkExec *ex, VkExecGraphicsDraw *draw) {
    GraphicsVertices *vertices = &draw->vertices;
    if (draw->mesh || vertices->streams) return VK_EXEC_GRAPHICS_READY;
    uint32_t used = graphics_vertex_stream_mask(&draw->state, draw->use.info);
    if (!used) return VK_EXEC_GRAPHICS_READY;
    GraphicsVertex *streams = calloc(__builtin_popcount(used), sizeof *streams);
    if (!streams) return VK_EXEC_GRAPHICS_UNAVAILABLE;
    vertices->streams = streams;
    vertices->used = used;
    for (uint32_t slot = 0; slot < 16; slot++) {
        if (!(used & (1u << slot))) continue;
        GraphicsVertex *vertex = streams++;
        vertex->input = ex->vbuf[slot];
        if (!vertex->input.address) continue;
        RcRegistryResult result = vk_mem_span_native_input(vertex->input.address, vertex->input.size, 1,
                                                            &vertex->span, &vertex->hold);
        if (result == RC_REGISTRY_OK) vertices->exact |= 1u << slot;
        else if (result == RC_REGISTRY_STALE || result == RC_REGISTRY_CAPACITY) {
            vk_exec_graphics_vertices_release(vertices);
            return result == RC_REGISTRY_STALE ? VK_EXEC_GRAPHICS_INVALIDATED : VK_EXEC_GRAPHICS_UNAVAILABLE;
        }
    }
    return VK_EXEC_GRAPHICS_READY;
}

static int graphics_vertices_current(const VkExec *ex, const VkExecGraphicsDraw *draw) {
    const GraphicsVertices *vertices = &draw->vertices;
    if (draw->mesh || !draw->use.info) return 1;
    if (memcmp(ex->pipe.vattr, draw->state.vattr, sizeof ex->pipe.vattr) ||
        memcmp(ex->pipe.vstream, draw->state.vstream, sizeof ex->pipe.vstream)) return 0;
    const GraphicsVertex *stream = vertices->streams;
    for (uint32_t b = 0; b < 16; b++) {
        if (!(vertices->used & (1u << b))) continue;
        const GraphicsVertex *vertex = stream++;
        if (vertex->input.address != ex->vbuf[b].address || vertex->input.size != ex->vbuf[b].size ||
            (vertex->hold && !vk_mem_span_capture_current(vertex->hold, &vertex->span))) return 0;
    }
    return 1;
}

static int graphics_vertices_record(VkExec *ex, VkExecGraphicsDraw *draw) {
    GraphicsVertices *vertices = &draw->vertices;
    uint32_t count = __builtin_popcount(vertices->used);
    for (uint32_t i = 0; i < count; i++) {
        GraphicsVertex *vertex = &vertices->streams[i];
        if (vertex->hold && !vk_mem_span_record_input(vertex->hold, &vertex->span)) {
            vk_exec_required_graphics_unavailable(ex, draw->opcode, "retained vertex mapping changed");
            return 0;
        }
    }
    for (uint32_t i = 0; i < count; i++) {
        GraphicsVertex *vertex = &vertices->streams[i];
        if (vertex->hold) graphics_argument_record(ex, &vertex->hold);
    }
    return 1;
}

'''+marker)
one('''static VkExecGraphicsResult graphics_vertices_select(const VkExec *ex, VkExecGraphicsDraw *draw) {''',
'''static void vk_exec_graphics_vertices_release(GraphicsVertices *vertices) {
    uint32_t count = __builtin_popcount(vertices->used);
    for (uint32_t i = 0; i < count; i++) vk_mem_span_capture_release(&vertices->streams[i].hold);
    free(vertices->streams);
    *vertices = (GraphicsVertices){0};
}

static VkExecGraphicsResult graphics_vertices_select(const VkExec *ex, VkExecGraphicsDraw *draw) {''')
one('''    if (!index_current || !indirect_current) {
        rt_log("vk: graphics Ready argument revalidation failed: op %u submission %llu operation %llu, "
               "index current %d indirect current %d", opcode, (unsigned long long)ex->fence,
               (unsigned long long)ex->resource_op, index_current, indirect_current);''',
'''    int vertex_current = graphics_vertices_current(ex, draw);
    if (!index_current || !indirect_current || !vertex_current) {
        rt_log("vk: graphics Ready argument revalidation failed: op %u submission %llu operation %llu, "
               "index current %d indirect current %d vertex current %d", opcode, (unsigned long long)ex->fence,
               (unsigned long long)ex->resource_op, index_current, indirect_current, vertex_current);''')
one('''    vk_mem_span_capture_release(&draw->index_hold);
    vk_mem_span_capture_release(&draw->indirect_hold);''','''    vk_mem_span_capture_release(&draw->index_hold);
    vk_mem_span_capture_release(&draw->indirect_hold);
    vk_exec_graphics_vertices_release(&draw->vertices);''')
one('''    if (!draw->fallback && !pass_stale && !samples_stale) return 1;
    vk_exec_draw_graphics_scratch_finish(&draw->scratch);''','''    if (!draw->fallback && !pass_stale && !samples_stale && graphics_vertices_current(ex, draw)) return 1;
    vk_exec_graphics_vertices_release(&draw->vertices);
    vk_exec_draw_graphics_scratch_finish(&draw->scratch);''')
one('''    result = graphics_pool_prepare(ex, draw, ordered, 1, attempted, pending);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    return graphics_scratch_ready(ex, draw, ordered);''','''    result = graphics_pool_prepare(ex, draw, ordered, 1, attempted, pending);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    result = graphics_vertices_select(ex, draw);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    return graphics_scratch_ready(ex, draw, ordered);''')
one('''    if (!mesh) RWT_CALL(RWT_STAGE_VERTEX, bind_vertex_buffers(ex));''',
'''    if (!mesh) RWT_CALL(RWT_STAGE_VERTEX, bind_vertex_buffers(ex, draw ? &draw->vertices : NULL));''')
one('''    draw->activated = 1;
    if (draw->opcode == OP_DRAW_MESH_IND) {''','''    if (!graphics_vertices_record(ex, draw)) return 0;
    draw->activated = 1;
    if (draw->opcode == OP_DRAW_MESH_IND) {''')
one('''    if (!pinned_indices && graphics_current && !graphics_current->compatibility) {
        if (!graphics_argument_use(ex, OP_DRAW_IDX, d->ibuf, bytes, &sp, &graphics_current->index_hold)) return;
    }''',
'''    int direct_index = !pinned_indices && graphics_current && !graphics_current->compatibility &&
        graphics_current->direct_index;
    if (direct_index) {
        VkExecGraphicsDraw *draw = graphics_current;
        sp = draw->index;
        if (!vk_mem_span_record_input(draw->index_hold, &sp)) {
            vk_exec_required_graphics_unavailable(ex, OP_DRAW_IDX, "retained index mapping changed");
            return;
        }
        graphics_argument_record(ex, &draw->index_hold);
    } else if (!pinned_indices && graphics_current && !graphics_current->compatibility) {
        if (!graphics_argument_use(ex, OP_DRAW_IDX, d->ibuf, bytes, &sp, &graphics_current->index_hold)) return;
    }''')
one('''        VK_MEM_USE(sp);
        vkCmdBindIndexBuffer(ex->cb, sp.buffer, sp.offset, d->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT''',
'''        if (!direct_index) VK_MEM_USE(sp);
        vkCmdBindIndexBuffer(ex->cb, sp.buffer, sp.offset, d->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT''')
p.write_text(s)
