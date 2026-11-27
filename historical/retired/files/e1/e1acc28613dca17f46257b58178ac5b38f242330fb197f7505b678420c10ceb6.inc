static const char *regular_device_role_name(VkRegularDeviceRole role) {
    static const char *const names[] = {"vertex", "dispatch-indirect", "draw-indirect", "readonly-storage",
        "copy-source", "copy-destination", "fill", "shader-storage", "uniform", "index", "mesh-count"};
    return names[role];
}

static const char *regular_device_carrier(VkRegularBufferStorage kind) {
    return kind == REGULAR_STORAGE_NATIVE_MIRROR ? "mirror" :
           kind == REGULAR_STORAGE_NATIVE_IMPORT ? "import" : "pool";
}

static int regular_device_world_trace(void) {
    static int observation;
    int mode = __atomic_load_n(&observation, __ATOMIC_RELAXED);
    if (!mode) {
        mode = rt_knob("REGULAR_DEVICE_WORLD_TRACE", "0") ? 2 : 1;
        __atomic_store_n(&observation, mode, __ATOMIC_RELAXED);
    }
    return mode == 2 && frame_step_world_us() >= 0;
}

static void regular_device_note_bound(const VkRegularDeviceRead *read, VkRegularDeviceRole role, unsigned slot,
                                      uint64_t part) {
    const int trace = vk_regular_buffer_trace();
    const int world = regular_device_world_trace();
    if (trace || world) {
        static unsigned traced, world_traced[REGULAR_DEVICE_ROLE_COUNT][2];
        const int normalized = read->ordered_result ||
            (role == REGULAR_DEVICE_SHADER_STORAGE && read->interval.mapping != 0);
        const int keep_world = world && __atomic_fetch_add(&world_traced[role][normalized], 1, __ATOMIC_RELAXED) < 16;
        if (keep_world || (trace && __atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED) < 512)) {
            const char *name = regular_device_role_name(role);
            const int output = role == REGULAR_DEVICE_COPY_DESTINATION || role == REGULAR_DEVICE_FILL ||
                               role == REGULAR_DEVICE_SHADER_STORAGE;
            const char *authority = output ? "recorded-writer" : read->ordered_result ? "ordered-result" : "physical";
            static const char *const origins[] = {"none", "unmapped", "nonaffine", "copy-pending", "history-gap", "ready"};
            rt_log("resource-core regular-device bound role=%s scene=%llu ordinal=%llu part=%llu "
                   "slot=%u authority=%s carrier=%s world=%d address=%#llx mapping=%llu backing=%llu backing_offset=%llu allocation=%llu incarnation=%llu "
                   "buffer=%p offset=%llu range=%llu origin_queue=%llu source_generation=%llu origin_status=%s program=%llu origin_epoch=%llu origin_part=%llu",
                   name, (unsigned long long)read->at.scene, (unsigned long long)read->at.ordinal,
                   (unsigned long long)part, slot, authority,
                   regular_device_carrier(read->storage_kind), world,
                   (unsigned long long)read->address, (unsigned long long)read->interval.mapping,
                   (unsigned long long)read->interval.range.backing, (unsigned long long)read->interval.range.offset,
                   (unsigned long long)read->allocation, (unsigned long long)read->incarnation,
                   (void *)read->descriptor.buffer, (unsigned long long)read->descriptor.offset,
                   (unsigned long long)read->descriptor.range, (unsigned long long)read->origin.point,
                   (unsigned long long)read->source_generation, origins[read->mirror_origin],
                   (unsigned long long)read->program, (unsigned long long)read->origin.epoch,
                   (unsigned long long)read->origin.part);
        }
    }
}

static void regular_device_bound(VkRegularDeviceRead *read, VkRegularDeviceRole role, unsigned slot) {
    if (!read->owner) return;
    const uint64_t part = vk_regular_buffer_execute_use(read->owner, read->storage_kind, read->descriptor.buffer);
    regular_device_note_bound(read, role, slot, part);
    vk_regular_device_owner_release(read->owner, read->storage_kind);
    read->owner = NULL;
}

