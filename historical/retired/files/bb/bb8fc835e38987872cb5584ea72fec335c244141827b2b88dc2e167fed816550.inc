#include "hdr_fullscreen_spv.h"
#include "focused_mip_probe_spv.h"
#include "texture_resource.h"
#include "vk_cpu_sample.h"
#include "vk_texture_lifetime.h"
#include "direct_sample_native.h"

void vk_exec_probe_shader(const uint8_t *, const GfxShader *);
int focused_direct_native_reclaim(const tex_t *, VkImage);

enum { NATIVE_SIDE = 8, NATIVE_SLOT = 23, NATIVE_SAMPLER = 4, NATIVE_PITCH = 48, NATIVE_RESULT = 480 };
static const GfxBackend *sample_backend;
static tex_t *sample_old, *sample_new;
static unsigned sample_count, replaced, cancel_sample, canceled_sample;
static VkDirectNativeSample samples[3];

static void origin_replace(const VkDirectNativeSample *);

void focused_direct_native_issue(const VkDirectNativeSample *sample) {
    if (sample_count == 3) rt_fatal("direct-native probe unexpected issue count");
    samples[sample_count++] = *sample;
    if (sample_old && !replaced) origin_replace(sample);
}

int focused_conversion_finish_recording(int recorded) {
    if (!cancel_sample || !recorded) return recorded;
    cancel_sample = 0;
    canceled_sample = recorded;
    return 0;
}

void focused_cpu_sample_before_issue(const VkCpuSampleRead *unused) { (void)unused; }

static uint8_t *direct_seed(uint8_t *out, const tex_t *image, const uint8_t *pixels) {
    const int64_t tight = 0;
    out = put(out, OP_COPY_STRIDE, &tight, sizeof tight);
    const p_copy_b2t copy = {.src = (uintptr_t)pixels, .tex = image,
                             .r = {0, 0, 0, NATIVE_SIDE, NATIVE_SIDE, 1}};
    return put(out, OP_COPY_B2T, &copy, sizeof copy);
}

static uint8_t *direct_draw(uint8_t *out, const prog_t *program, tex_t *render, uint8_t *result) {
    const p_set_rt attachments = {.n = 1, .color = {render}};
    out = put(out, OP_SET_RT, &attachments, sizeof attachments);
    const p_clear_color clear = {0, 0xf, {0, 1, 0, 1}};
    out = put(out, OP_CLEAR_COLOR, &clear, sizeof clear);
    p_viewports viewport = {.n = 1};
    viewport.v[0][2] = viewport.v[0][3] = NATIVE_SIDE;
    viewport.v[0][5] = 1;
    out = put(out, OP_VIEWPORTS, &viewport, sizeof viewport);
    const p_scissor scissor = {0, 0, NATIVE_SIDE, NATIVE_SIDE};
    out = put(out, OP_SCISSOR, &scissor, sizeof scissor);
    const p_bind_program bind = {program, 3};
    out = put(out, OP_BIND_PROGRAM, &bind, sizeof bind);
    const p_bind_handles handle = {.stage = NVN_STAGE_FS, .n = 1, .h = {NATIVE_SLOT | ((uint64_t)NATIVE_SAMPLER << 20)}};
    out = put(out, OP_BIND_TEX, &handle, sizeof handle);
    const p_draw draw = {NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3, 0, 0};
    out = put(out, OP_DRAW, &draw, sizeof draw);
    const int64_t pitch = NATIVE_PITCH;
    out = put(out, OP_COPY_STRIDE, &pitch, sizeof pitch);
    const p_copy_b2t copy = {.src = (uintptr_t)result, .tex = render,
                             .r = {0, 0, 0, NATIVE_SIDE, NATIVE_SIDE, 1}};
    return put(out, OP_COPY_T2B, &copy, sizeof copy);
}

static int direct_submit(uint8_t *stream, unsigned count) {
    sample_count = 0;
    uint64_t handle = (uintptr_t)stream;
    uint64_t fence = sample_backend->submit(&handle, 1);
    CHECK(fence && sample_backend->fence_wait(fence, UINT64_C(10000000000)), "direct-native fixture GPU completion");
    CHECK(sample_count == count, "direct-native issued count=%u expected=%u", sample_count, count);
    return 0;
}

static int direct_verify(uint8_t *result, const uint8_t *pixels) {
    sample_backend->guest_read((uintptr_t)result, NATIVE_RESULT);
    for (unsigned y = 0; y < NATIVE_SIDE; y++) {
        CHECK(!memcmp(result + y * NATIVE_PITCH, pixels + y * NATIVE_SIDE * 4, NATIVE_SIDE * 4),
            "direct-native numeric row %u", y);
        for (unsigned x = NATIVE_SIDE * 4; x < NATIVE_PITCH; x++)
            CHECK(result[y * NATIVE_PITCH + x] == 0xac, "direct-native row padding");
    }
    for (unsigned i = NATIVE_SIDE * NATIVE_PITCH; i < NATIVE_RESULT; i++)
        CHECK(result[i] == 0xac, "direct-native output guard");
    return 0;
}

