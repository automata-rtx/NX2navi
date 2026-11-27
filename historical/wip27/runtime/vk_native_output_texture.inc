static int native_output_sample(void) {
    if (!rt_knob("NATIVE_CUSTODY_LOG", "0")) return 0;
    static uint64_t sampled_window;
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    const uint64_t window = frame / 120 + 1;
    return __atomic_exchange_n(&sampled_window, window, __ATOMIC_RELAXED) != window;
}

static void native_output_report(const VkNativeOutputVersion *v, const char *phase) {
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    const VkNativeOutputTarget *t = &v->target;
    const VkNativeOutputCoverage *c = &v->coverage;
    rt_log("resource-core native-output %s frame=%llu program=%llu opcode=27 scene=%llu ordinal=%llu "
           "batch=%llu fence=%llu native_owner=%llu content_epoch=%llu image=%#llx view=%#llx set=0 binding=3 format=98 base_format=122 "
           "original_registration=%llu original_serial=%llu selected_serial=%llu mapping=%llu backing=%llu "
           "offset=%#llx bytes=%#llx c0_buffer=%#llx c0_offset=%llu c0_bytes=%llu "
           "max_x=%d max_y=%d origin_x=%d origin_y=%d x=%u y=%u width=%u height=%u full=%d",
           phase, (unsigned long long)frame, (unsigned long long)v->program, (unsigned long long)v->position.scene,
           (unsigned long long)v->position.ordinal, (unsigned long long)v->batch, (unsigned long long)v->fence,
           (unsigned long long)t->owner, (unsigned long long)t->content_epoch, (unsigned long long)(uintptr_t)t->image, (unsigned long long)(uintptr_t)v->view,
           (unsigned long long)t->registration, (unsigned long long)t->requested_serial, (unsigned long long)t->selected_serial,
           (unsigned long long)t->interval.mapping, (unsigned long long)t->interval.range.backing,
           (unsigned long long)t->interval.range.offset, (unsigned long long)t->interval.range.size,
           (unsigned long long)(uintptr_t)v->packet.buffer, (unsigned long long)v->packet.offset,
           (unsigned long long)v->packet.range, v->words[0], v->words[1], v->words[2], v->words[3],
           c->x, c->y, c->width, c->height, c->full);
}

int vk_texture_native_output_target_locked(int id, VkImage image, VkNativeOutputTarget *out) {
    if (id < 0 || id >= ntslots || !tslots[id].used) return 0;
    const TexSlot *slot = &tslots[id];
    const tex_t *requested = &slot->t;
    if (requested->d.format != NVN_FORMAT_RGB9E5F || requested->d.target != NVN_TEXTURE_TARGET_2D ||
        !slot->has_view || !slot->v.set_format || slot->v.format != NVN_FORMAT_R32UI ||
        (slot->v.set_target && slot->v.target != NVN_TEXTURE_TARGET_2D) ||
        (slot->v.set_levels && (slot->v.base_level || slot->v.nlevels != 1)) ||
        (slot->v.set_layers && (slot->v.min_layer || slot->v.nlayers != 1))) return 0;
    const uint64_t address = (uintptr_t)requested->mem;
    const Tex *selected = nvn_hm_get(&by_addr, &address);
    while (selected && selected->pub.image != image) selected = selected->next_at;
    if (!selected || !native_output_shape(selected) || selected->pub.gone ||
        selected->t.d.format != NVN_FORMAT_R11G11B10F || requested->d.width != selected->pub.width ||
        requested->d.height != selected->pub.height || requested->L.size != selected->t.L.size) return 0;
    VkNativeMapping original, realized;
    if (!vk_native_mapping_capture(requested, &original) || !vk_native_mapping_capture(&selected->t, &realized) ||
        !vk_native_mapping_equal(&original, &realized)) return 0;
    uint64_t batch;
    VkNativeImageHold *hold = texture_native_use(requested, image, &batch, 1, NULL);
    VkNativeImageFact fact;
    if (!hold || !vk_native_image_fact(hold, &fact, NULL) || !fact.output_content_epoch) return 0;
    *out = (VkNativeOutputTarget){.hold = hold, .image = image, .interval = original.interval, .recipe = selected->pub,
        .batch = batch, .owner = fact.generation, .content_epoch = fact.output_content_epoch,
        .registration = sinfo[id] >> 16,
        .requested_serial = requested->serial, .selected_serial = selected->t.serial,
        .width = selected->pub.width, .height = selected->pub.height};
    return out->registration != 0;
}

