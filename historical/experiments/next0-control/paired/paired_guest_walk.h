// Capture-only code. Included after the replay's command and state definitions.
enum { PAIRED_OP_SLOTS = 32768, PAIRED_OP_LIMIT = 131072 };

typedef struct {
    const op_hdr *op;
    unsigned handle_index;
    uint32_t record;
} PairedOriginalDraw;

static PairedOriginalDraw paired_original[PAIRED_OP_SLOTS];
static _Thread_local unsigned paired_handle_index;

static unsigned paired_op_slot(const op_hdr *op, unsigned handle_index) {
    const uint64_t key = ((uintptr_t)op >> 3) ^ (uint64_t)handle_index * 0x9e3779b97f4a7c15ull;
    return (unsigned)(key * 0xd6e8feb86659fd93ull >> (64 - 15));
}

static PairedOriginalDraw *paired_op_entry(const op_hdr *op, unsigned handle_index) {
    unsigned slot = paired_op_slot(op, handle_index);
    for (unsigned i = 0; i < PAIRED_OP_SLOTS; i++) {
        PairedOriginalDraw *entry = &paired_original[slot];
        if (!entry->op || (entry->op == op && entry->handle_index == handle_index)) return entry;
        slot = (slot + 1) & (PAIRED_OP_SLOTS - 1);
    }
    return NULL;
}

static uint32_t paired_enter(const op_hdr *op, unsigned handle_index, unsigned lane) {
    if (!handle_index) return pg_enter(0, lane);
    switch (op->op) {
    case OP_DRAW: case OP_DRAW_IDX: case OP_DRAW_IDX_IND: case OP_DRAW_MESH: case OP_DRAW_MESH_IND: {
        PairedOriginalDraw *entry = paired_op_entry(op, handle_index);
        return pg_enter(entry && entry->op ? entry->record : 0, lane);
    }
    default: return pg_enter(0, lane);
    }
}

static uint32_t paired_add_draw(uint64_t fence, const op_hdr *op, uint32_t pass) {
    const void *payload = nvn_op_payload(op);
    switch (op->op) {
    case OP_DRAW: {
        const p_draw *d = payload;
        const uint32_t shape[] = {pass, d->prim, d->first, d->count, d->base_instance, d->instances};
        return pg_draw(fence, PG_DRAW_ARRAYS, shape, 6, 0, 0);
    }
    case OP_DRAW_IDX: {
        const p_draw_idx *d = payload;
        const uint32_t shape[] = {pass, d->prim, d->itype, d->count, d->base_vertex, d->base_instance, d->instances};
        return pg_draw(fence, PG_DRAW_INDEXED, shape, 7, 0, 0);
    }
    case OP_DRAW_IDX_IND: {
        const p_draw_idx_ind *d = payload;
        const uint32_t shape[] = {pass, d->prim, d->itype};
        return pg_draw(fence, PG_DRAW_INDEXED_INDIRECT, shape, 3, 0, 0);
    }
    case OP_DRAW_MESH: {
        const p_draw_mesh *d = payload;
        const uint32_t shape[] = {pass, d->first, d->count};
        return pg_draw(fence, PG_DRAW_MESH, shape, 3, 0, 0);
    }
    case OP_DRAW_MESH_IND: {
        const p_draw_mesh_ind *d = payload;
        const uint32_t shape[] = {pass, d->a2, d->a4};
        return pg_draw(fence, PG_DRAW_MESH_INDIRECT, shape, 3, 0, 0);
    }
    default: return 0;
    }
}

static int paired_register(uint64_t fence, const uint64_t *handles, int n) {
    if (!pg_capture_submit(fence)) return 0;
    PG_SCOPE(paired_registration, PG_REGISTRATION);
    memset(paired_original, 0, sizeof paired_original);
    unsigned pass_ordinal = 0, count = 0;
    for (int i = 0; i < n; i++) {
        if (!handles[i]) goto unsupported;
        const op_hdr *op = nvn_op_first(handles[i]);
        for (;;) {
            if (++count > PAIRED_OP_LIMIT || op->op >= OP_COUNT_ || op->size < sizeof *op || (op->size & 7))
                goto unsupported;
            pg_original_op(fence, nvn_op_name(op->op));
            if (op->op == OP_END) break;
            // Prepared copies flatten calls. Mark unusual streams so a partial key cannot match one.
            if (op->op == OP_CALL || op->op == OP_JUMP) goto unsupported;
            if (op->op == OP_SET_RT) pass_ordinal++;
            const uint32_t record = paired_add_draw(fence, op, pass_ordinal);
            if (record) {
                PairedOriginalDraw *entry = paired_op_entry(op, (unsigned)i + 1);
                if (!entry) goto unsupported;
                *entry = (PairedOriginalDraw){op, (unsigned)i + 1, record};
            }
            op = nvn_op_next(op);
        }
    }
    return 1;
unsupported:
    pg_boundary(PG_UNSUPPORTED, fence);
    return 1;   // any observed prefix still has real original addresses
}
