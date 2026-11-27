#include "vk_present_source.h"

typedef struct {
    uint64_t frame, generation;
    VkPresentSourceInfo input;
    VkResult result;
} FocusedPresentReceipt;

static FocusedPresentReceipt present_receipts[4];
static unsigned job_count, queue_arrivals, allowed, fully_disposed, destroyed_first, graphics_attempts;
static VkImage retired_present_image;

static int wait_counter(unsigned *counter, unsigned value) {
    uint64_t until = kern_now_ns() + 5000000000ull;
    while (__atomic_load_n(counter, __ATOMIC_ACQUIRE) < value && kern_now_ns() < until)
        plat_sleep_ms(1);
    return __atomic_load_n(counter, __ATOMIC_ACQUIRE) >= value;
}

void focused_present_job(uint64_t frame, const VkTexturePresentSource *source) {
    unsigned index = ++job_count;
    if (index >= sizeof present_receipts / sizeof *present_receipts || !index)
        rt_fatal("unexpected focused presentation job");
    present_receipts[index].input = vk_texture_present_source_info(source);
    present_receipts[index].frame = frame;
    if (!present_receipts[index].input.id) rt_fatal("the normal present job has no retained input");
    __atomic_store_n(&queue_arrivals, index, __ATOMIC_RELEASE);
    if (!wait_counter(&allowed, index)) rt_fatal("focused presentation handoff wait timed out");
}

int focused_present_unsent(void) {
    return __atomic_load_n(&queue_arrivals, __ATOMIC_ACQUIRE) == 3;
}

void focused_present_graphics(void) {
    __atomic_add_fetch(&graphics_attempts, 1, __ATOMIC_RELAXED);
}

void focused_present_disposition(uint64_t frame, int shown) {
    unsigned index = __atomic_load_n(&queue_arrivals, __ATOMIC_ACQUIRE);
    if (present_receipts[index].frame != frame || shown != (index != 3))
        rt_fatal("unexpected focused actual display outcome");
    __atomic_store_n(&fully_disposed, index, __ATOMIC_RELEASE);
}

void focused_present_swapchain(uint64_t frame, uint64_t generation, VkPresentSourceInfo input, VkResult result) {
    unsigned index = __atomic_load_n(&queue_arrivals, __ATOMIC_ACQUIRE);
    if (present_receipts[index].frame != frame || present_receipts[index].input.id != input.id ||
        present_receipts[index].input.image != input.image)
        rt_fatal("actual swapchain call selected a different present source");
    present_receipts[index].generation = generation;
    present_receipts[index].result = result;
}

void focused_present_image_destroyed(VkImage image) {
    if (image == __atomic_load_n(&retired_present_image, __ATOMIC_ACQUIRE))
        __atomic_add_fetch(&destroyed_first, 1, __ATOMIC_RELEASE);
}

int focused_present_drop(const tex_t *t, VkImage wanted);

static VkImage focused_present_color(tex_t *t, const float rgba[4]) {
    const VkTexImage *image = vk_texture_get_write(t);
    if (!image || image->format != VK_FORMAT_R8G8B8A8_UNORM)
        rt_fatal("focused present expects an RGBA8 native image");
    vk_texture_gpu_written(t);
    VkClearColorValue color;
    memcpy(color.float32, rgba, sizeof color.float32);
    const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkCommandBuffer cb = vk_upload_begin();
    vkCmdClearColorImage(cb, image->image, VK_IMAGE_LAYOUT_GENERAL, &color, 1, &range);
    vk_upload_end();
    vk_upload_flush(1);
    return image->image;
}

static int focused_present_pixels(unsigned index, const float rgba[4], int w, int h) {
    const uint8_t *pixels;
    int iw, ih;
    VkFormat format;
    CHECK(vk_present_captured(&pixels, &iw, &ih, &format) && iw == w && ih == h,
          "real WSI readback size is %dx%d", w, h);
    CHECK(format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_R8G8B8A8_UNORM,
          "known SDR swapchain order in actual readback");
    int bgra = format == VK_FORMAT_B8G8R8A8_UNORM;
    const uint8_t wanted[4] = {to_byte(rgba[bgra ? 2 : 0]), to_byte(rgba[1]),
                               to_byte(rgba[bgra ? 0 : 2]), 255};
    const uint8_t black[4] = {0, 0, 0, 255};
    int rect[4];
    gfx_fit_rect(TEX_W, TEX_H, w, h, rect);
    unsigned guards = 0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const int visible = x >= rect[0] && y >= rect[1] && x < rect[0] + rect[2] && y < rect[1] + rect[3];
            guards += !visible;
            CHECK(!memcmp(pixels + 4 * (y * w + x), visible ? wanted : black, 4),
                  "WSI frame %u pixel %d,%d", index, x, y);
        }
    const FocusedPresentReceipt *receipt = &present_receipts[index];
    CHECK(receipt->generation && (receipt->result == VK_SUCCESS || receipt->result == VK_SUBOPTIMAL_KHR),
          "actual native display accepted retained picture %u", index);
    printf("focused-present: accepted frame=%llu generation=%llu image=%p owner=%llu serial=%llu pixels=%u letterbox=%u width=%d height=%d\n",
           (unsigned long long)receipt->frame, (unsigned long long)receipt->generation, (void *)receipt->input.image,
           (unsigned long long)receipt->input.native_owner, (unsigned long long)receipt->input.texture_serial,
           (unsigned)w * (unsigned)h, guards, w, h);
    return 0;
}