static pool_t *origin_virtual, *origin_replacement_backing;
static view_t origin_view;

static int origin_remap(const GfxBackend *backend, pool_t *window, const pool_t *backing) {
    const nvn_mapping_t map = {(const NVNmemoryPool *)(const void *)backing, 0, 0, 0x100000, 0, 0};
    return backend->pool_map_virtual(window, 1, &map);
}

static void origin_replace(const VkDirectNativeSample *sample) {
    sample_backend->texture_release(sample_old);
    if (!focused_direct_native_reclaim(sample_old, sample->image))
        rt_fatal("direct origin: current part failed to keep its earlier image across actual retirement");
    if (origin_virtual && !origin_remap(sample_backend, origin_virtual, origin_replacement_backing))
        rt_fatal("direct origin: could not replace the original pool mapping");
    vk_texture_register(NATIVE_SLOT, sample_new, &origin_view);
    replaced = 1;
}

static int focused_cpu_sample_probe(const GfxBackend *b, uint8_t *guest) {
    sample_backend = b;
    int mapped = rt_knob("DIRECT_ORIGIN_MAPPED", "0");
    static uint8_t control[2][0x880], binary[2][0x80];
    const GfxShader *vs = gfx_shader_own(hdr_fullscreen_spv, sizeof hdr_fullscreen_spv / sizeof *hdr_fullscreen_spv,
        "{\"key\":\"direct-origin-vs\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}");
    const GfxShader *fs = gfx_shader_own(direct_native_fragment, sizeof direct_native_fragment / sizeof *direct_native_fragment,
        "{\"key\":\"direct-origin-fs\",\"stage\":\"ps\",\"cbufs\":[],\"sbufs\":[],\"images\":[],"
        "\"textures\":[{\"binding\":1,\"cbuf_slot\":2,\"handle\":8,\"type\":3}]}");
    CHECK(vs && fs, "exact typed 2D fetch modules");
    prog_t program = {.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 2};
    for (uint32_t stage = 0; stage < 2; stage++) {
        const uint32_t bytes = sizeof binary[stage];
        memcpy(control[stage] + 0x704, &bytes, sizeof bytes);
        memcpy(control[stage] + 0x714, &stage, sizeof stage);
        program.sd[stage] = (NVNshaderData){.data = (uintptr_t)binary[stage], .control = control[stage]};
        vk_exec_probe_shader(control[stage], stage ? fs : vs);
    }
    pool_t host = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest+0x900000,
        .game_mem = guest+0x900000, .size = 0x100000};
    pool_t physical_old = {.magic = NVN_POOL_MAGIC, .flags = 0x18c, .mem = guest+0xa00000,
        .game_mem = guest+0xa00000, .size = 0x100000};
    pool_t physical_new = {.magic = NVN_POOL_MAGIC, .flags = 0x18c, .mem = guest+0xb00000,
        .game_mem = guest+0xb00000, .size = 0x100000};
    pool_t window = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1, .mem = (uint8_t *)(uintptr_t)RT_GPU_VA_BASE, .size = 0x100000};
    CHECK(b->pool_init(&host), "real host pool for copy sources and result");
    if (mapped) {
        CHECK(b->pool_init(&physical_old) && b->pool_init(&physical_new) && b->pool_init(&window) &&
              origin_remap(b, &window, &physical_old), "real host/GPA mapping to the original physical bytes");
        origin_virtual = &window;
        origin_replacement_backing = &physical_new;
    }
    tex_t old, replacement, render;
    init_tex(&render, &host, 0x8000, NVN_FORMAT_RGBA8);
    init_tex(&old, mapped ? &window : &host, 0x10000, NVN_FORMAT_R11G11B10F);
    render.d.width = render.d.height = NATIVE_SIDE;
    old.serial = nvn_new_serial();
    old.d.width = mapped ? 256 : NATIVE_SIDE;
    old.d.height = mapped ? 64 : NATIVE_SIDE;
    old.d.flags = NVN_TEXTURE_FLAGS_IMAGE;
    nvn_tex_layout(&render.d, &render.L);
    nvn_tex_layout(&old.d, &old.L);
    replacement = old;
    replacement.serial = nvn_new_serial();
    if (!mapped) replacement.d.pkg_block_h = 2;
    nvn_tex_layout(&replacement.d, &replacement.L);
    if (!mapped) {
        memset(old.mem, 0x9b, replacement.L.size);
        b->guest_written((uintptr_t)old.mem, replacement.L.size);
    }
    origin_view.set_swizzle = 1;
    origin_view.swz[0] = NVN_TEXTURE_SWIZZLE_B;
    origin_view.swz[1] = NVN_TEXTURE_SWIZZLE_G;
    origin_view.swz[2] = NVN_TEXTURE_SWIZZLE_R;
    origin_view.swz[3] = NVN_TEXTURE_SWIZZLE_A;
    const samp_par nearest = {.minf = NVN_MIN_FILTER_NEAREST, .magf = NVN_MAG_FILTER_NEAREST,
        .ws = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wt = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wr = NVN_WRAP_MODE_CLAMP_TO_EDGE};
    vk_sampler_register(NATIVE_SAMPLER, &nearest);
    vk_texture_register(NATIVE_SLOT, &old, &origin_view);
    uint32_t *packed[2] = {(uint32_t *)(host.mem+0x30000), (uint32_t *)(host.mem+0x31000)};
    uint32_t expected[2][NATIVE_SIDE * NATIVE_SIDE];
    for (unsigned rev = 0; rev < 2; rev++) {
        for (unsigned i = 0; i < NATIVE_SIDE * NATIVE_SIDE; i++) {
            unsigned red = (i + rev) & 1, green = (i >> 1) & 1, blue = ((i >> 3) + rev) & 1;
            packed[rev][i] = red * 0x3c0u | (green * 0x3c0u << 11) | (blue * 0x1e0u << 22);
            expected[rev][i] = 0xff000000 | blue * 255 | (green * 255 << 8) | (red * 255 << 16);
        }
        b->guest_written((uintptr_t)packed[rev], sizeof expected[rev]);
    }
    uint8_t *result = host.mem+0x1000;
    memset(result, 0xac, 2 * NATIVE_RESULT);
    b->guest_written((uintptr_t)result, 2 * NATIVE_RESULT);
    _Alignas(8) uint8_t stream[8192];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    end = direct_seed(end, &old, (const uint8_t *)packed[0]);
    end = direct_draw(end, &program, &render, result);
    end = direct_seed(end, &replacement, (const uint8_t *)packed[1]);
    end = direct_draw(end, &program, &render, result+NATIVE_RESULT);
    put(end, OP_END, NULL, 0);
    sample_old = &old;
    sample_new = &replacement;
    if (direct_submit(stream, 2)) return 1;
    sample_old = NULL;
    CHECK(replaced && samples[0].authored_serial == old.serial && samples[1].authored_serial == replacement.serial &&
        samples[0].registration != samples[1].registration && samples[0].format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 &&
        samples[1].format == samples[0].format && samples[0].address == samples[1].address &&
        samples[0].direct_source == (mapped ? 1 : 2) && samples[1].direct_source == samples[0].direct_source &&
        samples[0].owner != samples[1].owner && samples[0].image != samples[1].image && samples[0].view != samples[1].view &&
        samples[0].writer && samples[1].writer && samples[0].part && samples[1].part &&
        (mapped ? (samples[0].mapping && samples[1].mapping && samples[0].mapping != samples[1].mapping) :
                  (!samples[0].mapping && !samples[1].mapping)), "exact producer and placement at both original bindings");
    if (direct_verify(result, (const uint8_t *)expected[0]) ||
        direct_verify(result+NATIVE_RESULT, (const uint8_t *)expected[1])) return 1;
    printf("focused-astc-material: direct-origin class=%s old=%llu new=%llu mapping_old=%llu mapping_new=%llu same_address=%#llx\n",
           mapped ? "mapped" : "opaque", (unsigned long long)samples[0].owner, (unsigned long long)samples[1].owner,
           (unsigned long long)samples[0].mapping, (unsigned long long)samples[1].mapping, (unsigned long long)samples[0].address);
    memset(result, 0xac, NATIVE_RESULT);
    b->guest_written((uintptr_t)result, NATIVE_RESULT);
    end = put(stream, OP_BEGIN, NULL, 0);
    end = direct_draw(end, &program, &render, result);
    put(end, OP_END, NULL, 0);
    cancel_sample = 1;
    if (direct_submit(stream, 1)) return 1;
    CHECK(canceled_sample && !cancel_sample, "actual read canceled while the Vulkan part was unhanded");
    b->guest_read((uintptr_t)result, NATIVE_RESULT);
    for (unsigned i = 0; i < NATIVE_RESULT; i++) CHECK(result[i] == 0xac, "unhanded copy guards stayed untouched");
    if (direct_submit(stream, 1) || direct_verify(result, (const uint8_t *)expected[1])) return 1;
    CHECK(samples[0].authored_serial == replacement.serial, "real later read still selects the replacement");
    b->texture_release(&replacement);
    b->texture_release(&render);
    if (mapped) {
        b->pool_fini(&window);
        b->pool_fini(&physical_new);
        b->pool_fini(&physical_old);
    }
    b->pool_fini(&host);
    printf("focused-astc-material: direct-origin fixture passed pixels=%u\n", 3 * NATIVE_SIDE * NATIVE_SIDE);
    return 0;
}
