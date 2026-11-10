// Compile with the SDK and Vulkan includes used by tools/build_dlssg.py. Drive the real bridge through its
// callbacks so the restart interval can be checked for failures that valid game frames seldom produce.
#include "../runtime/dlssg/nx2_sl.cpp"
#include <cassert>

struct TestToken final : sl::FrameToken {
    operator uint32_t() const override { return 1; }
};

static TestToken token;
static Nx2SlCamera camera{};
static Nx2SlImage depth{}, motion{}, hudless{}, alpha{};
static bool checked_tags, checked_clear, reset_seen;
static int requested = 6, expected_generated = 5;
static bool reject_constants, reject_tags, active, ui_composed;

static void submit(bool with_ui = true) {
    nx2sl_frame(&token, VK_NULL_HANDLE, &depth, &motion, &hudless, with_ui ? &alpha : nullptr, &camera, 1920, 1080, requested);
}

static void expect_restart() {
    for (int i = 0; i < 11; ++i) {
        submit();
        assert(!active);
    }
    submit();
    assert(active && ui_composed);
}

int main() {
    g_available = 1;
    g_max_generated = 5;
    depth = {(VkImage)1, (VkImageView)11, VK_FORMAT_D32_SFLOAT, 800, 600, VK_IMAGE_LAYOUT_GENERAL,
             VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
    motion = {(VkImage)2, (VkImageView)12, VK_FORMAT_R16G16_SFLOAT, 800, 600, VK_IMAGE_LAYOUT_GENERAL,
              VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
    hudless = {(VkImage)3, (VkImageView)13, VK_FORMAT_B8G8R8A8_UNORM, 1920, 1080, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_USAGE_SAMPLED_BIT};
    alpha = {(VkImage)4, (VkImageView)14, VK_FORMAT_R8_UNORM, 1440, 1040, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_USAGE_SAMPLED_BIT};
    camera.output_rect = {{240,20}, {1440,1040}};
    camera.znear = 1;
    camera.zfar = 101;
    camera.mv_scale[0] = 1.0f / 800;
    camera.mv_scale[1] = 1.0f / 600;
    camera.jitter[0] = .25f; camera.jitter[1] = -.375f;
    p_token = [](sl::FrameToken *&, const uint32_t *) { return sl::Result::eErrorInvalidParameter; };
    p_constants = [](const sl::Constants &c, const sl::FrameToken &frame, const sl::ViewportHandle &) {
        assert(&frame == &token && c.depthInverted == sl::Boolean::eFalse && c.cameraMotionIncluded == sl::Boolean::eTrue);
        assert(c.cameraNear == camera.znear && c.cameraFar == camera.zfar);
        assert(c.mvecScale.x == camera.mv_scale[0] && c.mvecScale.y == camera.mv_scale[1]);
        assert(c.jitterOffset.x == camera.jitter[0] && c.jitterOffset.y == camera.jitter[1]);
        reset_seen = c.reset == sl::Boolean::eTrue;
        return reject_constants ? sl::Result::eErrorInvalidParameter : sl::Result::eOk;
    };
    p_tag = [](const sl::FrameToken &frame, const sl::ViewportHandle &, const sl::ResourceTag *tags, uint32_t n, sl::CommandBuffer *) {
        assert(&frame == &token && n == 5);
        if (!tags[0].resource) {
            for (unsigned i = 0; i < n; ++i) assert(!tags[i].resource);
            checked_clear = true;
        } else {
            const Nx2SlImage *inputs[] = {&depth, &motion, &hudless, &alpha};
            const sl::BufferType kinds[] = {sl::kBufferTypeDepth, sl::kBufferTypeMotionVectors, sl::kBufferTypeHUDLessColor, sl::kBufferTypeUIAlpha};
            for (unsigned i = 0; i < 4; ++i) {
                assert(tags[i].type == kinds[i]);
                if (i == 3 && !tags[i].resource) continue;
                const sl::Resource &r = *tags[i].resource;
                assert(r.native == (void *)inputs[i]->image && r.view == (void *)inputs[i]->view);
                assert(r.width == inputs[i]->width && r.height == inputs[i]->height && r.usage == inputs[i]->usage);
                assert(r.nativeFormat == inputs[i]->format && r.state == VK_IMAGE_LAYOUT_GENERAL);
                assert(tags[i].lifecycle == (i == 2 ? sl::ResourceLifecycle::eValidUntilPresent : sl::ResourceLifecycle::eOnlyValidNow));
                assert(tags[i].extent.width == (i < 2 ? 800u : 1440u) && tags[i].extent.height == (i < 2 ? 600u : 1040u));
                assert(tags[i].extent.left == (i == 2 ? 240u : 0u) && tags[i].extent.top == (i == 2 ? 20u : 0u));
            }
            assert(tags[4].type == sl::kBufferTypeBackbuffer && !tags[4].resource && tags[4].extent == tags[2].extent);
            checked_tags = true;
        }
        return reject_tags ? sl::Result::eErrorInvalidParameter : sl::Result::eOk;
    };
    p_dlssg_options = [](const sl::ViewportHandle &, const sl::DLSSGOptions &o) {
        active = o.mode == sl::DLSSGMode::eOn;
        ui_composed = o.enableUserInterfaceRecomposition == sl::Boolean::eTrue;
        if (active) assert(o.numFramesToGenerate == expected_generated);
        return sl::Result::eOk;
    };

    // HUD inputs arrive partway through a load. The first interpolated frame selects the HUD mode.
    for (int i = 0; i < 11; ++i) {
        submit(false);
        assert(!active);
    }
    submit();
    assert(active && ui_composed);
    assert(checked_tags && checked_clear && reset_seen);
    submit();
    assert(!reset_seen);
    for (int mult = 2; mult <= 6; ++mult) {
        requested = mult; expected_generated = mult - 1;
        submit(); assert(active && nx2sl_active_multiplier() == mult);
    }
    g_max_generated = 2; expected_generated = 2;
    submit(); assert(nx2sl_active_multiplier() == 3);
    g_max_generated = 5; expected_generated = 5;
    reject_constants = true;
    submit();
    assert(!active);
    reject_constants = false;
    expect_restart();
    reject_tags = true;
    submit();
    assert(!active);
    reject_tags = false;
    expect_restart();
    nx2sl_frame(nullptr, VK_NULL_HANDLE, &depth, &motion, &hudless, &alpha, &camera, 1920, 1080, requested);
    assert(!active);
    expect_restart();
    // Start a fresh swapchain on the HUD-less path used for Ocarina's tinted overlays.
    nx2sl_suspend(1);
    nx2sl_suspend(0);
    g_wait_for_present = false;
    for (int i = 0; i < 120; ++i) {
        int result = nx2sl_frame(&token, VK_NULL_HANDLE, &depth, &motion, &hudless, nullptr, &camera, 1920, 1080, requested);
        assert(result != NX2SL_REBUILD_SWAPCHAIN && active == (i >= 11));
    }
    assert(!ui_composed && nx2sl_active_multiplier() == requested);
    return 0;
}
