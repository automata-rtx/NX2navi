// The digest describes decoded NVN inputs. Texture pins and programs contribute guest-side
// identity and extent; host pointers, struct padding, native bindings and volatile contents do not.
typedef struct {
    uint64_t hash, shape, bytes;
    uint32_t ops, unavailable, reports, conditions, events, draws, producers;
} SubmissionDigest;

static uint64_t sub_fix_word(uint64_t h, uint64_t v) {
    return (h ^ v) * UINT64_C(1099511628211);
}

static uint64_t sub_fix_bytes(uint64_t h, const void *bytes, size_t size) {
    const uint8_t *p = bytes;
    for (size_t i = 0; i < size; ++i) h = sub_fix_word(h, p[i]);
    return h;
}

static int sub_fix_texture(uint64_t *h, const tex_t *t) {
    *h = sub_fix_word(*h, t != NULL);
    if (!t) return 1;
    *h = sub_fix_word(*h, (uintptr_t)t->mem);
    *h = sub_fix_word(*h, (uint64_t)t->off);
    *h = sub_fix_word(*h, t->serial);
    *h = sub_fix_word(*h, t->pool_flags);
    *h = sub_fix_word(*h, t->L.size);
    *h = sub_fix_bytes(*h, &t->d, offsetof(nvn_texdesc, stride) + sizeof t->d.stride);
    *h = sub_fix_word(*h, t->d.pkg_block_h);
    *h = sub_fix_word(*h, t->d.swizzle_r | t->d.swizzle_g << 3 | t->d.swizzle_b << 6 | t->d.swizzle_a << 9);
    *h = sub_fix_word(*h, t->has_layout);
    if (t->has_layout) *h = sub_fix_bytes(*h, t->layout, sizeof t->layout);
    return t->serial && t->L.size;
}

