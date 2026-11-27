#include "vk_texture_lifetime.h"
#include "vk_native_custody.h"
#include "vk_native_image_plane.h"

enum { XI_OPAQUE_EARLIER = 1, XI_OPAQUE_LATER, XI_OPAQUE_UNJOINED, XI_PHYSICAL_CROSS_BATCH, XI_PHYSICAL_FINAL_CUT };
static const prog_t *xi_opaque_writer;
static unsigned xi_opaque_mode;

unsigned focused_ordered_opaque(const prog_t *program, uint32_t opcode) {
    return opcode == OP_DISPATCH && program == xi_opaque_writer ? xi_opaque_mode : 0;
}

static int xi_check_guard_compute(const uint8_t *report) {
    for (unsigned y = 0; y < C0_HEIGHT; ++y) {
        for (unsigned x = 0; x < C0_WIDTH; ++x) {
            uint32_t actual;
            memcpy(&actual, report + C0_GUARD + y * C0_PITCH + x * 4, sizeof actual);
            CHECK(actual == (x % 16 < 8 ? R11_RED : R11_BLUE), "actual opaque shader pixel x=%u y=%u value=%#x", x, y, actual);
        }
        for (unsigned i = C0_WIDTH * 4; i < C0_PITCH; ++i)
            CHECK(report[C0_GUARD + y * C0_PITCH + i] == 0xac, "actual opaque shader row guard y=%u offset=%u", y, i);
    }
    for (unsigned i = 0; i < C0_GUARD; ++i)
        CHECK(report[i] == 0xac && report[C0_REPORT_SIZE - 1 - i] == 0xac, "actual opaque shader end guard=%u", i);
    return 0;
}

static int xi_verify_spliced(const uint8_t *report, int depth, int replaced) {
    for (unsigned y = 0; y < XI_HEIGHT; ++y) {
        for (unsigned x = 0; x < XI_WIDTH; ++x) {
            const int outer = x >= XI_SC_X && x < XI_SC_X + XI_SC_W && y >= XI_SC_Y && y < XI_SC_Y + XI_SC_H;
            const int inner = x >= XI_SC_X + 2 && x < XI_SC_X + 7 && y >= XI_SC_Y + 1 && y < XI_SC_Y + 4;
            const uint32_t old = depth ? UINT32_C(0x3e800000) : UINT32_C(0xff0000ff);
            const uint32_t middle = depth ? UINT32_C(0x3f400000) : UINT32_C(0xff00ff00);
            const uint32_t new_value = depth ? UINT32_C(0x3f000000) : UINT32_C(0xffff0000);
            uint32_t actual;
            memcpy(&actual, report + XI_GUARD + y * XI_PITCH + x * 4, sizeof actual);
            const uint32_t expected = inner ? new_value : replaced ? UINT32_C(0xff00ffff) : outer ? middle : old;
            CHECK(actual == expected, "native LOAD descendant depth=%d replaced=%d (%u,%u) got=%#x want=%#x",
                  depth, replaced, x, y, actual, expected);
        }
        for (unsigned i = XI_WIDTH * 4; i < XI_PITCH; ++i)
            CHECK(report[XI_GUARD + y * XI_PITCH + i] == 0xac, "native LOAD row guard y=%u offset=%u", y, i);
    }
    for (unsigned i = 0; i < XI_GUARD; ++i)
        CHECK(report[i] == 0xac && report[XI_BYTES - 1 - i] == 0xac, "native LOAD end guard %u", i);
    return 0;
}

static int xi_final_cut_armed;
static uint64_t xi_final_cut_version;
static VkImage xi_final_cut_image;
static VkImageView xi_final_cut_view;

void focused_native_attachment_intervening(VkExec *ex, uint64_t selected) {
    if (!xi_final_cut_armed || !selected) return;
    xi_final_cut_armed = 0;
    const VkExecTarget *target = &ex->color[0];
    xi_final_cut_image = target->image;
    xi_final_cut_view = vk_exec_target_view(target->img, target->format, target->view_type,
        target->aspect, target->level, target->base_layer, target->layers, target->blocks);
    xi_final_cut_version = selected;
    const VkClearColorValue yellow = {.float32 = {1, 1, 0, 1}};
    const VkImageSubresourceRange subresource = {target->aspect, target->level, 1, target->base_layer, target->layers};
    vk_exec_barrier(ex);
    vkCmdClearColorImage(ex->cb, target->image, VK_IMAGE_LAYOUT_GENERAL, &yellow, 1, &subresource);
    vk_native_plane_attachment_discard(target->image);
    vk_exec_barrier(ex);
}

void focused_native_attachment_observed(VkExec *ex, VkImageView actual, uint64_t selected) {
    if (!xi_final_cut_version) return;
    const RcRegistryPosition at = vk_exec_resource_position();
    printf("focused-native-attachment-final-cut: scene=%llu ordinal=%llu old_version=%llu current_version=%llu image_same=%d view_same=%d\n",
           (unsigned long long)at.scene, (unsigned long long)at.ordinal, (unsigned long long)xi_final_cut_version,
           (unsigned long long)selected, ex->color[0].image == xi_final_cut_image, actual && actual == xi_final_cut_view);
    xi_final_cut_version = 0;
}

