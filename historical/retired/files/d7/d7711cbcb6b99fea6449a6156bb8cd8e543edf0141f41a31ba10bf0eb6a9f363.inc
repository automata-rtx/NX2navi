#define FOCUSED_RESIDENT 1
#include <math.h>
#include "hdr_fullscreen_spv.h"
#include "focused_mip_probe_spv.h"
#include "tex.h"
#include "texture_resource.h"
#include "vk_cpu_sample.h"
#include "focused_material_observation.h"

void vk_exec_probe_shader(const uint8_t *, const GfxShader *);
int focused_cpu_sample_evict(const tex_t *, VkImage);
#ifdef FOCUSED_RESIDENT
uint64_t focused_striped_drop_payload(const tex_t *, VkImage);
#endif

enum { SIDE = 1365, LAYERS = 90, MIPS = 11, BLOCK = 8, CHANGED_LAYER = 45, CHANGED_MIP = 5,
       SIDE_TEST = 17, GUARD = 64, PITCH = (SIDE_TEST + 8) * 4, SLOT = 17, SLICE = 18, SAMPLER = 3 };
static const GfxBackend *backend;
static tex_t *source;
static uint8_t *blocks;
static uint64_t verified_pixels;
static unsigned observed_count, mutating, canceled, arm_cancel, fail_after_stage;
static unsigned arm_replay, replay_mutated;
static VkCpuSampleRead original_replay;
static struct { VkCpuSampleRead read; FocusedMaterial content; } observed[2];

static unsigned plane_dim(unsigned mip) { return SIDE >> mip ? SIDE >> mip : 1; }
static unsigned checked_side(unsigned mip) { return plane_dim(mip) < SIDE_TEST ? plane_dim(mip) : SIDE_TEST; }

static void plane_color(unsigned layer, unsigned mip, unsigned srgb, unsigned revision, uint8_t color[4]) {
    int changed = layer == CHANGED_LAYER && mip == CHANGED_MIP;
    color[0] = 38 + (67 * layer + 29 * mip + (changed ? 79 * revision : 0)) % 180;
    color[1] = 40 + (79 * layer + 89 * mip + (changed ? 31 * revision : 0)) % 155;
    color[2] = 46 + (53 * layer + 47 * mip + (changed ? 57 * revision : 0)) % 165;
    color[3] = changed && srgb ? 64 + 48 * revision : changed && revision == 2 ? 96 : 255;
}

static int author_plane(unsigned layer, unsigned mip, unsigned srgb, unsigned revision) {
    uint8_t color[4], block[16];
    plane_color(layer, mip, srgb, revision, color);
    const uint64_t mode = UINT64_C(0xfffffffffffffdfc);
    memcpy(block, &mode, sizeof mode);
    for (unsigned c = 0; c < 4; c++) {
        const uint16_t encoded = color[c] * UINT16_C(257);
        memcpy(block + 8 + 2 * c, &encoded, sizeof encoded);
    }
    unsigned count = (plane_dim(mip) + BLOCK - 1) / BLOCK;
    for (unsigned i = 0; i < count * count; i++) memcpy(blocks + 16 * i, block, sizeof block);
    return nvn_swizzle(&source->d, mip, layer, blocks, count * 16, source->mem);
}

int focused_conversion_finish_recording(int recorded) {
    if (!arm_cancel || !recorded) return recorded;
    arm_cancel = 0;
    canceled = recorded;
    return 0;
}

void focused_conversion_array_stage(void) {
    if (!fail_after_stage) return;
    fail_after_stage = 0;
    vk_astc_scratch_fail(1);
}

static void write_changed_plane(unsigned revision) {
    unsigned srgb = source->d.format == NVN_FORMAT_RGBA_ASTC_8x8_SRGB;
    if (author_plane(CHANGED_LAYER, CHANGED_MIP, srgb, revision)) rt_fatal("striped fixture mutation");
    unsigned tile_h, tile_d;
    uint64_t start = (uint64_t)CHANGED_LAYER * source->L.layer_size;
    uint64_t lo = nvn_tex_level_geometry(&source->d, &source->L, CHANGED_MIP, &tile_h, &tile_d);
    uint64_t hi = nvn_tex_level_geometry(&source->d, &source->L, CHANGED_MIP + 1, &tile_h, &tile_d);
    backend->guest_written((uintptr_t)source->mem + start + lo, hi - lo);
}

