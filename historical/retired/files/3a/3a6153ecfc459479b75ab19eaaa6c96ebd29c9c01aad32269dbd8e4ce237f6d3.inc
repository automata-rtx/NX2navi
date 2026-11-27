// The actual packed descriptor points at a coherent range owned by this recording. Check that range,
// including the generated group's prefix and the four original pushed words, before using the recipe.
static int native_output_c0(VkExec *ex, VkDescriptorBufferInfo packet, int32_t words[4]) {
    const DrawCtx *cx = ex->dc;
    const CbRes *owner = cx->res;
    const uint8_t *control, *code;
    uint32_t length;
    if (!owner || cx->res_fence != ex->fence || packet.range != VK_C0_BYTES || !packet.buffer || !ex->prog ||
        !find_stage(ex->dc, ex->prog, NVN_STAGE_CS, &control, &code, &length) ||
        !ctl_nvn2(control) || nvn2_cs_tables_at(control) < 0x78) return 0;
    for (int i = 0; i < owner->nchunks; ++i) {
        const Chunk *chunk = &owner->chunks[i];
        if (chunk->buf != packet.buffer || packet.offset > chunk->used || packet.range > chunk->used - packet.offset)
            continue;
        const uint8_t *bound = chunk->map + packet.offset;
        if (memcmp(bound, cx->c0_dim, sizeof cx->c0_dim) ||
            memcmp(bound + 0x68, ex->cs_push + 0x58, 4 * sizeof *words)) return 0;
        memcpy(words, bound + 0x68, 4 * sizeof *words);
        return 1;
    }
    return 0;
}

