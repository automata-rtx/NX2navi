typedef struct {
    VkTexturePresentSource *source;
    uint64_t frame, generation, handed;
} PresentSourceUse;

typedef struct {
    VkPresentSourceInfo source;
    VkImage destination;
    uint64_t frame, generation, handed;
    uint32_t index, width, height;
} PresentSourceFlip;

static PresentSourceUse g_present_sources[FRAMES];
static PresentSourceFlip g_source_flip;
static uint64_t g_source_generation;


static void present_source_report(const char *phase, uint64_t frame, uint64_t generation,
                                  VkPresentSourceInfo info, uint64_t handed) {
    if (!info.id || !vk_texture_present_trace(frame)) return;
    rt_log("resource-core present-source %s frame=%llu generation=%llu source=%llu owner=%llu serial=%llu "
           "image=%p format=%u width=%u height=%u recorded_through=%llu handed_through=%llu "
           "writer_kind=%u writer_scene=%llu writer_ordinal=%llu writer_batch=%llu writer_fence=%llu "
           "writer_fate=%d writer_program=%llu write_rect=%d,%d,%u,%u write_sub=%u,%u,%u load=%u store=%u "
           "full_kind=%u full_scene=%llu full_ordinal=%llu full_batch=%llu full_fate=%d full_source=%p",
           phase, (unsigned long long)frame, (unsigned long long)generation, (unsigned long long)info.id,
           (unsigned long long)info.native_owner, (unsigned long long)info.texture_serial,
           (void *)info.image, (unsigned)info.format, info.width, info.height,
           (unsigned long long)info.recorded_through, (unsigned long long)handed,
           info.writer.kind, (unsigned long long)info.writer.scene, (unsigned long long)info.writer.ordinal,
           (unsigned long long)info.writer.batch, (unsigned long long)info.writer.fence,
           vk_present_writer_fate(info.writer.batch), (unsigned long long)info.writer.program,
           info.writer.rect.offset.x, info.writer.rect.offset.y,
           info.writer.rect.extent.width, info.writer.rect.extent.height,
           info.writer.level, info.writer.layer, info.writer.layers, info.writer.load, info.writer.store,
           info.seed.kind, (unsigned long long)info.seed.scene, (unsigned long long)info.seed.ordinal,
           (unsigned long long)info.seed.batch, vk_present_writer_fate(info.seed.batch), (void *)info.seed.source_image);
}

static void present_source_complete(PresentSourceUse *use) {
    if (!use->source) return;
    present_source_report("completed", use->frame, use->generation,
                          vk_texture_present_source_info(use->source), use->handed);
    vk_texture_present_release(use->source);
    *use = (PresentSourceUse){0};
}

void vk_present_sources_finish(void) {
    if (!g_started) return;
    PresentSourceUse completed[FRAMES] = {0};
    plat_rmutex_lock(&g_pl);
    int live = 0;
    for (unsigned i = 0; i < FRAMES; ++i) live |= g_present_sources[i].source != NULL;
    if (live) {
        vk_queue_lock();
        VkResult r = vk_device_wait_idle();
        vk_queue_unlock();
        if (r != VK_SUCCESS) rt_fatal("gfx: finishing retained presentation sources failed (%d)", (int)r);
        memcpy(completed, g_present_sources, sizeof completed);
        memset(g_present_sources, 0, sizeof g_present_sources);
    }
    plat_rmutex_unlock(&g_pl);
    for (unsigned i = 0; i < FRAMES; ++i) present_source_complete(&completed[i]);
}

static int present_source_known_unsent(VkResult r) {
    return r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY;
}