int vk_texture_plane_output_prepare(const VkNativeOutputTarget *target, RcRegistryPosition output,
                                    VkImagePlaneWrite *write) {
    if (!target->hold || !target->image || !target->batch) return 0;
    lock();
    const uint64_t address = target->interval.address;
    const Tex *owner = nvn_hm_get(&by_addr, &address);
    while (owner && owner->pub.image != target->image) owner = owner->next_at;
    VkImagePlane plane;
    int ready = owner && owner->t.serial == target->selected_serial &&
        resource_effects_image_prepare_intervals((uint64_t)(uintptr_t)target->image, &target->interval, 1) &&
        vk_native_plane_acquire(target->hold, &owner->t, &target->recipe, &plane);
    if (ready) *write = (VkImagePlaneWrite){.plane = plane, .native = target->hold, .output = output,
                                         .batch = target->batch};
    unlock();
    return ready;
}

int vk_texture_native_output_prepare(VkNativeOutputVersion *v) {
    lock();
    TextureUseBatch *batch = texture_use_active(v->fence, 0);
    if (!batch || batch->id != v->target.batch || texture_uses.output_nodes >= TEXTURE_USE_LIMIT) {
        unlock();
        return 0;
    }
    for (TextureOutputUse *use = batch->outputs; use; use = use->next) {
        if (rc_registry_position_compare(use->version.position, v->position)) continue;
        if (use->issued || use->version.target.owner != v->target.owner || use->version.view != v->view ||
            memcmp(use->version.words, v->words, sizeof v->words)) {
            unlock();
            return 0;
        }
        v->batch = batch->id;
        use->version = *v;
        unlock();
        return 1;
    }
    TextureOutputUse *use = malloc(sizeof *use);
    if (!use) { unlock(); return 0; }
    if (v->coverage.full && !vk_native_output_watch(v->target.interval, v->position, v->target.image, v->target.owner, batch->id)) {
        free(use);
        unlock();
        return 0;
    }
    v->batch = batch->id;
    *use = (TextureOutputUse){.next = batch->outputs, .version = *v};
    batch->outputs = use;
    texture_uses.output_nodes++;
    if (texture_uses.output_nodes > texture_uses.peak_output) texture_uses.peak_output = texture_uses.output_nodes;
    unlock();
    return 1;
}

void vk_texture_native_output_issued(const VkNativeOutputVersion *v) {
    lock();
    TextureUseBatch *batch = texture_use_active(v->fence, 0);
    if (batch && batch->id == v->batch)
        for (TextureOutputUse *use = batch->outputs; use; use = use->next) {
            if (!use->issued && use->version.target.owner == v->target.owner &&
                !rc_registry_position_compare(use->version.position, v->position)) {
                use->issued = 1;
                if ((use->reported = native_output_sample())) native_output_report(v, "issued");
                break;
            }
        }
    unlock();
}

static const VkNativeOutputVersion *texture_output_in_batch(const TextureUseBatch *batch, VkImage image,
    RcRegistryPosition writer, uint64_t owner, uint64_t writer_batch) {
    if (!batch || batch->id != writer_batch) return NULL;
    for (const TextureOutputUse *use = batch->outputs; use; use = use->next)
        if (use->issued && use->version.coverage.full && use->version.target.image == image &&
            use->version.target.owner == owner && !rc_registry_position_compare(use->version.position, writer))
            return &use->version;
    return NULL;
}