static int xi_physical_descendant(const GfxBackend *b, const p_set_rt *targets,
                                  uint8_t *rgb, uint8_t *ds, uint8_t *upload, uint64_t seed, unsigned mode) {
    const p_set_rt detached = {0};
    const p_scissor inner = {XI_SC_X + 2, XI_SC_Y + 1, 5, 3};
    const p_clear_color blue = {0, 15, {0, 0, 1, 1}};
    const p_clear_ds half = {.depth = 0.5f, .depth_mask = 1};
    const int64_t pitch = XI_PITCH;
    const uint32_t yellow = UINT32_C(0xff00ffff);
    for (unsigned i = 0; i < XI_WIDTH * XI_HEIGHT; ++i) memcpy(upload + i * 4, &yellow, 4);
    b->guest_written((uintptr_t)upload, XI_WIDTH * XI_HEIGHT * 4);
    const uint64_t original_seed = seed;
    for (unsigned step = 0; step < 2; ++step) {
        uint64_t submitted, completed;
        vk_upload_progress(&submitted, &completed);
        // Wait already verified the real timeline. Publish that same known completion to the native hold.
        vk_texture_uses_complete(seed, completed);
        memset(rgb, 0xac, XI_BYTES);
        memset(ds, 0xac, XI_BYTES);
        b->guest_written((uintptr_t)rgb, XI_BYTES);
        b->guest_written((uintptr_t)ds, XI_BYTES);
        _Alignas(8) uint8_t stream[4096];
        uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
        if (step) {
            const int64_t tight = XI_WIDTH * 4;
            end = put(end, OP_COPY_STRIDE, &tight, sizeof tight);
            const p_copy_b2t overwrite = {.src = (uintptr_t)upload, .tex = targets->color[0],
                .r = {0, 0, 0, XI_WIDTH, XI_HEIGHT, 1}};
            end = put(end, OP_COPY_B2T, &overwrite, sizeof overwrite);
        }
        end = put(end, OP_SET_RT, targets, sizeof *targets);
        end = put(end, OP_SCISSOR, &inner, sizeof inner);
        end = put(end, OP_CLEAR_COLOR, &blue, sizeof blue);
        if (!step) end = put(end, OP_CLEAR_DS, &half, sizeof half);
        end = put(end, OP_SET_RT, &detached, sizeof detached);
        end = put(end, OP_COPY_STRIDE, &pitch, sizeof pitch);
        end = xi_readback(end, targets->color[0], rgb);
        if (!step) end = xi_readback(end, targets->depth, ds);
        xi_final_cut_armed = !step && mode == XI_PHYSICAL_FINAL_CUT;
        const uint64_t scene = xi_submit(b, stream, end);
        CHECK(scene > seed, "native LOAD physically separate original queue scene");
        b->guest_read((uintptr_t)rgb, XI_BYTES);
        if (!step) b->guest_read((uintptr_t)ds, XI_BYTES);
        if (xi_verify_spliced(rgb, 0, step || mode == XI_PHYSICAL_FINAL_CUT) || (!step && xi_verify_spliced(ds, 1, 0))) return 1;
        printf("focused-native-attachment: phase=%s original_seed=%llu prior_scene=%llu scene=%llu pixels=%u guards=%u\n",
               step ? "transfer-compat" : "completed-load", (unsigned long long)original_seed,
               (unsigned long long)seed, (unsigned long long)scene, (2 - step) * XI_WIDTH * XI_HEIGHT,
               (2 - step) * (2 * XI_GUARD + XI_HEIGHT * (XI_PITCH - XI_WIDTH * 4)));
        seed = scene;
    }
    return 0;
}

