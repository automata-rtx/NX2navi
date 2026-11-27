uint64_t vk_regular_buffer_execute_use(void *storage, VkRegularBufferStorage kind, VkBuffer buffer) {
    lock();
    TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(), 1);
    if (!storage || !batch) rt_fatal("vk: regular buffer issued without recorded storage custody");
    RegularBufferBatchUse *use = batch->buffers;
    while (use && use->storage != storage) use = use->next;
    if (!use) {
        use = malloc(sizeof *use);
        if (!use) rt_fatal("vk: out of memory for regular buffer recording custody");
        vk_regular_buffer_storage_retain(storage, kind);
        *use = (RegularBufferBatchUse){.next = batch->buffers, .storage = storage, .kind = kind, .buffer = buffer};
        batch->buffers = use;
    }
    uint64_t part = batch->id;
    unlock();
    return part;
}

static void regular_buffer_batch_release(TextureUseBatch *batch) {
    int trace = batch->buffers && vk_regular_buffer_trace();
    for (RegularBufferBatchUse *use = batch->buffers; use;) {
        RegularBufferBatchUse *next = use->next;
        static unsigned traced;
        if (trace && traced++ < 512) {
            uint32_t disposition = __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE);
            rt_log("resource-core regular-buffer retire scene=%llu part=%llu buffer=%p kind=%u disposition=%s",
                (unsigned long long)batch->fence, (unsigned long long)batch->id, (void *)use->buffer,
                (unsigned)use->kind, disposition == TEXTURE_BATCH_HANDED ? "completed" : "canceled");
        }
        vk_regular_buffer_storage_release(use->storage, use->kind);
        free(use);
        use = next;
    }
}
