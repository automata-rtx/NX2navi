typedef struct {
    uint64_t serial;
    VkPresentWriter last, full_seed;
} PresentWriterSlot;

static PresentWriterSlot present_writer_slots[8];
static unsigned present_writer_next;

static PresentWriterSlot *present_writer_find(uint64_t serial) {
    for (unsigned i = 0; i < sizeof present_writer_slots / sizeof *present_writer_slots; ++i)
        if (serial && __atomic_load_n(&present_writer_slots[i].serial, __ATOMIC_ACQUIRE) == serial)
            return &present_writer_slots[i];
    return NULL;
}

void vk_present_window_observe(const tex_t *texture) {
    if (!vk_present_observe_on() || !texture || !texture->serial) return;
    lock();
    if (!present_writer_find(texture->serial)) {
        unsigned slot = present_writer_next++ % (sizeof present_writer_slots / sizeof *present_writer_slots);
        PresentWriterSlot *entry = &present_writer_slots[slot];
        entry->last = entry->full_seed = (VkPresentWriter){0};
        __atomic_store_n(&entry->serial, texture->serial, __ATOMIC_RELEASE);
    }
    unlock();
}

void vk_present_writer_observe(const tex_t *texture, const VkPresentWriter *writer) {
    if (!texture || !present_writer_find(texture->serial) || !writer->image || !writer->scene) return;
    lock();
    PresentWriterSlot *slot = present_writer_find(texture->serial);
    if (slot && (slot->last.scene < writer->scene ||
                 (slot->last.scene == writer->scene && slot->last.ordinal <= writer->ordinal))) {
        VkPresentWriter observed = *writer;
        observed.batch = gpu_output_batch_track_locked(writer->fence);
        slot->last = observed;
        if (observed.whole && observed.kind != PRESENT_WRITER_DRAW) slot->full_seed = observed;
    }
    unlock();
}

static void present_writer_texture_replaced(uint64_t serial, VkImage image) {
    if (!image || !vk_present_observe_on()) return;
    PresentWriterSlot *slot = present_writer_find(serial);
    if (!slot) return;
    if (slot->last.image == image) slot->last = (VkPresentWriter){0};
    if (slot->full_seed.image == image) slot->full_seed = (VkPresentWriter){0};
}

static void present_writer_selected(uint64_t serial, VkPresentSourceInfo *selected) {
    const PresentWriterSlot *slot = present_writer_find(serial);
    if (!slot) return;
    if (slot->last.image == selected->image) selected->writer = slot->last;
    if (slot->full_seed.image == selected->image) selected->seed = slot->full_seed;
}

int vk_present_writer_fate(uint64_t batch) {
    return vk_gpu_output_batch_fate(batch);
}

