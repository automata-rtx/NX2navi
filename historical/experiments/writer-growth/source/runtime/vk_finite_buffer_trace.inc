static void shader_buffer_trace_packed(VkExec *ex, int stage, const GfxShaderRes *res,
                                       VkDescriptorBufferInfo actual) {
    static int enabled;
    int mode = __atomic_load_n(&enabled, __ATOMIC_RELAXED);
    if (!mode) {
        mode = rt_knob("FINITE_BUFFER_TRACE", "0") ? 2 : 1;
        __atomic_store_n(&enabled, mode, __ATOMIC_RELAXED);
    }
    if (mode != 2) return;

    enum { MISSING_PACKET, GPA_OR_INDIRECT, UNSIZED, COMPATIBLE_CARRIER, OUTPUT_UNPROVED,
           PREPARED, REASONS };
    static const char *const reason_names[] = {"missing-packet", "gpa-or-indirect", "unsized",
                                               "compatible-carrier", "output-unproved", "prepared"};
    EffectInputCapture *capture = effect_capture_for_shader(ex, stage);
    EffectStorageCapture *slot = capture ? effect_storage_find(capture, res->set, res->binding) : NULL;
    uint64_t address = 0, extent = 0;
    int reason = MISSING_PACKET;
    const VkRegularDeviceRead zero = {0};
    const VkRegularDeviceRead *selected = &zero;
    if (res->ptr || ubo_ptr_res(res) || res->cbuf_slot == VK_GPA_CB_SLOT || res->count > 1)
        reason = GPA_OR_INDIRECT;
    if (slot) {
        address = slot->addr;
        extent = slot->authority_size;
        if (slot->finite_direct) {
            reason = COMPATIBLE_CARRIER;
            if (slot->native) {
                selected = &slot->native->read;
                reason = slot->native->bound && slot->native->preserved ? PREPARED : OUTPUT_UNPROVED;
            }
        } else if (reason != GPA_OR_INDIRECT) reason = UNSIZED;
    } else if (reason == MISSING_PACKET && stage >= 0 && stage < 8) {
        int uniform = 0;
        const int index = ssbo_slot(res, stage, &uniform);
        if (index >= 0 && index < 16 && !uniform) {
            const p_bind_buf *original = &ex->ssbo[stage][index];
            address = original->addr;
            extent = original->size;
            if (!extent) reason = UNSIZED;
        }
    }
    const unsigned world = frame_step_world_us() >= 0;
    static uint32_t seen[2][REASONS];
    if (__atomic_fetch_add(&seen[world][reason], 1, __ATOMIC_RELAXED) >= 6) return;
    const RcRegistryPosition read = vk_exec_resource_position();
    rt_log("finite-buffer: packed phase=descriptor role=shader-storage world=%u reason=%s "
           "program=%llu opcode=%u scene=%llu ordinal=%llu stage=%d set=%u binding=%u "
           "addr=%#llx requested=%llu buffer=%p offset=%llu range=%llu carrier=%s "
           "mapping=%llu backing=%llu allocation=%llu incarnation=%llu origin_queue=%llu",
        world, reason_names[reason], (unsigned long long)(ex->prog ? ex->prog->serial : 0),
        effect_current ? effect_current->opcode : 0, (unsigned long long)read.scene,
        (unsigned long long)read.ordinal, stage, res->set, res->binding, (unsigned long long)address,
        (unsigned long long)extent, (void *)actual.buffer, (unsigned long long)actual.offset, (unsigned long long)actual.range,
        selected->owner ? selected->storage_kind == REGULAR_STORAGE_NATIVE_MIRROR ? "mirror" : "pool" : "compatibility",
        (unsigned long long)selected->interval.mapping, (unsigned long long)selected->interval.range.backing,
        (unsigned long long)selected->allocation, (unsigned long long)selected->incarnation,
        (unsigned long long)selected->origin.point);
}

