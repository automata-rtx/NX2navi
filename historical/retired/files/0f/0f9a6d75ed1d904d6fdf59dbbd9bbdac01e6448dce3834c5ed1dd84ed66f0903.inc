struct ShaderBufferSelection {
    VkRegularDeviceRead read;
    uint32_t refs;
    uint8_t bound, preserved;
};

static void shader_buffer_release(void *opaque) {
    ShaderBufferSelection *selection = opaque;
    if (!selection || __atomic_sub_fetch(&selection->refs, 1, __ATOMIC_ACQ_REL)) return;
    vk_regular_device_owner_release(selection->read.owner, selection->read.storage_kind);
    free(selection);
}

static int shader_buffer_select(EffectStorageCapture *storage, RcRegistryPosition at, uint64_t authority_size,
                                const char **probe_gate) {
    if (probe_gate) *probe_gate = "storage-finite-direct";
    if (!storage || !storage->finite_direct || !storage->written) return 0;
    VkRegularDeviceRead read;
    if (probe_gate) *probe_gate = "native-provider";
    if (!vk_regular_device_read(storage->addr, authority_size, &storage->span, at, &read)) return 0;
    if (probe_gate) *probe_gate = read.interval.mapping ? "selection-allocation" :
        read.storage_kind == REGULAR_STORAGE_NATIVE_IMPORT ? "canonical-mapping-import" : "canonical-mapping";
    ShaderBufferSelection *selection = read.interval.mapping ? malloc(sizeof *selection) : NULL;
    if (!selection) {
        vk_regular_device_owner_release(read.owner, read.storage_kind);
        return 0;
    }
    *selection = (ShaderBufferSelection){.read = read, .refs = 1};
    storage->native = selection;
    storage->authority_size = authority_size;
    if (probe_gate) *probe_gate = "selected";
    return 1;
}

static int shader_buffer_preserve(void *opaque, RcRegistryBufferSpan span, RcRegistryPosition at, int *initialized) {
    const VkRegularDeviceRead *read = &((ShaderBufferSelection *)opaque)->read;
    *initialized = read->initialized;
    if (rc_registry_position_compare(at, read->at) || span.interval.mapping != read->interval.mapping ||
        span.interval.range.backing != read->interval.range.backing || span.interval.address < read->address ||
        span.interval.range.offset < read->interval.range.offset) return 0;
    const uint64_t within = span.interval.address - read->address;
    const RcRegistryBufferLocation location = regular_buffer_location(read);
    return within <= read->interval.range.size && span.interval.range.size <= read->interval.range.size - within &&
        span.interval.range.offset - read->interval.range.offset == within &&
        span.native.allocation == location.allocation && span.native.incarnation == location.incarnation &&
        span.native.offset >= location.offset && span.native.offset - location.offset == within;
}

static void shader_buffer_prepare_write(EffectStorageCapture *storage) {
    ShaderBufferSelection *selected = storage->native;
    if (!selected) return;
    const VkRegularDeviceRead *read = &selected->read;
    if (rc_registry_position_compare(vk_exec_resource_position(), read->at) ||
        storage->descriptor.buffer != read->descriptor.buffer || storage->descriptor.offset != read->descriptor.offset ||
        storage->descriptor.range > read->descriptor.range) return;
    selected->bound = 1;
    // A physical-only path may still bind this exact allocation. A simultaneous opaque/GPA writer
    // has no proved same-carrier relation, so it cannot take part in this preserved version.
    if (!effect_current || effect_current->gpa_unknown) return;
    for (uint32_t i = 0; i < effect_current->gpa_count; ++i) {
        const VkGpaEffectRange *gpa = &effect_current->gpa_effects[i];
        if (gpa->addr < read->address + read->interval.range.size &&
            read->address < gpa->addr + gpa->size) return;
    }
    if (!resource_effects_buffer_prepare_within(read->interval)) return;
    const RcRegistryBufferLocation location = regular_buffer_location(read);
    resource_effects_buffer_access_native(&read->interval, 1, read->address, location);
    if (selected->preserved) return;
    __atomic_add_fetch(&selected->refs, 1, __ATOMIC_RELAXED);
    if (resource_effects_buffer_preserve_native(&read->interval, 1, read->address, location,
            selected, shader_buffer_preserve, shader_buffer_release)) selected->preserved = 1;
    else shader_buffer_release(selected);
}

static void effect_native_storage_issued(VkExec *ex) {
    if (!effect_current || !effect_current->program || ex->prog != effect_current->program) return;
    for (uint32_t st = 0; st < 8; ++st) {
        EffectInputCapture *inputs = effect_current->capture[st];
        for (uint32_t i = 0; inputs && i < inputs->storage_count; ++i) {
            const EffectStorageCapture *storage = &inputs->storage[i];
            ShaderBufferSelection *selected = storage->native;
            if (!selected || !selected->bound) continue;
            selected->bound = 0;
            VkRegularDeviceRead read = selected->read;
            read.program = effect_current->program_serial;
            resource_effects_trace_buffer_issued(effect_current->commands, &read.interval, 1,
                (ResourceBufferIssueTrace){.program = effect_current->program_serial,
                    .buffer = (uintptr_t)read.descriptor.buffer, .offset = storage->descriptor.offset,
                    .size = storage->descriptor.range, .opcode = effect_current->opcode,
                    .stage = st, .set = storage->set, .binding = storage->binding});
            vk_regular_device_owner_retain(read.owner, read.storage_kind);
            read.descriptor.range = storage->descriptor.range;
            if (effect_current->mesh_writer_track && st == NVN_STAGE_MESH && storage->set == 0 && storage->binding == 5) {
                const uint64_t part = vk_regular_buffer_execute_use(read.owner, read.storage_kind, read.descriptor.buffer);
                regular_device_note_bound(&read, REGULAR_DEVICE_SHADER_STORAGE, storage->binding, part);
                vk_regular_device_owner_release(read.owner, read.storage_kind);
                effect_current->mesh_writer_part = part;
                rt_log("mesh-writer phase=issue scene=%llu ordinal=%llu part=%llu mapping=%llu backing=%llu allocation=%llu incarnation=%llu preserved=%u",
                       (unsigned long long)effect_current->position.scene, (unsigned long long)effect_current->position.ordinal,
                       (unsigned long long)part, (unsigned long long)selected->read.interval.mapping,
                       (unsigned long long)selected->read.interval.range.backing, (unsigned long long)selected->read.allocation,
                       (unsigned long long)selected->read.incarnation, selected->preserved);
            } else regular_device_bound(&read, REGULAR_DEVICE_SHADER_STORAGE, storage->binding);
        }
    }
}