int focused_striped_defer_after_capture(const VkCpuSampleRead *read) {
    if (!arm_replay || read->slot != SLOT) return 0;
    if (original_replay.version.id || !read->segmented || read->replayed || !read->view || !read->version.id)
        rt_fatal("striped replay did not capture the original view");
    original_replay = *read;
    return 1;
}

void focused_striped_mutate_before_replay(unsigned op) {
    if (op != OP_DRAW || !arm_replay || !original_replay.version.id) return;
    write_changed_plane(arm_replay);
    arm_replay = 0;
    replay_mutated = 1;
}

void focused_cpu_sample_before_issue(const VkCpuSampleRead *read) {
    if (read->slot != SLOT && read->slot != SLICE) return;
    if (observed_count == 2) rt_fatal("unexpected third striped fixture binding");
    observed[observed_count].read = *read;
    observed[observed_count++].content = focused_material_info(source, read->image);
    if (mutating) {
        write_changed_plane(mutating);
        mutating = 0;
    }
}

static uint8_t *append_draw(uint8_t *stream, const prog_t *program, tex_t *target, unsigned mip, int slot,
                             uint8_t *result) {
    unsigned side = checked_side(mip);
    const p_set_rt attachments = {.n = 1, .color = {target}};
    stream = put(stream, OP_SET_RT, &attachments, sizeof attachments);
    const p_scissor whole = {0, 0, SIDE_TEST + 2, SIDE_TEST + 2};
    stream = put(stream, OP_SCISSOR, &whole, sizeof whole);
    const p_clear_color clear = {0, 0xf, {0, 1, 0, 1}};
    stream = put(stream, OP_CLEAR_COLOR, &clear, sizeof clear);
    p_viewports viewport = {.n = 1};
    viewport.v[0][2] = (float)side;
    viewport.v[0][3] = (float)side;
    viewport.v[0][5] = 1.0f;
    stream = put(stream, OP_VIEWPORTS, &viewport, sizeof viewport);
    const p_scissor scissor = {0, 0, side, side};
    stream = put(stream, OP_SCISSOR, &scissor, sizeof scissor);
    const p_bind_program bind = {program, 3};
    stream = put(stream, OP_BIND_PROGRAM, &bind, sizeof bind);
    const uint64_t sampler = (uint64_t)SAMPLER << 20;
    const p_bind_handles sample = {.stage = NVN_STAGE_FS, .n = 1, .h = {(uint64_t)slot | sampler}};
    stream = put(stream, OP_BIND_TEX, &sample, sizeof sample);
    const p_draw draw = {NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3, 0, 0};
    stream = put(stream, OP_DRAW, &draw, sizeof draw);
    const int64_t row_stride = PITCH;
    stream = put(stream, OP_COPY_STRIDE, &row_stride, sizeof row_stride);
    const p_copy_b2t readback = {.src = (uintptr_t)(result + GUARD), .tex = target,
                                .r = {0, 0, 0, side + 2, side + 2, 1}};
    return put(stream, OP_COPY_T2B, &readback, sizeof readback);
}

static size_t result_size(unsigned mip) { return 2 * GUARD + PITCH * (checked_side(mip) + 2); }

static int verify_pixels(const uint8_t *result, unsigned layer, unsigned mip, unsigned srgb, unsigned revision) {
    unsigned side = checked_side(mip);
    uint8_t expected[4];
    plane_color(layer, mip, srgb, revision, expected);
    if (srgb)
        for (unsigned c = 0; c < 3; c++) {
            double s = expected[c] / 255.0;
            expected[c] = (uint8_t)((s <= 0.04045 ? s / 12.92 : pow((s + 0.055) / 1.055, 2.4)) * 255.0 + 0.5);
        }
    static const uint8_t clear[] = {0, 255, 0, 255};
    static const int errors[] = {10, 6, 10, 1};
    for (unsigned y = 0; y < side + 2; y++) {
        for (unsigned x = 0; x < side + 2; x++) {
            const uint8_t *actual = result + GUARD + y * PITCH + x * 4;
            if (x >= side || y >= side) {
                CHECK(!memcmp(actual, clear, 4), "outside sampled viewport remains clear at %u,%u", x, y);
                continue;
            }
            for (unsigned c = 0; c < 4; c++)
                CHECK(abs((int)actual[c] - expected[c]) <= errors[c],
                      "layer %u mip %u revision %u texel %u,%u channel %u actual=%u expected=%u",
                      layer, mip, revision, x, y, c, actual[c], expected[c]);
            verified_pixels++;
        }
        for (unsigned i = (side + 2) * 4; i < PITCH; i++)
            CHECK(result[GUARD + y * PITCH + i] == 0xac, "readback row padding %u,%u", y, i);
    }
    for (unsigned i = 0; i < GUARD; i++)
        CHECK(result[i] == 0xac && result[result_size(mip) - 1 - i] == 0xac, "readback guard %u", i);
    return 0;
}

