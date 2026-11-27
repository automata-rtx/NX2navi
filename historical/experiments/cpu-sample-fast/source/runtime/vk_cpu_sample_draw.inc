#include "vk_cpu_sample_phase.inc"

static int cpu_sample_binding(const VkPipeBinding *binding) {
    return binding->kind == GFX_RES_TEX && vk_cpu_sample_direct_type(binding->res->type) &&
        (binding->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
         binding->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
}

static int cpu_sample_binding_disjoint_locked(const VkExec *ex, const VkPipeBinding *binding, uint64_t handle, int slot,
                                               VkCpuSampleSelection *selection) {
    int id = NVN_HANDLE_TEX(handle);
    const int stage = nvn_stage_of(binding->stage);
    const int reused = stage == NVN_STAGE_FS && ordered_feedback_reuse_locked(ex, slot, handle, binding->res->type, selection);
    if (!reused && !vk_cpu_sample_feedback_select_locked(id, binding->res->type, ex, selection)) return 0;
    if (vk_ctx()->feedback == VK_FEEDBACK_OFF || !ex->in_pass || nvn_stage_of(binding->stage) != NVN_STAGE_FS) return 1;
    const FmEnt *memo = ex->dc->fm;
    if (!memo) return 0;
    const FmEnt *entry = &memo[(handle * UINT64_C(0x9E3779B97F4A7C15)) >> 51];
    return entry->h == handle && entry->type == binding->res->type && entry->cpu_disjoint;
}

static int cpu_sample_draw_candidate_impl(const VkExec *ex, const VkPipeInfo *info,
                                     const VkBindRecipe *recipe, uint32_t *ineligible_generation) {
    if (info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS) return 0;
    if (cpu_sample_retry_active(ex)) return 1;
    if (vk_dlaa_swap_img ||
        ex->dc->mo_ovr_on || ex->dc->sf_mvprev || ex->tonemap_extent.width) return 0;
    if (recipe && !(recipe->cpu_sample_ops[0] || recipe->cpu_sample_ops[1])) return 0;
    int candidate = 0, ineligible = recipe && recipe->cpu_sample_watched;
    uint64_t pending[2];
    if (recipe) memcpy(pending, recipe->cpu_sample_ops, sizeof pending);
    vk_texture_lock();
    for (uint32_t i = recipe ? vk_bind_recipe_next_op(pending) : 0; !candidate && i < info->n_bindings;
         i = recipe ? vk_bind_recipe_next_op(pending) : i + 1) {
        const VkPipeBinding *binding = &info->bindings[i];
        if (!cpu_sample_binding(binding)) continue;
        int stage = nvn_stage_of(binding->stage);
        uint32_t count = binding->count ? binding->count : 1;
        for (uint32_t k = 0; !candidate && k < count; k++) {
            int64_t slot = (int64_t)binding->res->slot + k;
            uint64_t handle = slot >= 0 && slot < 128 ? ex->tex[stage][slot] : 0;
            if (!handle) continue;
            if (ineligible && vk_cpu_sample_registration_ineligible_locked(NVN_HANDLE_TEX(handle))) continue;
            ineligible = 0;
            candidate = cpu_sample_binding_disjoint_locked(ex, binding, handle, (int)slot, NULL);
        }
    }
    if (ineligible) *ineligible_generation = vk_texture_slots_gen();
    vk_texture_unlock();
    return candidate;
}

static int cpu_sample_draw_candidate(const VkExec *ex, const VkPipeInfo *info,
                                     const VkBindRecipe *recipe, uint32_t *ineligible_generation) {
    uint64_t t = cpu_phase_start(0);
    int result = cpu_sample_draw_candidate_impl(ex, info, recipe, ineligible_generation);
    cpu_phase_lap(t, CPU_PHASE_GATE);
    cpu_phase_result(t, result ? CPU_PHASE_GATE_HIT : CPU_PHASE_GATE_MISS);
    return result;
}

static void cpu_sample_draw_release(DrawCtx *draw) {
    draw->cpu_sample_retry = 0;
    if (!draw->cpu_sample_count) return;
    vk_texture_lock();
    for (uint32_t i = 0; i < draw->cpu_sample_count; i++)
        vk_cpu_sample_release_locked(&draw->cpu_samples[i].read);
    vk_texture_unlock();
    draw->cpu_sample_count = 0;
}

void vk_exec_cpu_sample_retry_end(VkExec *ex) {
    if (ex->dc) {
        table_prefix_dispose(ex->dc);
        named_table_retry_release(ex->dc);
        cpu_sample_draw_release(ex->dc);
    }
}

static void cpu_sample_draw_begin(VkExec *ex) {
    DrawCtx *draw = ex->dc;
    if (!cpu_sample_retry_active(ex)) cpu_sample_draw_release(draw);
    else for (uint32_t i = 0; i < draw->cpu_sample_count; i++) draw->cpu_samples[i].bound = 0;
}

static void cpu_sample_draw_end_attempt(DrawCtx *draw) {
    if (!draw->cpu_sample_count) return;
    if (!vk_texture_deferred()) {
        cpu_sample_draw_release(draw);
        return;
    }
    // A named table may defer after the direct descriptors were acquired. Keep the same exact reads
    // through that operation's retry, alongside the existing converted-read continuation.
    vk_texture_lock();
    uint32_t retained = 0;
    for (uint32_t i = 0; i < draw->cpu_sample_count; i++) {
        CpuDrawSample *sample = &draw->cpu_samples[i];
        if (sample->read.astc_policy || sample->read.volume || draw->table_retry) {
            if (!vk_cpu_sample_retry_pin_locked(&sample->read))
                rt_fatal("vk: deferred CPU texture has no recording material");
            draw->cpu_samples[retained++] = *sample;
        } else vk_cpu_sample_release_locked(&sample->read);
    }
    vk_texture_unlock();
    draw->cpu_sample_count = retained;
    draw->cpu_sample_retry = retained != 0;
}

static int cpu_sample_bind_locked(VkExec *ex, const VkPipeBinding *binding, uint64_t handle,
    int slot, uint32_t descriptor, VkDescSlot *out) {
    uint64_t t = cpu_phase_start(1);
    if (!handle || !cpu_sample_binding(binding)) {
        cpu_phase_lap(t, CPU_PHASE_SELECT);
        cpu_phase_result(t, CPU_PHASE_SELECT_MISS);
        return VK_TEXTURE_SAMPLE_FALLBACK;
    }
    DrawCtx *draw = ex->dc;
    int stage = nvn_stage_of(binding->stage);
    CpuDrawSample *captured = cpu_sample_retry_input(ex, handle, binding->res->type, stage, slot,
                                                  binding->res->separate, binding);
    if (captured) {
        t = cpu_phase_lap(t, CPU_PHASE_SELECT);
        cpu_phase_result(t, CPU_PHASE_RETRY);
        if (in_fbl(ex, captured->read.image) || !vk_cpu_sample_retry_record_locked(&captured->read))
            rt_fatal("vk: replay lost its captured CPU texture");
        captured->descriptor = descriptor;
        captured->bound = 1;
        captured->read.replayed = 1;
        draw->bind_images[descriptor] = captured->read.image;
        *out = captured->packed;
        cpu_phase_lap(t, CPU_PHASE_FINISH);
        return VK_TEXTURE_SAMPLE_READY;
    }
    VkCpuSampleSelection selection;
    int ok = cpu_sample_binding_disjoint_locked(ex, binding, handle, slot, &selection);
    t = cpu_phase_lap(t, CPU_PHASE_SELECT);
    if (!ok) {
        cpu_phase_result(t, CPU_PHASE_SELECT_MISS);
        return VK_TEXTURE_SAMPLE_FALLBACK;
    }
    VkTextureSample sample;
    VkCpuSampleRead read;
    // Selection and preparation run under one texture lock. Preparation still proves the ordered read
    // and retains the actual material that recording will consume.
    int status = vk_cpu_sample_prepare_selected_locked(NVN_HANDLE_TEX(handle), &selection, &sample, &read);
    t = cpu_phase_lap(t, CPU_PHASE_ACQUIRE);
    if (status != VK_TEXTURE_SAMPLE_READY) {
        cpu_phase_result(t, CPU_PHASE_UNREADY);
        return status;
    }
    cpu_phase_result(t, read.material_path == 1 ? CPU_PHASE_UPLOAD :
                        read.material_path == 2 ? CPU_PHASE_RESTORE : CPU_PHASE_RESIDENT);
    read.feedback_bypassed = vk_ctx()->feedback != VK_FEEDBACK_OFF && ex->in_pass &&
        nvn_stage_of(binding->stage) == NVN_STAGE_FS;
    read.attachments = ex->depth.image != VK_NULL_HANDLE;
    for (uint32_t i = 0; i < ex->pass_ncolor; i++) read.attachments += ex->color[i].image != VK_NULL_HANDLE;
    read.view_base = sample.has_view && sample.view.set_levels ? sample.view.base_level : 0;
    read.view_levels = read.levels - read.view_base;
    if (sample.has_view && sample.view.set_levels && sample.view.nlevels && sample.view.nlevels < read.view_levels)
        read.view_levels = sample.view.nlevels;
    read.view_layer = sample.has_view && sample.view.set_layers ? sample.view.min_layer : 0;
    read.view_layers = binding->res->type & 0x100 ? read.layers - read.view_layer : 1;
    if (sample.has_view && sample.view.set_layers && sample.view.nlayers && sample.view.nlayers < read.view_layers)
        read.view_layers = sample.view.nlayers;
    VkImage actual = VK_NULL_HANDLE;
    read.view = get_view_actual(ex, sample.image, &sample.view, sample.has_view, binding->res->type, 0, &actual, 1);
    if (!read.view || actual != read.image || (ex->nfbl && in_fbl(ex, actual))) {
        cpu_phase_lap(t, CPU_PHASE_VIEW);
        vk_cpu_sample_release_locked(&read);
        return VK_TEXTURE_SAMPLE_UNAVAILABLE;
    }
    t = cpu_phase_lap(t, CPU_PHASE_VIEW);
    VkSampler sampler = binding->res->separate ? VK_NULL_HANDLE : vk_sampler_by_id_locked((int)(handle >> 20 & 0xfff));
    if (!sampler && !binding->res->separate) sampler = Z.samp;
    *out = (VkDescSlot){.image = {sampler, read.view, VK_IMAGE_LAYOUT_GENERAL}};
    if (draw->cpu_sample_count == draw->cpu_sample_capacity) {
        uint32_t capacity = draw->cpu_sample_capacity ? draw->cpu_sample_capacity * 2 : 4;
        CpuDrawSample *samples = realloc(draw->cpu_samples, capacity * sizeof *samples);
        if (!samples) rt_fatal("vk: allocating direct CPU sample receipts");
        draw->cpu_samples = samples;
        draw->cpu_sample_capacity = capacity;
    }
    draw->cpu_samples[draw->cpu_sample_count++] = (CpuDrawSample){.read = read, .packed = *out,
        .handle = handle, .descriptor = descriptor, .set = binding->set, .binding = binding->binding,
        .type = binding->res->type, .stage = stage, .slot = slot, .separate = binding->res->separate, .bound = 1};
    draw->bind_images[descriptor] = actual;
    cpu_phase_lap(t, CPU_PHASE_FINISH);
    return VK_TEXTURE_SAMPLE_READY;
}

static void cpu_sample_before_draw(const VkExec *ex) {
    plane_targets_before_draw(ex);
    const DrawCtx *draw = ex->dc;
    if (!draw->cpu_sample_count) return;
    uint64_t t = cpu_phase_start(2);
    int recordable = 1;
    vk_texture_lock();
    for (uint32_t i = 0; recordable && i < draw->cpu_sample_count; i++) {
        const CpuDrawSample *binding = &draw->cpu_samples[i];
        recordable = binding->bound && draw->bind_images[binding->descriptor] == binding->read.image &&
            draw->bind_d[binding->descriptor].image.imageView == binding->read.view &&
            draw->bind_d[binding->descriptor].image.imageLayout == VK_IMAGE_LAYOUT_GENERAL;
    }
    _Static_assert(offsetof(CpuDrawSample, read) == 0, "CPU sample elements must begin with their read");
    if (recordable) recordable = vk_cpu_sample_recordable_span_locked(draw->cpu_samples, draw->cpu_sample_count,
                                                                       sizeof *draw->cpu_samples);
    vk_texture_unlock();
    cpu_phase_lap(t, CPU_PHASE_ISSUE);
    if (!recordable) rt_fatal("vk: recorded descriptor lost its acquired CPU sample version");
    if (t) cpu_phase_issued_sources(draw->cpu_samples, draw->cpu_sample_count);
}

static void cpu_sample_draw_issued(VkExec *ex) {
    DrawCtx *draw = ex->dc;
    if (!draw->cpu_sample_count) return;
    enum { SINGLE_BLOCK, SINGLE_MIP, MULTI_MIP, ARRAY, ASTC_BC3, ASTC_BC1,
           ASTC_ARRAY_BC3, ASTC_ARRAY_BC1, ASTC_SEGMENTS_BC3, ASTC_SEGMENTS_BC1, VOLUME, CLASSES, PATHS = 3 };
    static const char *const class_names[] = {
        "single-block", "native-single-mip", "native-multi-mip", "native-array", "converted-astc", "converted-astc",
        "converted-astc-array", "converted-astc-array", "converted-astc-stripes", "converted-astc-stripes", "native-volume"
    };
    static const char *const material_paths[] = {"reuse", "upload", "restore"};
    static uint64_t last[CLASSES][PATHS];
    static unsigned reports[CLASSES][PATHS];
    const VkCpuSampleRead *representatives[CLASSES][PATHS] = {{0}};
    for (uint32_t i = 0; i < draw->cpu_sample_count; i++) {
        const VkCpuSampleRead *read = &draw->cpu_samples[i].read;
        unsigned c;
        if (read->volume) c = VOLUME;
        else if (read->segmented) c = read->conversion == 2 ? ASTC_SEGMENTS_BC1 : ASTC_SEGMENTS_BC3;
        else if (read->conversion == 1) c = read->layers > 1 ? ASTC_ARRAY_BC3 : ASTC_BC3;
        else if (read->conversion == 2) c = read->layers > 1 ? ASTC_ARRAY_BC1 : ASTC_BC1;
        else c = read->layers > 1 ? ARRAY : read->exact_block ? SINGLE_BLOCK :
                 read->levels == 1 ? SINGLE_MIP : MULTI_MIP;
        const VkCpuSampleRead **result = &representatives[c][read->material_path];
        if (!*result || (!(*result)->feedback_bypassed && read->feedback_bypassed)) *result = read;
    }
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    for (unsigned c = 0; c < CLASSES; c++)
        for (unsigned path = 0; path < PATHS; path++) {
            const VkCpuSampleRead *read = representatives[c][path];
            if (!read || (__atomic_load_n(&reports[c][path], __ATOMIC_RELAXED) >= 4 && frame % 60) ||
                __atomic_exchange_n(&last[c][path], frame + 1, __ATOMIC_RELAXED) == frame + 1 ||
                __atomic_fetch_add(&reports[c][path], 1, __ATOMIC_RELAXED) >= 256) continue;
            RcRegistryPosition position = read->position;
            const char *capture = read->exact_block ? "tracked-block" : path == 1 ? "tracked-snapshot" : "ordered-clean";
            rt_log("resource-core cpu-sample issued frame=%llu scene=%llu ordinal=%llu slot=%d serial=%llu "
                   "registration=%llu backing=%#llx offset=%#llx address=%#llx mapping=%llu version=%llu "
                   "image=%#llx view=%#llx instance=%llu upload=%llu fence=%llu "
                   "format=%u nvn_format=%u width=%u height=%u mips=%u view_base=%u view_mips=%u layers=%u class=%s "
                   "view_layer=%u view_layers=%u "
                   "scope=%llu observed=%u cutoff=%u lineage=%llu payload=%llu storage=%llu reads=%u "
                   "producer=clear capture=%s feedback=%s attachments=%u material=%s "
                   "astc_block=%ux%u astc_srgb=%u conversion=%s conversion_policy=%u conversion_replay=%u",
                (unsigned long long)frame, (unsigned long long)position.scene, (unsigned long long)position.ordinal,
                read->slot, (unsigned long long)read->serial, (unsigned long long)read->registration,
                (unsigned long long)(uintptr_t)read->backing_buffer, (unsigned long long)read->backing_offset,
                (unsigned long long)read->address, (unsigned long long)read->mapping, (unsigned long long)read->version.id,
                (unsigned long long)(uintptr_t)read->image, (unsigned long long)(uintptr_t)read->view,
                (unsigned long long)read->instance, (unsigned long long)read->upload,
                (unsigned long long)vk_exec_recording_fence(), read->format, read->nvn_format, read->width, read->height,
                read->levels, read->view_base, read->view_levels, read->layers, class_names[c], read->view_layer,
                read->view_layers, (unsigned long long)read->scope,
                read->observation.generation, read->cutoff.generation, (unsigned long long)read->cutoff.lineage,
                (unsigned long long)read->version.input.payload, (unsigned long long)read->size, draw->cpu_sample_count,
                capture, read->feedback_bypassed ? "disjoint" : "inactive", read->attachments, material_paths[path],
                read->astc_width, read->astc_height, read->astc_srgb,
                read->conversion == 1 ? "bc3" : read->conversion == 2 ? "bc1" : "none", read->astc_policy,
                read->replayed);
        }
    cpu_sample_draw_release(draw);
}