static int focused_present_probe(const GfxBackend *b, uint8_t *guest) {
    const float old_color[4] = {0.2f, 0.4f, 0.6f, 1.0f};
    const float new_color[4] = {0.8f, 0.2f, 0.4f, 1.0f};
    pool_t pool = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x100000,
                   .size = 0x100000, .game_mem = guest + 0x100000};
    CHECK(b->pool_init(&pool), "CPU-visible pool for independently allocated presentation image");
    tex_t texture = {.magic = NVN_TEX_MAGIC, .serial = nvn_new_serial(),
        .d = {.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8, .width = TEX_W,
              .height = TEX_H, .depth = 1, .levels = 1}, .pool = &pool, .mem = pool.mem};
    nvn_tex_layout(&texture.d, &texture.L);
    CHECK(texture.L.size <= pool.size, "presentation source extent");
    _Alignas(8) uint8_t stream[256];
    uint8_t *next = put(stream, OP_BEGIN, NULL, 0);
    p_clear_tex seed = {.tex = &texture, .r = {0, 0, 0, TEX_W, TEX_H, 1}, .mask = 15};
    memcpy(seed.c.f, old_color, sizeof seed.c.f);
    next = put(next, OP_CLEAR_TEX, &seed, sizeof seed);
    CHECK(xf_submit(b, stream, next) && vk_sync_handed_final_fence(), "actual original clear on handed graphics queue");
    const VkTexImage *old = vk_texture_get(&texture);
    CHECK(old && old->format == VK_FORMAT_R8G8B8A8_UNORM, "original clear produced actual ordinary presentation source");
    const VkImage first = old->image;
    cfg_setenv("NX2NAVI_UPSCALER", "bilinear");
    gfx_window_resize(900, 620);
    const int crop[4] = {0, 0, TEX_W, TEX_H};
    vk_present_capture(1);
    b->present(&texture, crop, 0);
    CHECK(wait_counter(&queue_arrivals, 1) && present_receipts[1].input.image == first &&
          present_receipts[1].input.recorded_through > 0,
          "ordinary queue captured prior native allocation");

    // Drive the same texture-retirement path normally used by slot reuse and pressure.
    __atomic_store_n(&retired_present_image, first, __ATOMIC_RELEASE);
    CHECK(focused_present_drop(&texture, first), "logical retirement of held native owner");
    vk_mem_collect();
    CHECK(!__atomic_load_n(&destroyed_first, __ATOMIC_ACQUIRE), "old image survived collection while owned by queued job");
    texture.serial = nvn_new_serial();
    const VkImage second = focused_present_color(&texture, new_color);
    CHECK(second != first, "replacement at same guest address has independently owned native placement");
    __atomic_store_n(&allowed, 1, __ATOMIC_RELEASE);
    CHECK(wait_counter(&fully_disposed, 1), "previous source reaches real WSI");
    if (focused_present_pixels(1, old_color, 900, 620)) return 1;

    // The prior composition still has its slot lease while the next job is held through real resize.
    vk_present_capture(0);
    vk_present_capture(1);
    b->present(&texture, crop, 0);
    CHECK(wait_counter(&queue_arrivals, 2) && present_receipts[2].input.image == second,
          "new ordinary source queued");
    gfx_window_resize(1000, 680);
    __atomic_store_n(&allowed, 2, __ATOMIC_RELEASE);
    CHECK(wait_counter(&fully_disposed, 2), "resized source reaches real WSI");
    if (focused_present_pixels(2, new_color, 1000, 680)) return 1;
    CHECK(present_receipts[1].generation < present_receipts[2].generation &&
          present_receipts[1].input.native_owner != present_receipts[2].input.native_owner &&
          present_receipts[1].input.texture_serial != present_receipts[2].input.texture_serial,
          "source and actual WSI generations remain distinct through resize");

    vk_present_capture(0);
    vk_present_capture(1);
    __atomic_store_n(&allowed, 3, __ATOMIC_RELEASE);
    b->present(&texture, crop, 0);
    CHECK(wait_counter(&fully_disposed, 3) && __atomic_load_n(&graphics_attempts, __ATOMIC_ACQUIRE) == 2,
          "deliberately unsent third job has no Vulkan graphics submission");
    const uint8_t *unused;
    int uw, uh;
    VkFormat uf;
    CHECK(!vk_present_captured(&unused, &uw, &uh, &uf), "known-unhanded job cannot publish WSI pixels");
    vk_present_sources_finish();
    vk_mem_collect();
    CHECK(wait_counter(&destroyed_first, 1) && destroyed_first == 1,
          "physical retirement occurs once after real graphics disposition");
    printf("focused-present: passed accepted=2 known_unsent=1 native_destruction=1\n");
    vk_present_capture(0);
    b->texture_release(&texture);
    b->pool_fini(&pool);
    return 0;
}