static uint32_t image_format(unsigned srgb, unsigned revision) {
    if (srgb) return VK_FORMAT_BC3_SRGB_BLOCK;
    return revision == 2 ? VK_FORMAT_BC3_UNORM_BLOCK : VK_FORMAT_BC1_RGB_UNORM_BLOCK;
}

static int verify_receipt(unsigned i, uint64_t fence, unsigned layer, unsigned mip, unsigned srgb, unsigned revision,
                          unsigned path, int slot) {
    const VkCpuSampleRead *r = &observed[i].read;
    const FocusedMaterial *m = &observed[i].content;
    uint32_t format = image_format(srgb, revision);
    CHECK(r->segmented && r->position.scene == fence && r->version.id && r->version.input.payload &&
          r->image && r->view && r->instance && r->upload && r->format == format && r->slot == slot &&
          r->width == SIDE && r->height == SIDE && r->layers == LAYERS && r->levels == MIPS &&
          r->view_layers == (slot == SLICE ? 1 : LAYERS) && r->view_levels == (slot == SLICE ? 1 : MIPS) &&
          r->view_layer == (slot == SLICE ? layer : 0) && r->view_base == (slot == SLICE ? mip : 0) &&
          r->material_path == path && m->provider && m->provider_format == format &&
          r->astc_width == BLOCK && r->astc_height == BLOCK && r->astc_srgb == srgb &&
          m->recipe_format == (unsigned)source->d.format && r->conversion == m->target_encoding,
          "striped receipt format=%u expected=%u path=%u expected=%u view=%u/%u/%u/%u count=%u",
          r->format, format, r->material_path, path, r->view_base, r->view_levels, r->view_layer, r->view_layers, observed_count);
    printf("striped-array: selected layer=%u mip=%u revision=%u path=%u nvn=%u format=%u scene=%llu ordinal=%llu "
           "version=%llu payload=%llu instance=%llu upload=%llu view=%p\n", layer, mip, revision, path,
           r->nvn_format, format, (unsigned long long)fence, (unsigned long long)r->position.ordinal,
           (unsigned long long)r->version.id, (unsigned long long)r->version.input.payload,
           (unsigned long long)r->instance, (unsigned long long)r->upload, (void *)r->view);
    return 0;
}

static int draw_plane(const prog_t *program, tex_t *target, uint8_t *result, unsigned layer, unsigned mip,
                       unsigned srgb, unsigned revision, unsigned path, int slot, int cancel) {
    size_t size = result_size(mip);
    memset(result, 0xac, size);
    backend->guest_written((uintptr_t)result, size);
    observed_count = 0;
    _Alignas(8) uint8_t stream[4096];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    end = append_draw(end, program, target, mip, slot, result);
    put(end, OP_END, NULL, 0);
    arm_cancel = cancel;
    uint64_t handle = (uintptr_t)stream;
    uint64_t fence = backend->submit(&handle, 1);
    CHECK(fence && backend->fence_wait(fence, UINT64_C(90000000000)), "numbered array draw returned");
    CHECK(observed_count == 1, "single direct read expected, found %u", observed_count);
    if (verify_receipt(0, fence, layer, mip, srgb, revision, path, slot)) return 1;
    backend->guest_read((uintptr_t)result, size);
    if (!cancel) return verify_pixels(result, layer, mip, srgb, revision);
    CHECK(canceled && !arm_cancel, "old striped view recorded before unhanded cancellation");
    for (size_t i = 0; i < size; i++) CHECK(result[i] == 0xac, "canceled readback changed byte %zu", i);
    printf("striped-array: cancellation commands=%u bytes_untouched=%zu\n", canceled, size);
    return 0;
}