static void native_output_capture(VkExec *ex, const VkPipeInfo *info, const VkDescSlot *slots) {
    NativeOutputDispatch *result = &ex->dc->native_output;
    const RcRegistryPosition at = vk_exec_resource_position();
    if (!rc_registry_position_valid(at) || (at.ordinal & 1) || !ex->prog || info->pool ||
        vk_pipeline_native_output_recipe(info) != VK_NATIVE_OUTPUT_P102) return;
    const VkPipeBinding *input = NULL, *output = NULL;
    uint32_t input_index = 0, output_index = 0;
    for (uint32_t i = 0, pos = 0; i < info->n_bindings; ++i) {
        const VkPipeBinding *b = &info->bindings[i];
        const uint32_t index = pos;
        pos += b->count ? b->count : 1;
        if (b->set || (b->binding != 3 && b->binding != 4)) continue;
        if (!b->res || b->stage != GFX_STAGE_CS || b->count > 1) return;
        if (b->binding == 4) {
            if (input || b->kind != GFX_RES_UBO || b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || b->res->slot) return;
            input = b;
            input_index = index;
        } else {
            if (output || b->kind != GFX_RES_IMG || b->type != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
                b->res->type != 3 || b->res->slot < 0 || b->res->slot >= 32 || !(b->res->flags & 4)) return;
            output = b;
            output_index = index;
        }
    }
    if (!input || !output) return;

    int32_t words[4];
    const VkDescriptorBufferInfo packet = slots[input_index].buffer;
    const VkDescriptorImageInfo image_desc = slots[output_index].image;
    const VkImage image = ex->dc->bind_images[output_index];
    const uint64_t handle = ex->img[NVN_STAGE_CS][output->res->slot];
    const char *refusal = "c0-packet-unavailable";
    if (!native_output_c0(ex, packet, words)) goto refused;
    refusal = "storage-plane-unavailable";
    if (!image || !image_desc.imageView || !handle || image_desc.imageLayout != VK_IMAGE_LAYOUT_GENERAL) goto refused;
    unsigned w = 0;
    while (w < ex->dc->n_storage_writes && ex->dc->storage_writes[w].image != image) ++w;
    if (w == ex->dc->n_storage_writes) goto refused;
    vk_texture_lock();
    const ViewNode *view = views_by_image.klen ? nvn_hm_get(&views_by_image, &image) : NULL;
    while (view && view->view != image_desc.imageView) view = view->next;
    const int exact_view = view && view->k.type == VK_IMAGE_VIEW_TYPE_2D && view->k.format == VK_FORMAT_R32_UINT &&
        view->k.aspect == VK_IMAGE_ASPECT_COLOR_BIT && !view->k.level0 && view->k.levels == 1 &&
        !view->k.layer0 && view->k.layers == 1;
    VkNativeOutputTarget target;
    if (!exact_view || !vk_texture_native_output_target_locked(NVN_HANDLE_TEX(handle), image, &target)) {
        vk_texture_unlock();
        goto refused;
    }
    vk_texture_unlock();
    RcRegistryPosition output_cut = at;
    output_cut.ordinal |= 1;
    refusal = "unproved-canonical-writes";
    if (vk_native_effect_writer_check(target.interval.range, output_cut, image, (uint32_t)output->res->slot + 1) !=
        VK_NATIVE_EFFECT_READY) goto refused;
    VkNativeOutputCoverage coverage;
    refusal = "unproved-coverage";
    if (!vk_native_output_coverage(words, ex->dc->c0_dim, target.width, target.height, &coverage)) goto refused;
    VkNativeOutputVersion reserved = {.target = target, .coverage = coverage, .position = output_cut,
        .packet = packet, .view = image_desc.imageView, .program = ex->prog->serial, .fence = ex->fence};
    memcpy(reserved.words, words, sizeof words);
    refusal = "output-capacity-or-prefix";
    if (!vk_texture_native_output_prepare(&reserved)) goto refused;
    *result = (NativeOutputDispatch){.target = target, .packet = packet, .at = at, .fence = ex->fence,
        .program = ex->prog->serial, .view = image_desc.imageView, .packet_owner = ex->dc->res, .coverage = coverage};
    memcpy(result->words, words, sizeof words);
    extern void focused_c0_after_packet(uint8_t *, VkDescriptorBufferInfo, const int32_t *);
    focused_c0_after_packet(ex->cs_push, packet, words);
    if (coverage.full) vk_texture_plane_output_prepare(&target, output_cut, &result->plane);
    return;

refused:
    if (rt_knob("NATIVE_CUSTODY_LOG", "0")) {
        static uint64_t windows[5];
        const unsigned reason = !strcmp(refusal, "c0-packet-unavailable") ? 0 :
            !strcmp(refusal, "storage-plane-unavailable") ? 1 : !strcmp(refusal, "unproved-canonical-writes") ? 2 :
            !strcmp(refusal, "unproved-coverage") ? 3 : 4;
        const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
        const uint64_t window = frame / 120 + 1;
        if (__atomic_exchange_n(&windows[reason], window, __ATOMIC_RELAXED) != window)
            rt_log("resource-core native-output qualification reason=%s frame=%llu scene=%llu ordinal=%llu program=%llu",
                   refusal, (unsigned long long)frame, (unsigned long long)at.scene, (unsigned long long)at.ordinal,
                   (unsigned long long)ex->prog->serial);
    }
}

static void native_output_issued(VkExec *ex) {
    const NativeOutputDispatch captured = ex->dc->native_output;
    ex->dc->native_output = (NativeOutputDispatch){0};
    const RcRegistryPosition at = vk_exec_resource_position();
    if (!captured.target.owner || captured.packet_owner != ex->dc->res || captured.fence != ex->fence ||
        rc_registry_position_compare(captured.at, at) || !ex->prog || captured.program != ex->prog->serial) return;
    VkNativeOutputVersion version = {.target = captured.target, .coverage = captured.coverage, .position = captured.at,
        .view = captured.view, .packet = captured.packet, .program = captured.program, .fence = captured.fence,
        .batch = captured.target.batch};
    version.position.ordinal |= 1;
    memcpy(version.words, captured.words, sizeof version.words);
    vk_texture_native_output_issued(&version);
}
