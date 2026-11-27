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

static int shader_buffer_select(EffectStorageCapture *storage, RcRegistryPosition at, uint64_t authority_size) {
    if (!storage || !storage->finite_direct || !storage->written) return 0;
    VkRegularDeviceRead read;
    if (!vk_regular_device_read(storage->addr, authority_size, &storage->span, at, &read)) return 0;
    ShaderBufferSelection *selection = read.interval.mapping ? malloc(sizeof *selection) : NULL;
    if (!selection) {
        vk_regular_device_owner_release(read.owner, read.storage_kind);
        return 0;
    }
    *selection = (ShaderBufferSelection){.read = read, .refs = 1};
    storage->native = selection;
    storage->authority_size = authority_size;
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
            if (inputs->uniform_write_plan && effect_range_trace(effect_current)) {
                static unsigned rows;
                if (__atomic_fetch_add(&rows, 1, __ATOMIC_RELAXED) < 24)
                    rt_log("resource-core effect-range issued program=%llu scene=%llu ordinal=%llu stage=%u "
                           "set=%u binding=%u buffer=%p offset=%llu range=%llu narrowed=%d preserved=%u opaque=%d",
                           (unsigned long long)effect_current->program_serial,
                           (unsigned long long)effect_current->position.scene, (unsigned long long)effect_current->position.ordinal,
                           st, storage->set, storage->binding, (void *)read.descriptor.buffer,
                           (unsigned long long)read.descriptor.offset, (unsigned long long)read.descriptor.range,
                           inputs->narrowed, selected->preserved, resource_effects_is_opaque(effect_current->commands));
            }
            regular_device_bound(&read, REGULAR_DEVICE_SHADER_STORAGE, storage->binding);
        }
    }
}
