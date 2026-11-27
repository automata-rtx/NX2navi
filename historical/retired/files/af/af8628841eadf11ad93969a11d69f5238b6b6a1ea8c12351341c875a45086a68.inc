int vk_gpu_output_observer_on(void) {
    static int mode;
    int value = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (!value) {
        value = rt_knob("GPU_OUTPUT_OBS", "0") == 1 ? 2 : 1;
        __atomic_store_n(&mode, value, __ATOMIC_RELAXED);
    }
    return value == 2;
}

typedef struct {
    const VkExec *exec;
    RcRegistryPosition position;
    VkGpuOutputObservation source;
    VkImageView view;
    uint64_t fence, handle;
    unsigned opcode, route, gate, bind_outcome;
    VkImageLayout layout;
} GpuOutputDraw;

typedef struct {
    GpuOutputDraw draw;
    VkGpuOutputEffect issued;
    uint64_t program;
} GpuOutputWriter;

static _Thread_local GpuOutputDraw gpu_output_draw;
static PlatMutex gpu_output_issue_lock = PLAT_MUTEX_INIT;
static GpuOutputWriter gpu_output_writers[16];
static unsigned gpu_output_samples[2][6];
static uintptr_t gpu_output_seen_images[8];

enum { VN_BIND_LIVE, VN_BIND_RETAINED, VN_BIND_PREPARED, VN_BIND_BIND_MEMO,
       VN_BIND_DESCRIPTOR_MEMO, VN_BIND_TEXTURE_MEMO };

static int gpu_output_memo_image(const VkExec *ex, const VkPipeInfo *info, unsigned index, VkDescriptorImageInfo *out) {
    const DescriptorState *state = &ex->dc->B.descriptors[0];
    const DsSig *sig = &ex->dc->DS[0];
    const unsigned offset = index * sizeof(VkDescSlot);
    if (info->layout != state->layout) return 0;
    if (info->push1) {
        if (!state->pushed[1]) return 0;
        if (state->push_packet[1]) {
            if (offset + sizeof(VkDescSlot) > state->push_packet[1]->bytes) return 0;
            *out = state->push_packet[1]->data[index].image;
        } else {
            if (offset + sizeof(VkDescSlot) > sig->pn[1]) return 0;
            memcpy(out, sig->psig[1] + offset, sizeof *out);
        }
    } else {
        if (!state->bound[1] || state->bound[1] != state->last[1] || state->last_layout[1] != info->set_layout1) return 0;
        if (state->last_packet[1]) {
            if (offset + sizeof(VkDescSlot) > state->last_packet[1]->bytes) return 0;
            *out = state->last_packet[1]->data[index].image;
        } else {
            if (offset + sizeof(VkDescSlot) > sig->n[1]) return 0;
            memcpy(out, sig->sig[1] + offset, sizeof *out);
        }
    }
    return 1;
}

