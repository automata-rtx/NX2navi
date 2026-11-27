static VkRegularInlineUpdate inline_uniform_update_begin(const VkExec *ex, const p_update_ub *u,
                                                         const VkMemSpan *span) {
    VkRegularInlineUpdate write = {0};
    const RcRegistryPosition read = vk_exec_resource_position();
    if (read.scene != ex->fence || read.ordinal == UINT64_MAX || (read.ordinal & 1) ||
        !span->pool || span->alloc || !vk_exec_recording_command()) return write;
    const uint64_t mapping = mem_mapping_serial();
    if (!mapping || !mem_mapping_range_unchanged(u->dst, u->size, mapping) ||
        !vk_regular_device_read(u->dst, u->size, span, read, &write.carrier))
        return write;
    if (write.carrier.storage_kind != REGULAR_STORAGE_NATIVE_MIRROR) {
        vk_regular_device_owner_release(write.carrier.owner, write.carrier.storage_kind);
        return (VkRegularInlineUpdate){0};
    }
    // The copy will overwrite this exact patch. Its normalized result does not claim the rest of the UBO.
    if (write.carrier.interval.mapping) {
        const RcRegistryBufferLocation location = regular_buffer_location(&write.carrier);
        resource_effects_buffer_prepare_native(&write.carrier.interval, 1, u->dst, location);
        resource_effects_buffer_access_native(&write.carrier.interval, 1, u->dst, location);
    }
    write.output = (RcRegistryPosition){read.scene, read.ordinal + 1};
    write.command = vk_exec_recording_command();
    write.mapping_cutoff = mapping;
    write.memory_class = span->cls;
    return write;
}

static VkRegularInlineUpdate inline_uniform_update_issued(const VkExec *ex, VkRegularInlineUpdate write) {
    if (!write.carrier.owner) return write;
    // The GPU mirror was already synchronized by VK_MEM_PICK. The emitted write and untouched
    // bytes are visible through this slot's original in-order commands and the existing barriers.
    if (ex->fence == write.output.scene && write.command == vk_exec_recording_command())
        write.part = vk_regular_buffer_execute_use(write.carrier.owner, write.carrier.storage_kind,
                                                   write.carrier.descriptor.buffer);
    vk_regular_device_owner_release(write.carrier.owner, write.carrier.storage_kind);
    return write.part ? write : (VkRegularInlineUpdate){0};
}

static const VkRegularInlineUpdate *inline_uniform_update(const VkExec *ex) {
    // Workers inherit the old byte journal but have different native command ordering.
    if (vk_exec_in_chunk() || UPD.fence != ex->fence || !UPD.n) return NULL;
    const VkRegularInlineUpdate *write = &UPD.u[(UPD.n - 1) % UPD_N].native;
    return write->part && write->command == vk_exec_recording_command() ? write : NULL;
}

static int inline_uniform_overlap(const VkRegularInlineUpdate *write, uint64_t address, uint64_t bytes) {
    const uint64_t start = write->carrier.address;
    return address && bytes && start >= address && start - address < bytes &&
        write->carrier.descriptor.range <= bytes - (start - address);
}

static int inline_uniform_bind_needed(const VkExec *ex, const VkPipeInfo *info) {
    const VkRegularInlineUpdate *write = inline_uniform_update(ex);
    if (!write) return 0;
    for (uint32_t i = 0; i < info->n_bindings; i++) {
        const VkPipeBinding *binding = &info->bindings[i];
        const int stage = nvn_stage_of(binding->stage);
        if (binding->kind != GFX_RES_UBO || stage < 0 || stage >= 8) continue;
        for (uint32_t k = 0; k < binding->count; k++) {
            const int slot = binding->res->slot + (int)k;
            if (slot < 3 || slot - 3 >= 18) continue;
            const p_bind_buf *ubo = &ex->ubo[stage][slot - 3];
            if (inline_uniform_overlap(write, ubo->addr, ubo->size)) return 1;
        }
    }
    return 0;
}

static int inline_uniform_input(VkExec *ex, unsigned member, uint64_t address, uint64_t bytes,
                                uint64_t alignment, VkDescriptorBufferInfo *out) {
    DrawCtx *cx = ex->dc;
    if (!cx->regular_graphics || !cx->inline_uniform_binding || cx->inline_uniform_count == sizeof cx->inline_uniform / sizeof cx->inline_uniform[0])
        return 0;
    const VkRegularInlineUpdate *write = inline_uniform_update(ex);
    if (!write || !inline_uniform_overlap(write, address, bytes) ||
        write->part != vk_regular_buffer_current_part(ex->fence)) return 0;
    VkRegularDeviceRead read;
    if (!vk_regular_inline_uniform_read(write, address, bytes, alignment, vk_exec_resource_position(), &read)) return 0;
    const uint64_t part = vk_regular_buffer_execute_use(read.owner, read.storage_kind, read.descriptor.buffer);
    vk_regular_device_owner_release(read.owner, read.storage_kind);
    if (part != write->part) return 0;
    cx->inline_uniform[cx->inline_uniform_count++] = (typeof(cx->inline_uniform[0])){
        .descriptor = read.descriptor, .read = read.at, .write = write->output, .part = part,
        .allocation = read.allocation, .incarnation = read.incarnation,
        .changed_offset = write->carrier.address - address, .changed_bytes = write->carrier.descriptor.range,
        .member = member};
    // The mirror lease now belongs to the recording, including worker completion or abandon.
    count_use(cx, write->memory_class, VK_MUSE_UBO, read.descriptor.range);
    if (rt_trace & RT_TRACE_PERF) vk_mem_bound_note(read.owner);
    *out = read.descriptor;
    return 1;
}

static void inline_uniform_issued(const VkExec *ex) {
    DrawCtx *cx = ex->dc;
    if (!cx->inline_uniform_count) return;
    const RcRegistryPosition read = vk_exec_resource_position();
    const unsigned world = frame_step_world_us() >= 0;
    static unsigned reports[2];
    for (unsigned i = 0; i < cx->inline_uniform_count; ++i) {
        const typeof(cx->inline_uniform[0]) *row = &cx->inline_uniform[i];
        if (rc_registry_position_compare(row->read, read) ||
            __atomic_fetch_add(&reports[world], 1, __ATOMIC_RELAXED) >= 16)
            continue;
        rt_log("resource-core inline-uniform issued world=%u scene=%llu ordinal=%llu writer_ordinal=%llu "
               "part=%llu allocation=%llu incarnation=%llu slot=%u buffer=%p offset=%llu bytes=%llu "
               "updated_offset=%llu updated_bytes=%llu provider=ordered-mirror",
               world, (unsigned long long)read.scene, (unsigned long long)read.ordinal,
               (unsigned long long)row->write.ordinal, (unsigned long long)row->part,
               (unsigned long long)row->allocation, (unsigned long long)row->incarnation, row->member,
               (void *)row->descriptor.buffer, (unsigned long long)row->descriptor.offset,
               (unsigned long long)row->descriptor.range, (unsigned long long)row->changed_offset,
               (unsigned long long)row->changed_bytes);
    }
    cx->inline_uniform_count = 0;
}