static int focused_attachment_order_test(const GfxBackend *b, uint8_t *guest, unsigned mode) {
    FocusedC0Program reader = {0}, writer = {0};
    if (c0_programs(&reader, &writer)) return 1;
    pool_t physical = {.magic = NVN_POOL_MAGIC, .flags = 0x18c, .mem = guest + 0xa00000,
                       .game_mem = guest + 0xa00000, .size = 0x100000};
    pool_t window = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1,
                     .mem = (uint8_t *)(uintptr_t)RT_GPU_VA_BASE, .size = 0x100000};
    pool_t host = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x800000,
                   .game_mem = guest + 0x800000, .size = 0x100000};
    CHECK(b->pool_init(&physical) && b->pool_init(&window) && b->pool_init(&host) && c0_map(b, &window, &physical),
          "attachment order canonical MapVirtual");

    tex_t color, depth, carrier, requested;
    xi_init_texture(&color, &window, 0x10200, NVN_FORMAT_RGBA8);
    xi_init_texture(&depth, &window, 0x40200, NVN_FORMAT_DEPTH32F);
    c0_texture(&carrier, &window, 0x20200, NVN_FORMAT_R11G11B10F, 1);
    c0_texture(&requested, &window, 0x20200, NVN_FORMAT_RGB9E5F, 1);
    const VkTexImage *initial = vk_texture_get(&carrier);
    CHECK(initial && initial->image && initial->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32,
          "actual opaque shader attachment color carrier");
    const view_t words = {.set_format = 1, .format = NVN_FORMAT_R32UI, .set_levels = 1, .nlevels = 1};
    vk_texture_register(C0_IMAGE_WRITER, &requested, &words);

    const view_t effective_depth = {.set_target = 1, .target = NVN_TEXTURE_TARGET_2D_ARRAY,
        .set_levels = 1, .base_level = 0, .nlevels = 0, .set_layers = 1, .min_layer = 0, .nlayers = 0};
    const p_set_rt targets = {.n = 1, .color = {&color}, .depth = &depth, .has_dview = 1, .dview = effective_depth};
    const p_set_rt detached = {0};
    const p_scissor whole = {0, 0, XI_WIDTH, XI_HEIGHT}, patch = {XI_SC_X, XI_SC_Y, XI_SC_W, XI_SC_H};
    const p_clear_color red = {0, 15, {1, 0, 0, 1}}, green = {0, 15, {0, 1, 0, 1}};
    const p_clear_ds shallow = {.depth = 0.25f, .depth_mask = 1}, deep = {.depth = 0.75f, .depth_mask = 1};
    uint8_t *rgb = host.mem + 0x10000, *ds = host.mem + 0x20000, *gpu = host.mem + 0x30000;
    memset(rgb, 0xac, XI_BYTES);
    memset(ds, 0xac, XI_BYTES);
    memset(gpu, 0xac, C0_REPORT_SIZE);
    b->guest_written((uintptr_t)rgb, XI_BYTES);
    b->guest_written((uintptr_t)ds, XI_BYTES);
    b->guest_written((uintptr_t)gpu, C0_REPORT_SIZE);

    xi_opaque_writer = &writer.program;
    xi_opaque_mode = mode;
    _Alignas(8) uint8_t stream[4096];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    if (mode != XI_OPAQUE_LATER) end = c0_record_write(end, &writer.program, &c0_full);
    end = put(end, OP_SET_RT, &targets, sizeof targets);
    end = put(end, OP_SCISSOR, &whole, sizeof whole);
    end = put(end, OP_CLEAR_COLOR, &red, sizeof red);
    end = put(end, OP_CLEAR_DS, &shallow, sizeof shallow);
    if (mode == XI_OPAQUE_LATER) end = c0_record_write(end, &writer.program, &c0_full);
    end = put(end, OP_SCISSOR, &patch, sizeof patch);
    end = put(end, OP_CLEAR_COLOR, &green, sizeof green);
    end = put(end, OP_CLEAR_DS, &deep, sizeof deep);
    end = put(end, OP_SET_RT, &detached, sizeof detached);
    const int64_t pitch = XI_PITCH, gpu_pitch = C0_PITCH;
    end = put(end, OP_COPY_STRIDE, &pitch, sizeof pitch);
    end = xi_readback(end, &color, rgb);
    end = xi_readback(end, &depth, ds);
    end = put(end, OP_COPY_STRIDE, &gpu_pitch, sizeof gpu_pitch);
    const p_copy_b2t readback = {.src = (uintptr_t)(gpu + C0_GUARD), .tex = &carrier, .r = {0, 0, 0, C0_WIDTH, C0_HEIGHT, 1}};
    end = put(end, OP_COPY_T2B, &readback, sizeof readback);
    const uint64_t fence = xi_submit(b, stream, end);
    CHECK(fence, "attachment order case handed to actual queue");
    b->guest_read((uintptr_t)rgb, XI_BYTES);
    b->guest_read((uintptr_t)ds, XI_BYTES);
    b->guest_read((uintptr_t)gpu, C0_REPORT_SIZE);
    if (xi_check(rgb, 0, 1) || xi_check(ds, 1, 1) || xi_check_guard_compute(gpu)) return 1;
    xi_opaque_writer = NULL;
    if (mode >= XI_PHYSICAL_CROSS_BATCH && xi_physical_descendant(b, &targets, rgb, ds, host.mem + 0x40000, fence, mode)) return 1;
    printf("focused-attachment-order: mode=%u scene=%llu attachment_pixels=%u compute_pixels=%u guards=%u\n",
           mode, (unsigned long long)fence, 2 * XI_WIDTH * XI_HEIGHT, C0_WIDTH * C0_HEIGHT,
           2 * (2 * XI_GUARD + XI_HEIGHT * (XI_PITCH - XI_WIDTH * 4)) + 2 * C0_GUARD + C0_HEIGHT * (C0_PITCH - C0_WIDTH * 4));
    b->pool_fini(&window);
    b->pool_fini(&physical);
    b->pool_fini(&host);
    return 0;
}