// Successful cases fingerprint command operands. They leave sampled texture bytes, shader code,
// predicate values, and indirect buffers to ordered source witnesses at their original reads.
static int sub_fix_payload(SubmissionDigest *d, const op_hdr *op) {
    const size_t n = op->size - sizeof *op;
    const void *data = nvn_op_payload(op);
    uint64_t h = d->hash;
#define FIX_READ(type) if (n < sizeof(type)) return 0; const type *p = data
#define FIX_W(value) (h = sub_fix_word(h, (uint64_t)(value)))
#define FIX_RAW(type, keep) do { if (n < sizeof(type)) return 0; h = sub_fix_bytes(h, data, (keep)); } while (0)
    switch (op->op) {
    case OP_BEGIN: case OP_END: if (n) return 0; break;
    case OP_DRAW: ++d->draws; FIX_RAW(p_draw, 20); break;
    case OP_DRAW_IDX: ++d->draws; FIX_RAW(p_draw_idx, 32); break;
    case OP_DRAW_IDX_IND: ++d->draws; FIX_RAW(p_draw_idx_ind, 24); break;
    case OP_DRAW_MESH: ++d->draws; FIX_RAW(p_draw_mesh, 16); break;
    case OP_DRAW_MESH_IND: ++d->draws; FIX_RAW(p_draw_mesh_ind, 32); break;
    case OP_DISPATCH: {
        ++d->producers;
        FIX_READ(p_dispatch);
        FIX_W(p->x); FIX_W(p->y); FIX_W(p->z); FIX_W(p->caller);
        break;
    }
    case OP_DISPATCH_IND: ++d->producers; FIX_RAW(p_dispatch_ind, 16); break;
    case OP_REPORT_COUNTER: ++d->reports; FIX_RAW(p_report_counter, 16); break;
    case OP_RESET_COUNTER: ++d->reports; FIX_RAW(p_reset_counter, 8); break;
    case OP_RENDER_COND: {
        ++d->conditions;
        FIX_READ(p_render_cond);
        FIX_W(p->mode); FIX_W(p->addr);
        break;
    }
    case OP_SIGNAL_EVENT: case OP_WAIT_EVENT: {
        ++d->events;
        FIX_READ(p_wait_event);
        FIX_W((uintptr_t)p->val); FIX_W(p->mode); FIX_W(p->value);
        break;
    }
    case OP_SET_RT: {
        FIX_READ(p_set_rt);
        if (p->n < 0 || p->n > 8) return 0;
        FIX_W(p->n);
        for (int i = 0; i < p->n; ++i) {
            if (!sub_fix_texture(&h, p->color[i])) return 0;
            FIX_W(p->has_cview[i]);
            if (p->has_cview[i]) h = sub_fix_bytes(h, &p->cview[i], offsetof(view_t, pad1));
        }
        if (!sub_fix_texture(&h, p->depth)) return 0;
        FIX_W(p->has_dview);
        if (p->has_dview) h = sub_fix_bytes(h, &p->dview, offsetof(view_t, pad1));
        break;
    }
    case OP_BIND_PROGRAM: {
        FIX_READ(p_bind_program);
        // The front end stores a guest program object address and stages. Its shader data
        // is observed independently at use, so an equal object address proves only operands.
        FIX_W((uintptr_t)p->prog); FIX_W(p->stages);
        break;
    }
    case OP_BIND_TEX: case OP_BIND_IMG: case OP_BIND_SAMP: {
        if (n < offsetof(p_bind_handles, h)) return 0;
        const p_bind_handles *p = data;
        if (p->n < 0 || p->n > 32 || (size_t)p->n > (n - offsetof(p_bind_handles, h)) / sizeof p->h[0]) return 0;
        FIX_W(p->stage); FIX_W(p->first); FIX_W(p->n); FIX_W(p->src);
        h = sub_fix_bytes(h, p->h, sizeof p->h[0] * (size_t)p->n);
        break;
    }
    case OP_BIND_UBO: case OP_BIND_SSBO: FIX_RAW(p_bind_buf, 24); break;
    case OP_VIEWPORTS: case OP_BIND_VATTR: case OP_BIND_VSTREAM: case OP_BIND_VBUF: {
        if (n < 8) return 0;
        const int32_t *p = data;
        const size_t strides[] = {6 * sizeof(float), sizeof(uint32_t), sizeof(vs_st), sizeof(NVNbufferRange)};
        const size_t stride = strides[op->op == OP_VIEWPORTS ? 0 : op->op - OP_BIND_VATTR + 1];
        if (p[1] < 0 || p[1] > 16 || (size_t)p[1] > (n - 8) / stride) return 0;
        h = sub_fix_bytes(h, data, 8 + (size_t)p[1] * stride);
        break;
    }
    case OP_UPDATE_UB: {
        ++d->producers;
        FIX_READ(p_update_ub);
        if (p->size > n - sizeof *p) return 0;
        h = sub_fix_bytes(h, data, sizeof *p + (size_t)p->size);
        break;
    }
    case OP_PUSH_CC: {
        FIX_READ(p_push_cc);
        if (p->size > n - sizeof *p) return 0;
        h = sub_fix_bytes(h, data, sizeof *p + p->size);
        break;
    }
    case OP_COPY_B2B: ++d->producers; FIX_RAW(p_copy_b2b, 24); break;
    case OP_COPY_B2T: case OP_COPY_T2B: {
        ++d->producers;
        FIX_READ(p_copy_b2t);
        FIX_W(p->src);
        if (!sub_fix_texture(&h, p->tex)) return 0;
        FIX_W(p->has_view); FIX_W(p->flags);
        if (p->has_view) h = sub_fix_bytes(h, &p->view, offsetof(view_t, pad1));
        h = sub_fix_bytes(h, &p->r, sizeof p->r);
        break;
    }
    case OP_COPY_T2T: {
        ++d->producers;
        FIX_READ(p_copy_t2t);
        if (!sub_fix_texture(&h, p->src)) return 0;
        if (!sub_fix_texture(&h, p->dst)) return 0;
        FIX_W(p->has_sv); FIX_W(p->has_dv); FIX_W(p->flags);
        if (p->has_sv) h = sub_fix_bytes(h, &p->sv, offsetof(view_t, pad1));
        if (p->has_dv) h = sub_fix_bytes(h, &p->dv, offsetof(view_t, pad1));
        h = sub_fix_bytes(h, &p->sr, sizeof p->sr);
        h = sub_fix_bytes(h, &p->dr, sizeof p->dr);
        break;
    }
    case OP_CLEAR_TEX: {
        ++d->producers;
        FIX_READ(p_clear_tex);
        if (!sub_fix_texture(&h, p->tex)) return 0;
        FIX_W(p->has_view); FIX_W(p->is_uint); FIX_W(p->mask);
        if (p->has_view) h = sub_fix_bytes(h, &p->view, offsetof(view_t, pad1));
        h = sub_fix_bytes(h, &p->r, sizeof p->r);
        h = sub_fix_bytes(h, &p->c, sizeof p->c);
        break;
    }
    case OP_CLEAR_BUF: ++d->producers; FIX_RAW(p_clear_buf, 20); break;
    case OP_CLEAR_COLOR: ++d->producers; FIX_RAW(p_clear_color, 24); break;
    case OP_CLEAR_DS: ++d->producers; FIX_RAW(p_clear_ds, 16); break;
    case OP_BIND_STATE: {
        FIX_READ(p_bind_state);
        const size_t sizes[] = {sizeof(blend_st), sizeof(color_st), sizeof(chmask_st), sizeof(ms_st),
            sizeof(poly_st), sizeof(ds_st), sizeof(float)};
        if (p->kind < 0 || (size_t)p->kind >= sizeof sizes / sizeof sizes[0]) return 0;
        FIX_W(p->kind);
        h = sub_fix_bytes(h, p->bytes, sizes[p->kind]);
        break;
    }
    case OP_SCISSOR: FIX_RAW(p_scissor, 16); break;
    case OP_DEPTH_RANGE: FIX_RAW(p_depth_range, 8); break;
    case OP_STENCIL: FIX_RAW(p_stencil, 20); break;
    case OP_POLY_OFFSET: FIX_RAW(p_poly_offset, 12); break;
    case OP_BLEND_COLOR: FIX_RAW(p_blend_color, 16); break;
    case OP_COPY_STRIDE: FIX_RAW(p_copy_stride, 8); break;
    case OP_PRIM_RESTART: FIX_RAW(p_prim_restart, 8); break;
    case OP_BARRIER: FIX_RAW(p_barrier, 4); break;
    case OP_DEPTH_CLAMP: case OP_RENDER_ENABLE: case OP_RASTER_DISCARD: FIX_RAW(p_flag, 4); break;
    case OP_SET_TEX_POOL: {
        FIX_READ(p_set_pool);
        // Publication identity and descriptor contents need a separate ordered witness.
        const NvnTexturePoolIdentity key = nvn_texture_pool_publication_identity(p->pool);
        if (p->pool && !key.incarnation) return 0;
        FIX_W(key.incarnation); FIX_W(key.count);
        break;
    }
    case OP_SET_SAMP_POOL: {
        FIX_READ(p_set_pool);
        const dpool_t *original = p->pool ? nvn_sampler_publication_original(p->pool) : NULL;
        if (p->pool && !original) return 0;
        FIX_W((uintptr_t)original);
        break;
    }
    default: return 0;
    }
    d->hash = h;
    return 1;
#undef FIX_READ
#undef FIX_W
#undef FIX_RAW
}

static int sub_fix_record(SubmissionDigest *d, const void *memory, uint64_t size) {
    if (!memory || size < sizeof(op_hdr)) return 0;
    const op_hdr *op = memory;
    if (op->op != OP_BEGIN) return 0;
    while (size >= sizeof *op) {
        if (op->size < sizeof *op || (op->size & 7) || op->size > size || op->op >= OP_COUNT_ ||
            op->op == OP_JUMP || op->op == OP_CALL) return 0;
        ++d->ops;
        d->bytes += op->size;
        d->shape = sub_fix_word(d->shape, op->op);
        d->hash = sub_fix_word(d->hash, op->op);
        if (!sub_fix_payload(d, op)) ++d->unavailable;
        size -= op->size;
        if (op->op == OP_END) return size == 0;
        op = nvn_op_next(op);
    }
    return 0;
}
