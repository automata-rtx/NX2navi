static void span_bound_descriptors(const VkPipeInfo *info, const VkDescSlot *descriptors, uint32_t count) {
    const uint64_t layout = (uintptr_t)info->layout;
    vk_exec_span_trace_piece(SPAN_PIPELINE, &layout, sizeof layout);
    uint32_t expected = 0;
    for (uint32_t i = 0; i < info->n_bindings; i++) expected += info->bindings[i].count ? info->bindings[i].count : 1;
    if (count != expected) return;
    vk_exec_span_trace_empty(SPAN_DESCRIPTOR_OFFSET);
    if (!count) {
        vk_exec_span_trace_empty(SPAN_DESCRIPTOR);
        return;
    }
    uint32_t at = 0;
    for (uint32_t i = 0; i < info->n_bindings; i++) {
        const VkPipeBinding *b = &info->bindings[i];
        const uint32_t n = b->count ? b->count : 1;
        if (at > count || n > count - at) return;
        for (uint32_t j = 0; j < n; j++) {
            const VkDescSlot *d = &descriptors[at++];
            if (b->kind == VK_PIPE_SUPPORT || b->kind == GFX_RES_UBO || b->kind == GFX_RES_SSBO) {
                const uint64_t values[] = {(uintptr_t)d->buffer.buffer, d->buffer.range};
                vk_exec_span_trace_piece(SPAN_DESCRIPTOR, values, sizeof values);
                vk_exec_span_trace_piece(SPAN_DESCRIPTOR_OFFSET, &d->buffer.offset, sizeof d->buffer.offset);
            } else {
                vk_exec_span_trace_piece(SPAN_DESCRIPTOR, d, sizeof *d);
            }
        }
    }
}

static void span_bound_index(VkBuffer buffer, VkDeviceSize offset, VkIndexType type) {
    if (!buffer) {
        vk_exec_span_trace_empty(SPAN_INDEX);
        vk_exec_span_trace_empty(SPAN_INDEX_OFFSET);
        return;
    }
    const uint64_t key[] = {(uintptr_t)buffer, type};
    vk_exec_span_trace_piece(SPAN_INDEX, key, sizeof key);
    vk_exec_span_trace_piece(SPAN_INDEX_OFFSET, &offset, sizeof offset);
}

static void span_declared_outputs(const VkExec *ex, const EffectDeclaration *effect, const VkNativeEffectSet *writes) {
    if (ex->has_render_cond) return vk_exec_span_trace_decl_missing(SPAN_DECL_CONDITIONAL);
    if (effect->gpa_unknown) return vk_exec_span_trace_decl_missing(SPAN_DECL_GPA);
    if (writes->unknown) return vk_exec_span_trace_decl_missing(SPAN_DECL_UNBOUNDED);
    if (effect->opaque_reasons) return vk_exec_span_trace_decl_missing(SPAN_DECL_OPAQUE);
    if (effect->image_count) return vk_exec_span_trace_decl_missing(SPAN_DECL_IMAGE);
    const uint64_t scope[] = {writes->topology, writes->count, effect->program_serial};
    vk_exec_span_trace_piece(SPAN_AUTHORITY, scope, sizeof scope);
    for (uint32_t i = 0; i < writes->count; i++) {
        const VkNativeEffectExtent *w = &writes->extents[i];
        const uint64_t range[] = {w->address, w->mapping, w->kind, w->slot, (uintptr_t)w->image, w->observed_roles};
        vk_exec_span_trace_piece(SPAN_AUTHORITY, range, sizeof range);
        vk_exec_span_trace_piece(SPAN_AUTHORITY, &w->range, sizeof w->range);
    }
}

static void span_issued_inputs(VkExec *ex) {
    const DrawCtx *draw = ex->dc;
    const CbState *bound = &draw->B;
    const uint64_t pipeline = (uintptr_t)bound->pipe[0];
    vk_exec_span_trace_piece(SPAN_PIPELINE, &pipeline, sizeof pipeline);
    vk_exec_span_trace_target((uintptr_t)ex->cb);
    const uint32_t target[] = {ex->pass_w, ex->pass_h, ex->pass_layers, ex->pass_ncolor, ex->pass_samples,
        (uint32_t)ex->has_render_cond};
    vk_exec_span_trace_piece(SPAN_PIPELINE, target, sizeof target);
    vk_exec_span_trace_piece(SPAN_VERTEX, bound->vb, sizeof bound->vb);
    vk_exec_span_trace_piece(SPAN_VERTEX, bound->vsz, sizeof bound->vsz);
    vk_exec_span_trace_piece(SPAN_VERTEX_OFFSET, bound->vo, sizeof bound->vo);
    vk_exec_span_trace_piece(SPAN_DYNAMIC, bound->vstr, sizeof bound->vstr);
    vk_exec_span_trace_piece(SPAN_DYNAMIC, ex->vp[0], sizeof ex->vp[0]);
    vk_exec_span_trace_piece(SPAN_DYNAMIC, &ex->scissor, sizeof ex->scissor);
    vk_exec_span_trace_piece(SPAN_DYNAMIC, &ex->st_ref, sizeof ex->st_ref);
    vk_exec_span_trace_piece(SPAN_DYNAMIC, &ex->blend_color, sizeof ex->blend_color);
    const uint64_t owner[] = {draw->res_fence, (uintptr_t)draw->res, draw->prep_incarnation, vk_usnap_capture()};
    vk_exec_span_trace_piece(SPAN_OWNER, owner, sizeof owner);
    const uint64_t part = vk_regular_buffer_current_part(ex->fence);
    if (part) vk_exec_span_trace_piece(SPAN_PART, &part, sizeof part);
    else vk_exec_span_trace_empty(SPAN_PART);
    if (!vk_exec_span_trace_has(SPAN_AUTHORITY)) return;
    vk_exec_span_trace_piece(SPAN_AUTHORITY, &draw->regular_count, sizeof draw->regular_count);
    for (uint32_t i = 0; i < draw->cpu_sample_count; i++) {
        const CpuDrawSample *sample = &draw->cpu_samples[i];
        if (!sample->bound) continue;
        const VkCpuSampleRead *r = &sample->read;
        const uint64_t source[] = {sample->set, sample->binding, sample->handle, r->address, r->size, r->block,
            r->registration, r->serial, r->mapping, r->protection, r->instance, r->upload, r->material_path,
            r->exact_block, r->segmented};
        vk_exec_span_trace_piece(SPAN_AUTHORITY, source, sizeof source);
        const RcRegistryReadObservation *origin = &r->version.origin;
        const uint64_t semantic[] = {origin->content_revision, origin->guard, origin->revision, origin->topology_revision,
            r->version.input.content, r->version.input.representation, r->version.input.policy,
            r->version.input.payload, r->version.input.kind};
        vk_exec_span_trace_piece(SPAN_AUTHORITY, semantic, sizeof semantic);
        vk_exec_span_trace_piece(SPAN_OWNER, &r->version.id, sizeof r->version.id);
        vk_exec_span_trace_piece(SPAN_OWNER, &r->scope, sizeof r->scope);
    }
    for (unsigned i = 0; i < draw->regular_count; i++) {
        const VkRegularBufferRead *r = &draw->regular_reads[i];
        const uint64_t source[] = {r->address, r->bytes, r->mapping, r->protection, r->authority, r->topology,
            r->snapshot, r->role, r->slot, r->provider};
        vk_exec_span_trace_piece(SPAN_AUTHORITY, source, sizeof source);
        vk_exec_span_trace_piece(SPAN_OWNER, &r->native_owner, sizeof r->native_owner);
    }
}
