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

static int present_source_trace(void) {
    static int on = -1;
    if (on < 0) on = rt_knob("PRESENT_SOURCE_TRACE", "0") == 1;
    return on;
}

static void present_source_report(const char *phase, uint64_t frame, uint64_t generation,
                                  VkPresentSourceInfo info, uint64_t handed) {
    if (!info.id || !present_source_trace()) return;
    rt_log("resource-core present-source %s frame=%llu generation=%llu source=%llu owner=%llu serial=%llu "
           "image=%p format=%u width=%u height=%u recorded_through=%llu handed_through=%llu",
           phase, (unsigned long long)frame, (unsigned long long)generation, (unsigned long long)info.id,
           (unsigned long long)info.native_owner, (unsigned long long)info.texture_serial,
           (void *)info.image, (unsigned)info.format, info.width, info.height,
           (unsigned long long)info.recorded_through, (unsigned long long)handed);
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