static int queued_versions(const prog_t *program, tex_t *target, uint8_t *results, unsigned srgb, unsigned revision) {
    const size_t size = result_size(CHANGED_MIP);
    memset(results, 0xac, 2 * size);
    backend->guest_written((uintptr_t)results, 2 * size);
    observed_count = 0;
    mutating = revision;
    _Alignas(8) uint8_t stream[8192];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    end = append_draw(end, program, target, CHANGED_MIP, SLOT, results);
    end = append_draw(end, program, target, CHANGED_MIP, SLOT, results + size);
    put(end, OP_END, NULL, 0);
    uint64_t handle = (uintptr_t)stream;
    const uint64_t fence = backend->submit(&handle, 1);
    CHECK(fence && backend->fence_wait(fence, UINT64_C(90000000000)), "two versions complete their shared scene");
    CHECK(observed_count == 2 && !mutating, "both direct array reads issued around the authored change");
    if (verify_receipt(0, fence, CHANGED_LAYER, CHANGED_MIP, srgb, revision - 1, 0, SLOT) ||
        verify_receipt(1, fence, CHANGED_LAYER, CHANGED_MIP, srgb, revision, 1, SLOT)) return 1;
    const VkCpuSampleRead *prior = &observed[0].read, *next = &observed[1].read;
    CHECK(prior->position.ordinal < next->position.ordinal && prior->image != next->image && prior->view != next->view &&
          prior->instance != next->instance && !rc_input_equal(&prior->version.input, &next->version.input),
          "queued older scene owns its exact original image and view while a later draw records its replacement");
    backend->guest_read((uintptr_t)results, 2 * size);
    if (verify_pixels(results, CHANGED_LAYER, CHANGED_MIP, srgb, revision - 1) ||
        verify_pixels(results + size, CHANGED_LAYER, CHANGED_MIP, srgb, revision)) return 1;
    printf("striped-array: queued versions scene=%llu old_instance=%llu new_instance=%llu\n",
           (unsigned long long)fence, (unsigned long long)prior->instance, (unsigned long long)next->instance);
    return 0;
}

static int focused_cpu_sample_probe(const GfxBackend *b, uint8_t *guest) {
    backend = b;
    static uint8_t controls[10][2][0x880], code[10][2][0x80];
    static char reflections[10][192];
    const GfxShader *vs = gfx_shader_own(hdr_fullscreen_spv, sizeof hdr_fullscreen_spv / sizeof *hdr_fullscreen_spv,
        "{\"key\":\"striped-array-vs\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}");
    CHECK(vs, "owned fullscreen module");
    prog_t programs[10];
    for (unsigned i = 0; i < 10; i++) {
        snprintf(reflections[i], sizeof reflections[i],
            "{\"key\":\"striped-array-fs-%u\",\"stage\":\"ps\",\"cbufs\":[],\"images\":[],"
            "\"textures\":[{\"binding\":1,\"cbuf_slot\":2,\"handle\":8,\"type\":%u}]}", i, i < 9 ? 259 : 3);
        const GfxShader *fs = gfx_shader_own(focused_array_modules[i], focused_array_words[i], reflections[i]);
        CHECK(fs, "owned explicit layer/mip fragment module %u", i);
        programs[i] = (prog_t){.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 2};
        for (uint32_t stage = 0; stage < 2; stage++) {
            unsigned entry = stage ? i : 0;
            uint8_t *ctl = controls[entry][stage];
            uint32_t size = sizeof code[entry][stage];
            memcpy(ctl + 0x704, &size, sizeof size);
            memcpy(ctl + 0x714, &stage, sizeof stage);
            programs[i].sd[stage] = (NVNshaderData){.data = (uintptr_t)code[entry][stage], .control = ctl};
            if (stage || !i) vk_exec_probe_shader(ctl, stage ? fs : vs);
        }
    }
    uint8_t *base = guest + 0xc00000;
    pool_t pool = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = base, .game_mem = base, .size = 0x8000000};
    CHECK(b->pool_init(&pool), "actual CPU-imported pool");