static void gpu_output_capture(VkExec *ex, const VkPipeInfo *info, const VkDescSlot *slots, unsigned opcode,
                               unsigned route, unsigned gate) {
    int write = opcode == OP_DISPATCH;
    if ((!write && opcode) || !ex->prog ||
        info->bind_point != (write ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS)) return;
    const RcRegistryPosition position = vk_exec_resource_position();
    if (!rc_registry_position_valid(position)) return;
    for (unsigned i = 0, at = 0, set1_at = 0; i < info->n_bindings; ++i) {
        const VkPipeBinding *binding = &info->bindings[i];
        const GfxShaderRes *res = binding->res;
        const unsigned index = at;
        at += binding->count ? binding->count : 1;
        if (!binding->set) set1_at = at;
        if (!res || res->pool || res->type != 3 || (binding->count && binding->count != 1) ||
            binding->stage != (write ? GFX_STAGE_CS : GFX_STAGE_FS) ||
            binding->set != (write ? 0 : 1) || binding->binding != (write ? 3 : 5) ||
            binding->kind != (write ? GFX_RES_IMG : GFX_RES_TEX) || res->slot < 0 ||
            res->slot >= (write ? 32 : 128)) continue;
        if (write && (!(res->flags & 4) || binding->type != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)) continue;
        if (!write && binding->type != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE &&
            binding->type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) continue;
        VkImage image = ex->dc->bind_images[index];
        VkDescriptorImageInfo memo;
        if (!slots && (write || index < set1_at || !gpu_output_memo_image(ex, info, index - set1_at, &memo))) continue;
        const VkDescriptorImageInfo *actual = slots ? &slots[index].image : &memo;
        if (!image || !actual->imageView) continue;
        if (!write) {
            unsigned seen = 0;
            const unsigned limit = sizeof gpu_output_seen_images / sizeof *gpu_output_seen_images;
            while (seen < limit && __atomic_load_n(&gpu_output_seen_images[seen], __ATOMIC_RELAXED) != (uintptr_t)image)
                ++seen;
            if (seen == limit) continue;
        }
        if (write) {
            unsigned w = 0;
            while (w < ex->dc->n_storage_writes && ex->dc->storage_writes[w].image != image) ++w;
            if (w == ex->dc->n_storage_writes) continue;
        }
        uint64_t handle = write ? ex->img[NVN_STAGE_CS][res->slot] : ex->tex[NVN_STAGE_FS][res->slot];
        if (!handle) continue;
        GpuOutputDraw candidate = {.exec = ex, .position = position, .view = actual->imageView,
            .fence = ex->fence, .handle = handle, .opcode = write ? OP_DISPATCH : OP_DRAW_IDX,
            .route = route, .gate = gate, .bind_outcome = native_output_bind_outcome, .layout = actual->imageLayout};
        vk_texture_lock();
        int found = vk_gpu_output_selection_locked(NVN_HANDLE_TEX(handle), image, &candidate.source);
        const ViewNode *view = found && views_by_image.klen ? nvn_hm_get(&views_by_image, &image) : NULL;
        while (view && view->view != actual->imageView) view = view->next;
        int exact = view && view->k.format == (write ? VK_FORMAT_R32_UINT : VK_FORMAT_B10G11R11_UFLOAT_PACK32) &&
            view->k.type == VK_IMAGE_VIEW_TYPE_2D && view->k.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
            !view->k.level0 && view->k.levels == 1 && !view->k.layer0 && view->k.layers == 1;
        vk_texture_unlock();
        if (!exact || (write && (candidate.source.requested_format != NVN_FORMAT_RGB9E5F ||
                                 candidate.source.requested_view != NVN_FORMAT_R32UI))) continue;
        gpu_output_draw = candidate;
        return;
    }
}

static const char *gpu_output_effect_name(unsigned kind) {
    static const char *const names[] = {"none", "discard", "compat-zero-clear", "full-guest-clear",
        "full-buffer-copy-dst", "full-image-copy-dst", "partial-copy-dst", "dispatch-coverage-unknown",
        "unobserved-effect"};
    return names[kind < sizeof names / sizeof *names ? kind : GPU_OUTPUT_UNKNOWN];
}

static const char *gpu_output_fate(VkGpuOutputEffect effect) {
    if (effect.upload) return "upload-recorded";
    static const char *const names[] = {"unknown", "recording", "sealed", "handed", "abandoned"};
    return names[vk_gpu_output_batch_fate(effect.batch)];
}


