static void regular_device_bound(VkRegularDeviceRead *read, VkRegularDeviceRole role, unsigned slot) {
    if (!read->owner) return;
    uint64_t part = vk_regular_buffer_execute_use(read->owner, read->storage_kind, read->descriptor.buffer);
    if (vk_regular_buffer_trace()) {
        static unsigned traced;
        const unsigned row = __atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED);
        if (row < 512) {
            const char *name = role == REGULAR_DEVICE_VERTEX ? "vertex" :
                role == REGULAR_DEVICE_DISPATCH_INDIRECT ? "dispatch-indirect" :
                role == REGULAR_DEVICE_DRAW_INDIRECT ? "draw-indirect" : "readonly-storage";
            rt_log("resource-core regular-device bound role=%s scene=%llu ordinal=%llu part=%llu "
                   "slot=%u address=%#llx mapping=%llu backing=%llu backing_offset=%llu allocation=%llu incarnation=%llu "
                   "buffer=%p offset=%llu range=%llu",
                   name, (unsigned long long)read->at.scene, (unsigned long long)read->at.ordinal,
                   (unsigned long long)part, slot, (unsigned long long)read->address, (unsigned long long)read->interval.mapping,
                   (unsigned long long)read->interval.range.backing, (unsigned long long)read->interval.range.offset,
                   (unsigned long long)read->allocation, (unsigned long long)read->incarnation,
                   (void *)read->descriptor.buffer, (unsigned long long)read->descriptor.offset,
                   (unsigned long long)read->descriptor.range);
        }
    }
    vk_regular_device_owner_release(read->owner, read->storage_kind);
    read->owner = NULL;
}

