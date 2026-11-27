// A resolved view is a candidate until its image and view appear together in the issued command.
static int volume_observer_on(void) {
    static int enabled = -1;
    int value = __atomic_load_n(&enabled, __ATOMIC_RELAXED);
    if (value < 0) {
        value = rt_knob("VOLUME_SAMPLE_OBS", "0") != 0;
        __atomic_store_n(&enabled, value, __ATOMIC_RELAXED);
    }
    return value;
}

static void volume_observer_note(VkExec *ex, const VkTexImage *source, const VkTexImage *image, VkImageView view,
                                 VkFormat format, const VkTextureVolumeOrigin *origin) {
    if (!view || !volume_observer_on()) return;
    DrawCtx *draw = ex->dc;
    VolumeSampleObserved chosen = {.image = image->image, .source = source->image, .view = view,
        .address = source->addr, .width = image->width, .height = image->height, .depth = image->depth,
        .layers = source->layers, .levels = image->levels, .format = format, .origin = *origin,
        .derived = image != source};
    for (unsigned i = 0; i < 8; i++) {
        if (draw->volume_candidates[i].view == view) {
            draw->volume_candidates[i] = chosen;
            return;
        }
    }
    draw->volume_candidates[draw->volume_cursor++ % 8] = chosen;
}

static void volume_observer_bound(VkExec *ex, const VkDescSlot *slots, uint32_t count, int pooled) {
    if (!volume_observer_on()) return;
    DrawCtx *draw = ex->dc;
    draw->volume_position = vk_exec_resource_position();
    draw->volume_pooled = pooled && draw->flat3d_pool_ready;
    draw->volume_selected[0] = draw->volume_selected[1] = (VolumeSampleObserved){0};
    for (unsigned i = 0; i < 8; i++) {
        const VolumeSampleObserved *row = &draw->volume_candidates[i];
        if (!row->view) continue;
        for (uint32_t j = 0; j < count; j++) {
            if (draw->bind_images[j] == row->image && slots[j].image.imageView == row->view) {
                draw->volume_selected[row->derived] = *row;
                break;
            }
        }
    }
}

static int volume_observer_first(uint64_t frame, const VolumeSampleObserved *record) {
    enum { WINDOWS = 16, CELLS = 16 };
    static uint64_t reported[WINDOWS][CELLS];
    unsigned window = frame / 300 < WINDOWS - 1 ? (unsigned)(frame / 300) : WINDOWS - 1;
    uint64_t key = record->address ^ ((uint64_t)record->format << 36) ^ ((uint64_t)record->origin.kind << 58);
    key |= UINT64_C(1) << 63;
    unsigned first = (unsigned)((key ^ (key >> 11) ^ (key >> 36) ^ (key >> 57)) % CELLS);
    for (unsigned i = 0; i < CELLS; i++) {
        uint64_t *cell = &reported[window][(first + i) % CELLS];
        uint64_t old = __atomic_load_n(cell, __ATOMIC_RELAXED);
        if (!old && __atomic_compare_exchange_n(cell, &old, key, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return 1;
        if (old == key) return 0;
    }
    return 0;
}

static void volume_observer_issued(VkExec *ex) {
    if (!volume_observer_on()) return;
    DrawCtx *draw = ex->dc;
    RcRegistryPosition position = vk_exec_resource_position();
    if (rc_registry_position_compare(position, draw->volume_position)) return;
    static uint64_t pooled_window;
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    uint64_t window = frame / 300 + 1;
    uint64_t previous = __atomic_load_n(&pooled_window, __ATOMIC_RELAXED);
    if (draw->volume_pooled && previous < window &&
        __atomic_compare_exchange_n(&pooled_window, &previous, window, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        rt_log("resource-core volume-sample issued scene=%llu ordinal=%llu frame=%llu mode=pooled-shader",
            (unsigned long long)position.scene, (unsigned long long)position.ordinal, (unsigned long long)frame);
    for (unsigned i = 0; i < 2; i++) {
        const VolumeSampleObserved *r = &draw->volume_selected[i];
        if (!r->view) continue;
        extern void focused_volume_used(VkImage, VkImageView, const VkTextureVolumeOrigin *, RcRegistryPosition);
        focused_volume_used(r->image, r->view, &r->origin, position);
        if (!volume_observer_first(frame, r)) continue;
        const VkTextureVolumeOrigin *p = &r->origin;
        static const char *const origins[] = {"compatibility", "captured-cpu", "native-image", "ordered-flat-copy"};
        rt_log("resource-core volume-sample issued scene=%llu ordinal=%llu frame=%llu mode=%s address=%#llx "
               "source=%p image=%p view=%p format=%u width=%u height=%u depth=%u layers=%u levels=%u "
               "origin=%s serial=%llu owner=%llu input=%llu bytes=%llu nvn_format=%u mirrored=%u gpu_owned=%u bound=%u "
               "source_layer=%u writer=%llu revision=%llu copy_scene=%llu copy_ordinal=%llu",
               (unsigned long long)position.scene, (unsigned long long)position.ordinal, (unsigned long long)frame,
               i ? "flat-derived" : "native-3d", (unsigned long long)r->address, (void *)r->source, (void *)r->image,
               (void *)r->view, r->format, r->width, r->height, r->depth, r->layers, r->levels, origins[p->kind],
               (unsigned long long)p->serial, (unsigned long long)p->owner, (unsigned long long)p->input,
               (unsigned long long)p->bytes, p->nvn_format, p->mirrored, p->gpu_owned, p->bound, p->layer,
               (unsigned long long)p->writer, (unsigned long long)p->revision,
               (unsigned long long)p->produced.scene, (unsigned long long)p->produced.ordinal);
    }
}