static void gpu_output_read_cause(VkExec *ex, const GpuOutputDraw *draw, int64_t world) {
    static const char *const paths[] = {"live", "retained", "prepared", "bind-memo", "descriptor-memo", "texture-memo"};
    static const char *const gates[] = {"eligible", "feedback-set", "tonemap", "substitution", "no-output-watch", "layout"};
    static const char *const command_fates[] = {"unknown", "recording", "sealed", "handed", "abandoned"};
    const RcInterval input = draw->source.selected.interval;
    RcRegistryPosition output = draw->position;
    output.ordinal |= 1;
    VkNativeOutputReason reason = {0};
    int watched = vk_native_output_reason_read(input, output, &reason);
    int among_feedback = in_fbl(ex, draw->source.image);
    unsigned aliases = 0, exact_attachments = 0;
    int attachment_unknown = 0;
    uint32_t alias_slot = 0;
    VkImage alias_image = VK_NULL_HANDLE;
    RcSourceRange alias_range = {0};
    for (uint32_t bits = ex->target_binding_mask; bits; bits &= bits - 1) {
        unsigned index = (unsigned)__builtin_ctz(bits);
        const VkExecTargetBinding *attachment = &ex->target_bindings[index];
        VkImage image = (VkImage)(uintptr_t)attachment->binding.image;
        exact_attachments += image == draw->source.image;
        VkNativeEffectSet effects = {.topology = vk_native_effect_topology()};
        vk_native_effect_note_observed(&effects, attachment->range.offset, attachment->range.size, image, 0, VN_OUT_OBS_IMAGE);
        attachment_unknown |= effects.unknown;
        for (uint32_t i = 0; i < effects.count; ++i) {
            if (!rc_range_overlap(input.range, effects.extents[i].range)) continue;
            if (!aliases++) {
                alias_slot = index;
                alias_image = image;
                alias_range = effects.extents[i].range;
            }
        }
    }
    const char *fate = command_fates[vk_gpu_output_batch_fate(reason.block_batch)];
    rt_log("resource-core native-output reader-cause world_us=%lld scene=%llu ordinal=%llu "
           "path=%s gate=%s bind_outcome=%u image=%#llx view=%#llx layout=%u nfbl=%d feedback_self=%d "
           "active_mask=%#x exact_attachment=%u canonical_attachment_aliases=%u alias_unknown=%d alias_slot=%u "
           "alias_image=%#llx alias_backing=%llu alias_offset=%#llx alias_bytes=%#llx "
           "read_backing=%llu read_offset=%#llx read_bytes=%#llx mapping=%llu watched=%d "
           "writer_scene=%llu writer_ordinal=%llu writer_batch=%llu writer_image=%#llx "
           "block_reason=%d block_scene=%llu block_ordinal=%llu block_opcode=%u block_roles=%#x block_slot=%u "
           "block_image=%#llx block_backing=%llu block_offset=%#llx block_bytes=%#llx "
           "record_seen=%d emitted=%d block_batch=%llu block_fate=%s actual_same_image=%d",
           (long long)world, (unsigned long long)draw->position.scene, (unsigned long long)draw->position.ordinal,
           paths[draw->route], gates[draw->gate], draw->bind_outcome,
           (unsigned long long)(uintptr_t)draw->source.image, (unsigned long long)(uintptr_t)draw->view,
           (unsigned)draw->layout, ex->nfbl, among_feedback, ex->target_binding_mask, exact_attachments,
           aliases, attachment_unknown, alias_slot, (unsigned long long)(uintptr_t)alias_image,
           (unsigned long long)alias_range.backing, (unsigned long long)alias_range.offset, (unsigned long long)alias_range.size,
           (unsigned long long)input.range.backing, (unsigned long long)input.range.offset,
           (unsigned long long)input.range.size, (unsigned long long)input.mapping, watched,
           (unsigned long long)reason.writer.scene, (unsigned long long)reason.writer.ordinal,
           (unsigned long long)reason.writer_batch, (unsigned long long)(uintptr_t)reason.writer_image,
           (int)reason.reason, (unsigned long long)reason.blocked.scene, (unsigned long long)reason.blocked.ordinal,
           reason.opcode, reason.roles, reason.slot, (unsigned long long)(uintptr_t)reason.affected_image,
           (unsigned long long)reason.affected.backing, (unsigned long long)reason.affected.offset,
           (unsigned long long)reason.affected.size, reason.record_seen, reason.emitted,
           (unsigned long long)reason.block_batch, fate, reason.actual_same_image);
}

