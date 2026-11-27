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

void focused_direct_native_issue(const VkDirectNativeSample *sample) {
    if (sample_count == 3) rt_fatal("direct-native probe unexpected issue count");
    samples[sample_count++] = *sample;
    if (sample_old && !replaced) {
        sample_backend->texture_release(sample_old);
        vk_texture_register(NATIVE_SLOT, sample_new, NULL);
        if (!focused_direct_native_reclaim(sample_old, sample->image))
            rt_fatal("direct-native probe did not retire old raw image while the recording still holds it");
        replaced = 1;
    }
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

static int focused_cpu_sample_probe(const GfxBackend *b, uint8_t *guest) {
    sample_backend = b;
    static uint8_t control[2][0x880], binary[2][0x80];
    const GfxShader *vs = gfx_shader_own(hdr_fullscreen_spv, sizeof hdr_fullscreen_spv / sizeof *hdr_fullscreen_spv,
        "{\"key\":\"direct-native-vs\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}");
    const GfxShader *fs = gfx_shader_own(direct_native_fragment, sizeof direct_native_fragment / sizeof *direct_native_fragment,
        "{\"key\":\"direct-native-fs\",\"stage\":\"ps\",\"cbufs\":[],\"sbufs\":[],\"images\":[],"
        "\"textures\":[{\"binding\":1,\"cbuf_slot\":2,\"handle\":8,\"type\":3}]}");
    CHECK(vs && fs, "owned direct-native probe modules");
    prog_t program = {.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 2};
    for (uint32_t stage = 0; stage < 2; stage++) {
        uint32_t words = sizeof binary[stage];
        memcpy(control[stage] + 0x704, &words, sizeof words);
        memcpy(control[stage] + 0x714, &stage, sizeof stage);
        program.sd[stage] = (NVNshaderData){.data = (uintptr_t)binary[stage], .control = control[stage]};
        vk_exec_probe_shader(control[stage], stage ? fs : vs);
    }
    uint8_t *memory = guest + 0x900000;
    pool_t pool = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = memory, .game_mem = memory, .size = 0x100000};
    CHECK(b->pool_init(&pool), "imported memory for all direct-native probe textures");
    tex_t old, replacement, render;
    init_tex(&render, &pool, 0x8000, NVN_FORMAT_RGBA8);
    init_tex(&old, &pool, 0x10000, NVN_FORMAT_RGBA8);
    render.d.width = render.d.height = old.d.width = old.d.height = NATIVE_SIDE;
    nvn_tex_layout(&render.d, &render.L);
    nvn_tex_layout(&old.d, &old.L);
    replacement = old;
    replacement.serial = nvn_new_serial();
    replacement.d.pkg_block_h = 2;
    nvn_tex_layout(&replacement.d, &replacement.L);
    memset(old.mem, 0x9b, replacement.L.size);
    b->guest_written((uintptr_t)old.mem, replacement.L.size);
    const samp_par nearest = {.minf = NVN_MIN_FILTER_NEAREST, .magf = NVN_MAG_FILTER_NEAREST,
        .ws = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wt = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wr = NVN_WRAP_MODE_CLAMP_TO_EDGE};
    vk_sampler_register(NATIVE_SAMPLER, &nearest);
    vk_texture_register(NATIVE_SLOT, &old, NULL);
    uint8_t *pixels[2] = {pool.mem + 0x30000, pool.mem + 0x31000};
    for (unsigned rev = 0; rev < 2; rev++) {
        for (unsigned i = 0; i < NATIVE_SIDE * NATIVE_SIDE; i++) {
            pixels[rev][4*i] = 23 + i + 100*rev;
            pixels[rev][4*i+1] = 97 + i % 13 + 11*rev;
            pixels[rev][4*i+2] = 191 - i - 35*rev;
            pixels[rev][4*i+3] = 255;
        }
        b->guest_written((uintptr_t)pixels[rev], NATIVE_SIDE * NATIVE_SIDE * 4);
    }
    uint8_t *result = pool.mem + 0x1000;
    memset(result, 0xac, 2 * NATIVE_RESULT);
    b->guest_written((uintptr_t)result, 2 * NATIVE_RESULT);
    _Alignas(8) uint8_t stream[8192];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    end = direct_seed(end, &old, pixels[0]);
    end = direct_draw(end, &program, &render, result);
    end = direct_seed(end, &replacement, pixels[1]);
    end = direct_draw(end, &program, &render, result + NATIVE_RESULT);
    put(end, OP_END, NULL, 0);
    sample_old = &old; sample_new = &replacement;
    if (direct_submit(stream, 2)) return 1;
    sample_old = NULL;
    CHECK(replaced && samples[0].serial == old.serial && samples[1].serial == replacement.serial &&
        samples[0].address == samples[1].address && samples[0].owner != samples[1].owner &&
        samples[0].image != samples[1].image && samples[0].view != samples[1].view && samples[0].part && samples[1].part &&
        samples[0].gpu_owned && samples[1].gpu_owned && samples[0].writer && samples[1].writer,
        "old and replacement native 2D owners retained independently at their original operations");
    if (direct_verify(result, pixels[0]) || direct_verify(result + NATIVE_RESULT, pixels[1])) return 1;
    printf("focused-astc-material: direct-native old=%llu new=%llu same_address=%#llx\n",
        (unsigned long long)samples[0].owner, (unsigned long long)samples[1].owner, (unsigned long long)samples[0].address);

    memset(result, 0xac, NATIVE_RESULT);
    b->guest_written((uintptr_t)result, NATIVE_RESULT);
    end = put(stream, OP_BEGIN, NULL, 0);
    end = direct_draw(end, &program, &render, result);
    put(end, OP_END, NULL, 0);
    cancel_sample = 1;
    if (direct_submit(stream, 1)) return 1;
    CHECK(canceled_sample && !cancel_sample, "actual recorded read canceled before handover");
    b->guest_read((uintptr_t)result, NATIVE_RESULT);
    for (unsigned i = 0; i < NATIVE_RESULT; i++) CHECK(result[i] == 0xac, "canceled native readback stayed untouched");
    if (direct_submit(stream, 1) || direct_verify(result, pixels[1])) return 1;
    CHECK(samples[0].serial == replacement.serial, "later draw continues using replacement native identity");
    b->texture_release(&replacement);
    b->texture_release(&render);
    b->pool_fini(&pool);
    printf("focused-astc-material: direct-native fixture passed pixels=%u\n", 3 * NATIVE_SIDE * NATIVE_SIDE);
    return 0;
}
