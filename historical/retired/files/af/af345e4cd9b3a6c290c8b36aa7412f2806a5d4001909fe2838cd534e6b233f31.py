from pathlib import Path
p=Path('build/private-buffer-source/runtime/vk_exec_draw.c')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
one('''    NVNbufferRange vin[17];      // the vertex ranges MQ.vb[nvb - 1] was resolved from, under vk_mem_gen vgen
    uint64_t vgen;''','''    NVNbufferRange vin[16];      // compatibility inputs of MQ.vb[nvb - 1], under vk_mem_gen vgen
    uint64_t vgen;
    uint32_t vused;
    int vlegacy;''')
start=s.index("// The draw's vertex buffers as bind_vertex_buffers resolves them")
end=s.index("// Records the list into cb",start)
s=s[:start]+'''// Motion is emitted within its collection scene. Common streams already belong to that scene's native
// vertex capture. Only a transformed shader's additional inputs need the compatibility resolver.
static uint32_t mo_vertex_buffers(VkExec *ex, const VkPipeState *state, const VkPipeInfo *info) {
    const VkExecGraphicsDraw *draw = graphics_current;
    const GraphicsVertices *primary = draw && draw->activated && !draw->compatibility && MQ.fence == ex->fence
        ? &draw->vertices : NULL;
    uint32_t used = graphics_vertex_stream_mask(state, info);
    int legacy = !primary || !(primary->exact & used);
    uint64_t gen = legacy ? vk_mem_gen() : 0;
    if (legacy && MQ.nvb && MQ.vlegacy && MQ.vused == used && MQ.vgen == gen &&
        !memcmp(MQ.vin, ex->vbuf, sizeof MQ.vin)) {
        const MoVb *last = &MQ.vb[MQ.nvb - 1];
        int same = 1;
        if (!vk_pipeline_vertex_input_dynamic())
            for (int b = 0; b < 16 && same; b++) same = last->str[b] == state->vstream[b].stride;
        if (same) return (uint32_t)MQ.nvb - 1;
    }

    MoVb candidate = {0};
    const GraphicsVertex *stream = primary ? primary->streams : NULL;
    for (uint32_t b = 0; b < 17; b++) {
        uint32_t bit = 1u << b;
        candidate.b[b] = Z.zbuf;
        candidate.sz[b] = ZERO_BYTES;
        candidate.str[b] = b < 16 ? state->vstream[b].stride : 0;
        const GraphicsVertex *captured = primary && (primary->used & bit) ? stream++ : NULL;
        if (!(used & bit)) continue;
        const NVNbufferRange *range = &ex->vbuf[b];
        if (captured && (primary->exact & bit) && captured->input.address == range->address &&
            captured->input.size == range->size) {
            const VkMemSpan *span = &captured->span;
            candidate.b[b] = span->buffer, candidate.o[b] = span->offset, candidate.sz[b] = span->avail;
            continue;
        }
        VkMemSpan span;
        if (!range->address || !vk_mem_resolve(range->address, 1, &span)) continue;
        VK_MEM_USE(span);
        candidate.b[b] = span.buffer, candidate.o[b] = span.offset;
        candidate.sz[b] = range->size && range->size < span.avail ? range->size : span.avail;
    }
    memcpy(MQ.vin, ex->vbuf, sizeof MQ.vin);
    MQ.vused = used;
    MQ.vgen = gen;
    MQ.vlegacy = legacy;
    if (MQ.nvb && !memcmp(&MQ.vb[MQ.nvb - 1], &candidate, sizeof candidate)) return (uint32_t)MQ.nvb - 1;
    MQ.vb = mo_grow(MQ.vb, &MQ.cvb, MQ.nvb + 1, sizeof *MQ.vb);
    MQ.vb[MQ.nvb] = candidate;
    return (uint32_t)MQ.nvb++;
}

'''+s[end:]
one('    q->vb = mo_vertex_buffers(ex);','    q->vb = mo_vertex_buffers(ex, &ms, info);')
p.write_text(s)