static void gpu_output_issued(VkExec *ex, unsigned opcode, const GfxShader *shader) {
    GpuOutputDraw draw = gpu_output_draw;
    if (draw.exec != ex || draw.opcode != opcode || draw.fence != ex->fence ||
        rc_registry_position_compare(draw.position, vk_exec_resource_position())) return;
    gpu_output_draw.exec = NULL;
    const VkGpuOutputObservation *source = &draw.source;
    const int writer = opcode == OP_DISPATCH;
    VkGpuOutputObservation result;
    if (writer) {
        vk_gpu_output_note(source->image, GPU_OUTPUT_DISPATCH, 0);
        vk_texture_lock();
        int found = vk_gpu_output_selection_locked(NVN_HANDLE_TEX(draw.handle), source->image, &result);
        vk_texture_unlock();
        if (!found || result.birth != source->birth || result.previous.kind != GPU_OUTPUT_DISPATCH ||
            rc_registry_position_compare(result.previous.position, draw.position)) return;
    }
    const int64_t world = frame_step_world_us();
    const uint64_t window = world < 0 ? 0 : (uint64_t)world / 15000000 + 1;
    const uint64_t program = ex->prog->serial;
    GpuOutputWriter previous;
    int log = 0;
    plat_mutex_lock(&gpu_output_issue_lock);
    GpuOutputWriter *entry = &gpu_output_writers[source->birth % (sizeof gpu_output_writers / sizeof *gpu_output_writers)];
    previous = *entry;
    if (writer && (entry->draw.source.birth != source->birth ||
                   rc_registry_position_compare(entry->draw.position, draw.position) < 0))
        *entry = (GpuOutputWriter){draw, result.previous, program};
    if (writer) {
        const unsigned index = source->birth % (sizeof gpu_output_seen_images / sizeof *gpu_output_seen_images);
        __atomic_store_n(&gpu_output_seen_images[index], (uintptr_t)source->image, __ATOMIC_RELAXED);
    }
    if (window < sizeof gpu_output_samples[0] / sizeof *gpu_output_samples[0] &&
        (writer || (previous.draw.source.birth == source->birth &&
                    rc_registry_position_compare(previous.draw.position, draw.position) < 0)) &&
        gpu_output_samples[writer][window] < (window ? 1u : 3u)) {
        ++gpu_output_samples[writer][window];
        log = 1;
    }
    plat_mutex_unlock(&gpu_output_issue_lock);
    if (!log) return;
    char digest[65] = "unknown";
    const uint8_t *input = shader ? gfx_shader_input_id(shader) : NULL;
    if (input) {
        static const char hex[] = "0123456789abcdef";
        for (unsigned i = 0; i < 32; ++i) {
            digest[2*i] = hex[input[i] >> 4];
            digest[2*i+1] = hex[input[i] & 15];
        }
        digest[64] = 0;
    }
    if (!writer && !strcmp(digest, "690fccc36fd813e8d5130e714fc2d1eb29d8d4543043e23166baf109e64ea37b"))
        gpu_output_read_cause(ex, &draw, world);
    const VkGpuOutputObservation *original = writer ? source : &previous.draw.source;
    const VkGpuOutputEffect seed = original->seed, prior = original->previous;
    const VkGpuOutputEffect producer = writer ? result.previous : previous.issued;
    const int owner_current = producer.kind == GPU_OUTPUT_DISPATCH && producer.revision == source->revision &&
        source->previous.kind == GPU_OUTPUT_DISPATCH &&
        !rc_registry_position_compare(producer.position, source->previous.position);
    const VkNativeMapping *selected = &source->selected;
    const VkNativeMapping *requested = &source->requested;
    rt_log("resource-core gpu-output observed role=%s world_us=%lld program=%llu shader_input=%s "
           "opcode=%u set=%u binding=%u scene=%llu ordinal=%llu fence=%llu batch=%llu image=%#llx birth=%llu view=%#llx "
           "format=%u registration=%llu requested_serial=%llu requested_format=%u requested_view=%u "
           "selected_serial=%llu selected_format=%u requested_mapping=%llu mapping=%llu birth_mapping=%llu "
           "canonical_match=%d mapping_still_birth=%d "
           "backing=%llu offset=%#llx bytes=%#llx prior=%s prior_scene=%llu prior_ordinal=%llu prior_fate=%s "
           "seed=%s seed_scene=%llu seed_ordinal=%llu seed_fate=%s seed_upload=%llu "
           "producer_program=%llu producer_view=%#llx producer_scene=%llu producer_ordinal=%llu producer_batch=%llu "
           "producer_fence=%llu producer_fate=%s producer_registration=%llu producer_requested_serial=%llu "
           "producer_requested_format=%u producer_requested_view=%u producer_selected_serial=%llu "
           "producer_mapping=%llu completed=%llu owner_revision=%llu owner_current=%d "
           "canonical_intervening=unknown coverage=unknown groups=%u,%u,%u",
           writer ? "storage-write" : "fragment-read", (long long)world, (unsigned long long)program, digest,
           opcode, writer ? 0u : 1u, writer ? 3u : 5u, (unsigned long long)draw.position.scene,
           (unsigned long long)draw.position.ordinal, (unsigned long long)draw.fence, (unsigned long long)source->batch,
           (unsigned long long)(uintptr_t)source->image, (unsigned long long)source->birth,
           (unsigned long long)(uintptr_t)draw.view, writer ? VK_FORMAT_R32_UINT : VK_FORMAT_B10G11R11_UFLOAT_PACK32,
           (unsigned long long)source->registration, (unsigned long long)source->requested_serial,
           source->requested_format, source->requested_view, (unsigned long long)source->selected_serial, source->selected_format,
           (unsigned long long)requested->interval.mapping, (unsigned long long)selected->interval.mapping,
           (unsigned long long)source->birth_mapping, vk_native_mapping_equal(requested, selected),
           source->mapping_still_birth, (unsigned long long)selected->interval.range.backing,
           (unsigned long long)selected->interval.range.offset, (unsigned long long)selected->interval.range.size,
           gpu_output_effect_name(prior.kind), (unsigned long long)prior.position.scene,
           (unsigned long long)prior.position.ordinal, gpu_output_fate(prior), gpu_output_effect_name(seed.kind),
           (unsigned long long)seed.position.scene, (unsigned long long)seed.position.ordinal, gpu_output_fate(seed),
           (unsigned long long)seed.upload, (unsigned long long)(writer ? program : previous.program),
           (unsigned long long)(uintptr_t)(writer ? draw.view : previous.draw.view),
           (unsigned long long)producer.position.scene, (unsigned long long)producer.position.ordinal,
           (unsigned long long)producer.batch, (unsigned long long)producer.fence, gpu_output_fate(producer),
           (unsigned long long)original->registration, (unsigned long long)original->requested_serial,
           original->requested_format, original->requested_view, (unsigned long long)original->selected_serial,
           (unsigned long long)original->selected.interval.mapping,
           (unsigned long long)vk_sync_fence_done(), (unsigned long long)source->revision, !writer && owner_current,
           writer ? ex->dc->c0_dim[0] : 0, writer ? ex->dc->c0_dim[1] : 0, writer ? ex->dc->c0_dim[2] : 0);
    VkNativeOutputTrace trace;
    if (!writer && vk_native_image_output_trace(source->image, &trace)) {
        const RcRegistryPosition storage = trace.cuts[VK_NATIVE_OUTPUT_STORAGE];
        const RcRegistryPosition attachment = trace.cuts[VK_NATIVE_OUTPUT_ATTACHMENT];
        const RcRegistryPosition book = trace.cuts[VK_NATIVE_OUTPUT_TARGET_BOOKKEEPING];
        const RcRegistryPosition transfer = trace.cuts[VK_NATIVE_OUTPUT_TRANSFER];
        const RcRegistryPosition upload = trace.cuts[VK_NATIVE_OUTPUT_UPLOAD];
        rt_log("resource-core native-output reader frame=%llu scene=%llu ordinal=%llu image=%#llx "
               "completed_scene=%llu completed_ordinal=%llu completed_batch=%llu completed_full=%d "
               "storage_scene=%llu storage_ordinal=%llu attachment_scene=%llu attachment_ordinal=%llu "
               "book_scene=%llu book_ordinal=%llu transfer_scene=%llu transfer_ordinal=%llu "
               "upload_scene=%llu upload_ordinal=%llu storage_cuts=%llu attachment_cuts=%llu book_cuts=%llu "
               "transfer_cuts=%llu upload_cuts=%llu duplicate_storage=%llu duplicate_attachment=%llu duplicate_book=%llu "
               "order_observation=emitted-effects",
               (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED),
               (unsigned long long)draw.position.scene, (unsigned long long)draw.position.ordinal,
               (unsigned long long)(uintptr_t)source->image, (unsigned long long)trace.completed.scene,
               (unsigned long long)trace.completed.ordinal, (unsigned long long)trace.completed_batch,
               trace.completed_full, (unsigned long long)storage.scene, (unsigned long long)storage.ordinal,
               (unsigned long long)attachment.scene, (unsigned long long)attachment.ordinal,
               (unsigned long long)book.scene, (unsigned long long)book.ordinal,
               (unsigned long long)transfer.scene, (unsigned long long)transfer.ordinal,
               (unsigned long long)upload.scene, (unsigned long long)upload.ordinal,
               (unsigned long long)trace.counts[VK_NATIVE_OUTPUT_STORAGE],
               (unsigned long long)trace.counts[VK_NATIVE_OUTPUT_ATTACHMENT],
               (unsigned long long)trace.counts[VK_NATIVE_OUTPUT_TARGET_BOOKKEEPING],
               (unsigned long long)trace.counts[VK_NATIVE_OUTPUT_TRANSFER],
               (unsigned long long)trace.counts[VK_NATIVE_OUTPUT_UPLOAD],
               (unsigned long long)trace.duplicate[VK_NATIVE_OUTPUT_STORAGE],
               (unsigned long long)trace.duplicate[VK_NATIVE_OUTPUT_ATTACHMENT],
               (unsigned long long)trace.duplicate[VK_NATIVE_OUTPUT_TARGET_BOOKKEEPING]);
    }
}