int vk_texture_native_output_read_locked(int id, RcRegistryPosition read, uint64_t fence,
    VkNativeOutputVersion *version, view_t *view, int *has_view, VkNativeEffectResult *reason) {
    if (id < 0 || id >= ntslots || !tslots[id].used) return 0;
    const TexSlot *slot = &tslots[id];
    const tex_t *recipe = &slot->t;
    if (recipe->d.format != NVN_FORMAT_R11G11B10F || recipe->d.target != NVN_TEXTURE_TARGET_2D ||
        recipe->d.levels != 1 || !nvn_gpu_only((uintptr_t)recipe->mem)) return 0;
    *view = slot->v;
    *has_view = slot->has_view;
    if (*has_view && ((view->set_format && view->format != recipe->d.format) ||
        (view->set_target && view->target != NVN_TEXTURE_TARGET_2D) ||
        (view->set_levels && (view->base_level || view->nlevels != 1)) ||
        (view->set_layers && (view->min_layer || view->nlayers != 1)))) return 0;
    VkNativeMapping current;
    *reason = VK_NATIVE_EFFECT_TOPOLOGY;
    if (!vk_native_mapping_capture(recipe, &current)) return -1;
    RcRegistryPosition end = {read.scene, read.ordinal | 1}, writer;
    VkImage image;
    uint64_t owner, writer_batch;
    *reason = vk_native_output_candidate(current.interval, end, &writer, &image, &owner, &writer_batch);
    if (*reason != VK_NATIVE_EFFECT_READY) return -1;

    TextureUseBatch *active = texture_use_active(fence, 0);
    const VkNativeOutputVersion *held = texture_output_in_batch(active, image, writer, owner, writer_batch);
    int fate = held ? VK_NATIVE_OUTPUT_ACTIVE : VK_NATIVE_OUTPUT_COMPLETED;
    for (TextureUseBatch *batch = texture_uses.sealed_head; !held && batch; batch = batch->next) {
        if (batch->fence >= fence) continue;
        if (__atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE) != TEXTURE_BATCH_HANDED) continue;
        held = texture_output_in_batch(batch, image, writer, owner, writer_batch);
        if (held) fate = VK_NATIVE_OUTPUT_HANDED;
    }
    uint64_t batch;
    VkNativeImageHold *use = texture_native_use(recipe, image, &batch, 1, NULL);
    VkNativeImageFact fact;
    if (!use || !vk_native_image_fact(use, &fact, NULL) || fact.generation != owner) return -1;
    if (held) *version = *held;
    else if (!vk_native_image_output_completed(use, writer, writer_batch, version)) return -1;
    if (version->target.content_epoch != fact.output_content_epoch ||
        version->target.width != recipe->d.width || version->target.height != recipe->d.height ||
        !vk_texture_image_live_locked(&version->target.recipe)) return -1;
    if (!*has_view || !view->set_swizzle) {
        uint8_t swizzle[] = {recipe->d.swizzle_r, recipe->d.swizzle_g, recipe->d.swizzle_b, recipe->d.swizzle_a};
        if (!(swizzle[0] | swizzle[1] | swizzle[2] | swizzle[3])) {
            swizzle[0] = NVN_TEXTURE_SWIZZLE_R;
            swizzle[1] = NVN_TEXTURE_SWIZZLE_G;
            swizzle[2] = NVN_TEXTURE_SWIZZLE_B;
            swizzle[3] = NVN_TEXTURE_SWIZZLE_A;
        }
        memcpy(view->swz, swizzle, sizeof swizzle);
        view->set_swizzle = 1;
        *has_view = 1;
    }
    return fate;
}

static void texture_output_uses_release(TextureUseBatch *batch) {
    const int handed = __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE) == TEXTURE_BATCH_HANDED;
    for (TextureOutputUse *use = batch->outputs; use;) {
        TextureOutputUse *next = use->next;
        if (handed && use->issued) vk_native_image_output_complete(&use->version);
        if (use->reported) native_output_report(&use->version, handed ? "completed" : "canceled");
        free(use);
        texture_uses.output_nodes--;
        use = next;
    }
}

uint64_t vk_texture_output_observe_part(uint64_t fence) {
    lock();
    const TextureUseBatch *batch = texture_use_active(fence, 0);
    const uint64_t id = batch ? batch->id : 0;
    unlock();
    return id;
}
