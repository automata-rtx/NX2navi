// Included after DrawCtx. A resolved view is only a candidate until the actual command uses its descriptor.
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
                                 VkFormat format) {
    if (!view || !volume_observer_on()) return;
    DrawCtx *draw = ex->dc;
    VolumeSampleObserved chosen = {.image = image->image, .source = source->image, .view = view,
        .address = source->addr, .width = image->width, .height = image->height, .depth = image->depth,
        .layers = source->layers, .levels = image->levels, .format = format, .derived = image != source};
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

static void volume_observer_issued(VkExec *ex) {
    if (!volume_observer_on()) return;
    DrawCtx *draw = ex->dc;
    RcRegistryPosition position = vk_exec_resource_position();
    if (rc_registry_position_compare(position, draw->volume_position)) return;
    static volatile int32_t reports[2][3];
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    int late = frame >= 1000;
    if (draw->volume_pooled && plat_inc32(&reports[late][2]) <= 8)
        rt_log("resource-core volume-sample issued scene=%llu ordinal=%llu frame=%llu mode=pooled-shader",
            (unsigned long long)position.scene, (unsigned long long)position.ordinal, (unsigned long long)frame);
    for (unsigned i = 0; i < 2; i++) {
        const VolumeSampleObserved *r = &draw->volume_selected[i];
        if (!r->view || plat_inc32(&reports[late][i]) > 8) continue;
        rt_log("resource-core volume-sample issued scene=%llu ordinal=%llu frame=%llu mode=%s address=%#llx "
               "source=%p image=%p view=%p format=%u width=%u height=%u depth=%u layers=%u levels=%u",
               (unsigned long long)position.scene, (unsigned long long)position.ordinal, (unsigned long long)frame,
               i ? "flat-derived" : "native-3d", (unsigned long long)r->address, (void *)r->source, (void *)r->image,
               (void *)r->view, r->format, r->width, r->height, r->depth, r->layers, r->levels);
    }
}
