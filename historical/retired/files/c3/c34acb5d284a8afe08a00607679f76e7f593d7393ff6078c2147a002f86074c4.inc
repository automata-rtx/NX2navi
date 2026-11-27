// Retain digests only. Compiler spans delimit validated source ranges; normalized fields use the
// original submit-resolved records so changing payload literals remain visible across cloned handles.
typedef struct {
    uint64_t shape, normalized, literal, arguments, bindings;
    uint64_t generation, visit;
    size_t bytes;
} SpanShape;

static int span_hash_op(const uint8_t *at, size_t remaining, SpanShape *out, size_t *size) {
    op_hdr h;
    if (remaining < sizeof h) return 0;
    memcpy(&h, at, sizeof h);
    if (h.size < sizeof h || h.size > remaining || h.size % 8) return 0;
    const uint8_t *payload = at + sizeof h;
    size_t n = h.size - sizeof h;
    out->shape = span_hash(out->shape, &h, sizeof h);
    out->literal = span_hash(out->literal, at, h.size);
    switch (h.op) {
    case OP_DRAW: {
        p_draw d;
        if (n < sizeof d) return 0;
        memcpy(&d, payload, sizeof d);
        out->shape = span_hash(out->shape, &d.prim, sizeof d.prim);
        const int32_t args[] = {d.first, d.count, d.base_instance, d.instances};
        out->arguments = span_hash(out->arguments, args, sizeof args);
        break;
    }
    case OP_DRAW_IDX: {
        p_draw_idx d;
        if (n < sizeof d) return 0;
        memcpy(&d, payload, sizeof d);
        const int32_t types[] = {d.prim, d.itype};
        const int32_t args[] = {d.count, d.base_vertex, d.base_instance, d.instances};
        out->shape = span_hash(out->shape, types, sizeof types);
        out->arguments = span_hash(out->arguments, args, sizeof args);
        out->bindings = span_hash(out->bindings, &d.ibuf, sizeof d.ibuf);
        break;
    }
    case OP_BIND_UBO:
    case OP_BIND_SSBO: {
        p_bind_buf bind;
        if (n < sizeof bind) return 0;
        memcpy(&bind, payload, sizeof bind);
        const int32_t slot[] = {bind.stage, bind.index};
        const uint64_t binding[] = {bind.addr, bind.size};
        out->shape = span_hash(out->shape, slot, sizeof slot);
        out->bindings = span_hash(out->bindings, binding, sizeof binding);
        break;
    }
    case OP_BIND_VBUF: {
        int32_t slots[2];
        size_t ranges = offsetof(p_bind_vbuf, r);
        if (n < ranges) return 0;
        memcpy(slots, payload, sizeof slots);
        if ((unsigned)slots[0] > 16 || (unsigned)slots[1] > 16 - (unsigned)slots[0] ||
            (size_t)slots[1] > (n - ranges) / sizeof(NVNbufferRange)) return 0;
        out->shape = span_hash(out->shape, slots, sizeof slots);
        for (int32_t i = 0; i < slots[1]; i++) {
            NVNbufferRange range;
            memcpy(&range, payload + ranges + (size_t)i * sizeof range, sizeof range);
            const uint64_t binding[] = {range.address, range.size};
            out->bindings = span_hash(out->bindings, binding, sizeof binding);
        }
        break;
    }
    default:
        out->normalized = span_hash(out->normalized, payload, n);
        break;
    }
    *size = h.size;
    return 1;
}

static SpanShape span_capture(const NvnRecordPlan *plan, size_t begin, size_t end, uint64_t generation) {
    SpanShape out = {0};
    if (!plan || !plan->commands || begin >= end || end > plan->bytes) return out;
    out = (SpanShape){.shape = UINT64_C(0xcbf29ce484222325), .generation = generation, .bytes = end - begin};
    size_t at = begin, lo = 0, hi = plan->nspans;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (plan->spans[mid].end <= begin) lo = mid + 1;
        else hi = mid;
    }
    while (at < end) {
        size_t through = end;
        if (plan->nspans) {
            if (lo >= plan->nspans || plan->spans[lo].begin > at || plan->spans[lo].end <= at) return (SpanShape){0};
            if (plan->spans[lo].end < through) through = plan->spans[lo].end;
            lo++;
        }
        while (at < through) {
            size_t size;
            if (!span_hash_op(plan->commands + at, through - at, &out, &size)) return (SpanShape){0};
            at += size;
        }
    }
    out.normalized = span_hash(out.normalized, &out.shape, sizeof out.shape);
    out.visit = ++span_visit;
    return out;
}
