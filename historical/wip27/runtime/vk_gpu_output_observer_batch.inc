// Only the small number of observed exact recording batches enter this table.
static uint64_t gpu_output_batch_log[64];

static void gpu_output_batch_note(uint64_t id, unsigned state) {
    if (!id || id > UINT64_MAX >> 3) return;
    uint64_t *entry = &gpu_output_batch_log[id % (sizeof gpu_output_batch_log / sizeof *gpu_output_batch_log)];
    uint64_t value = __atomic_load_n(entry, __ATOMIC_ACQUIRE);
    while ((value >> 3) <= id && !__atomic_compare_exchange_n(entry, &value, (id << 3) | state, 1,
                                                              __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
}

static uint64_t gpu_output_batch_track_locked(uint64_t fence) {
    TextureUseBatch *batch = texture_use_active(fence, 0);
    if (!batch) return 0;
    gpu_output_batch_note(batch->id, GPU_OUTPUT_BATCH_RECORDING);
    return batch->id;
}

static void gpu_output_batch_transition(uint64_t id, unsigned state) {
    uint64_t *entry = &gpu_output_batch_log[id % (sizeof gpu_output_batch_log / sizeof *gpu_output_batch_log)];
    uint64_t value = __atomic_load_n(entry, __ATOMIC_ACQUIRE);
    while ((value >> 3) == id && !__atomic_compare_exchange_n(entry, &value, (id << 3) | state, 1,
                                                              __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
}

int vk_gpu_output_batch_fate(uint64_t id) {
    uint64_t value = __atomic_load_n(&gpu_output_batch_log[id % (sizeof gpu_output_batch_log / sizeof *gpu_output_batch_log)],
                                     __ATOMIC_ACQUIRE);
    return id && (value >> 3) == id ? (int)(value & 7) : GPU_OUTPUT_BATCH_UNKNOWN;
}