#ifdef FOCUSED_RESIDUAL
    CHECK(vk_ctx() && vk_pool_set_layout(), "real descriptor layout initialized with the budgeted marks storage");
#endif
    tex_t target;
    init_tex(&target, &pool, 0x8000, NVN_FORMAT_RGBA8);
    target.serial = nvn_new_serial();
    target.d.width = target.d.height = SIDE_TEST + 2;
    nvn_tex_layout(&target.d, &target.L);
    const samp_par nearest = {.minf = NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST, .magf = NVN_MAG_FILTER_NEAREST,
        .ws = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wt = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wr = NVN_WRAP_MODE_CLAMP_TO_EDGE, .lod_max = 10};
    vk_sampler_register(SAMPLER, &nearest);
    const unsigned block_row = (SIDE + BLOCK - 1) / BLOCK;
    blocks = malloc((size_t)block_row * block_row * 16);
    CHECK(blocks, "single block plane workspace");
    const unsigned layers[] = {0, CHANGED_LAYER, LAYERS - 1}, mips[] = {0, CHANGED_MIP, MIPS - 1};
    int bad = 0;
    for (unsigned srgb = 0; !bad && srgb < 2; srgb++) {
        tex_t array;
        init_tex(&array, &pool, 0x10000 + 0x4000000 * srgb,
                 srgb ? NVN_FORMAT_RGBA_ASTC_8x8_SRGB : NVN_FORMAT_RGBA_ASTC_8x8);
        array.serial = nvn_new_serial();
        array.d.target = NVN_TEXTURE_TARGET_2D_ARRAY;
        array.d.width = array.d.height = SIDE;
        array.d.depth = LAYERS;
        array.d.levels = MIPS;
        array.d.pkg_block_h = 1;
        nvn_tex_layout(&array.d, &array.L);
        CHECK(array.L.layers == LAYERS && array.L.size == 59212800 &&
              array.L.layer_size == array.L.size / LAYERS, "real tiled geometry with 990 planes");
        source = &array;
        memset(array.mem - GUARD, 0x5b, GUARD);
        memset(array.mem, 0xd9, (size_t)array.L.size);
        memset(array.mem + array.L.size, 0xb5, GUARD);
        for (unsigned layer = 0; layer < LAYERS; layer++)
            for (unsigned mip = 0; mip < MIPS; mip++)
                CHECK(!author_plane(layer, mip, srgb, 0), "pack tiled layer %u mip %u", layer, mip);
        b->guest_written((uintptr_t)array.mem - GUARD, array.L.size + 2 * GUARD);
        VkMemSpan span;
        CHECK(vk_mem_lookup((uintptr_t)array.mem, array.L.size, &span) &&
              vk_mem_cpu_visible_span(&span, (uintptr_t)array.mem, array.L.size), "whole actual raw CPU import");
        vk_texture_register(SLOT, &array, NULL);
        view_t slice = {.set_levels = 1, .base_level = CHANGED_MIP, .nlevels = 1, .set_layers = 1,
            .min_layer = CHANGED_LAYER, .nlayers = 1, .set_target = 1, .target = NVN_TEXTURE_TARGET_2D};
        vk_texture_register(SLICE, &array, &slice);
        uint8_t *results = pool.mem + 0x2000;
        for (unsigned i = 0; !bad && i < 9; i++)
            bad = draw_plane(&programs[i], &target, results, layers[i / 3], mips[i % 3], srgb, 0, i ? 0 : 1, SLOT, 0);
        if (!bad && srgb == 0) bad = draw_plane(&programs[8], &target, results, LAYERS - 1, MIPS - 1, 0, 0, 0, SLOT, 1);
        if (!bad) bad = queued_versions(&programs[4], &target, results, srgb, 1);
        if (!bad) bad = draw_plane(&programs[9], &target, results, CHANGED_LAYER, CHANGED_MIP, srgb, 1, 0, SLICE, 0);
        if (!bad) {
            VkCpuSampleRead captured = observed[0].read;
            const op_hdr empty[2] = {{OP_BEGIN, sizeof(op_hdr)}, {OP_END, sizeof(op_hdr)}};
            uint64_t handle = (uintptr_t)empty;
            uint64_t fence = b->submit(&handle, 1);
            CHECK(b->fence_wait(fence, UINT64_C(5000000000)) && focused_cpu_sample_evict(&array, captured.image),
                  "old upload residency can be reclaimed");
            fail_after_stage = 1;
            bad = draw_plane(&programs[9], &target, results, CHANGED_LAYER, CHANGED_MIP, srgb, 1, 2, SLICE, 0);
            CHECK(!fail_after_stage && (bad || (observed[0].read.instance != captured.instance &&
                rc_input_equal(&observed[0].read.version.input, &captured.version.input))),
                "restore keeps exact immutable source identity after recording retry");
            if (!bad) {
                const VkCpuSampleRead restored = observed[0].read;
                bad = draw_plane(&programs[9], &target, results, CHANGED_LAYER, CHANGED_MIP, srgb, 1, 2, SLICE, 0);
                CHECK(bad || (observed[0].read.instance == restored.instance && observed[0].read.upload == restored.upload &&
                      rc_input_equal(&observed[0].read.version.input, &restored.version.input)),
                      "live association reacquires the existing restored image without a new upload");
            }
        }
        if (!bad && !srgb) bad = queued_versions(&programs[4], &target, results, 0, 2);
        if (!bad && srgb) {
            arm_replay = 2;
            bad = draw_plane(&programs[4], &target, results, CHANGED_LAYER, CHANGED_MIP, srgb, 1, 0, SLOT, 0);
            VkCpuSampleRead old = observed[0].read;
            CHECK(bad || (replay_mutated && !arm_replay && old.replayed && old.image == original_replay.image &&
                  old.view == original_replay.view && old.version.id == original_replay.version.id &&
                  rc_input_equal(&old.version.input, &original_replay.version.input)),
                  "same-operation replay retained the original view and source through later mutation");
            if (!bad) {
                bad = draw_plane(&programs[4], &target, results, CHANGED_LAYER, CHANGED_MIP, srgb, 2, 1, SLOT, 0);
                CHECK(bad || (!observed[0].read.replayed && observed[0].read.view != old.view &&
                      !rc_input_equal(&observed[0].read.version.input, &old.version.input)),
                      "later draw captured the changed source under its own view");
            }
            if (!bad) printf("striped-array: replay original=%llu successor=%llu\n",
                (unsigned long long)old.version.input.payload,
                (unsigned long long)observed[0].read.version.input.payload);
#ifdef FOCUSED_RESIDENT
            if (!bad) {
                const VkCpuSampleRead resident = observed[0].read;
                const uint64_t reclaimed = focused_striped_drop_payload(&array, resident.image);
                CHECK(reclaimed >= array.L.size, "host pressure released payload while keeping recording residency");
                bad = draw_plane(&programs[4], &target, results, CHANGED_LAYER, CHANGED_MIP, srgb, 2, 0, SLOT, 0);
                const VkCpuSampleRead after = observed[0].read;
                CHECK(bad || (after.image == resident.image && after.instance == resident.instance &&
                      after.view == resident.view && after.upload == resident.upload &&
                      rc_input_equal(&after.version.input, &resident.version.input)),
                      "exact image and input remained bound after raw restoration memory was reclaimed");
                if (!bad) printf("striped-array: host payload reclaimed=%llu resident_payload=%llu instance=%llu\n",
                    (unsigned long long)reclaimed, (unsigned long long)after.version.input.payload,
                    (unsigned long long)after.instance);
            }
#endif
        }
        for (unsigned i = 0; i < GUARD; ++i)
            CHECK(array.mem[(int)i - GUARD] == 0x5b && array.mem[array.L.size + i] == 0xb5, "guest source guard %u", i);
        b->texture_release(&array);
    }
    free(blocks);
    b->texture_release(&target);
    b->pool_fini(&pool);
    printf("striped-array: %s pixels=%llu layers=%u mips=%u\n",
           bad ? "failed" : "passed", (unsigned long long)verified_pixels, LAYERS, MIPS);
    if (!bad) printf("focused-astc-material: striped fixture passed pixels=%llu\n", (unsigned long long)verified_pixels);
    return bad;
}
