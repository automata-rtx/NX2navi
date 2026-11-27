#include "hdr_fullscreen_spv.h"
#include "focused_mip_probe_spv.h"
#include "tex.h"
#include "texture_resource.h"
#include "vk_cpu_sample.h"

void vk_exec_probe_shader(const uint8_t *control, const GfxShader *shader);
int focused_cpu_sample_evict(const tex_t *texture, VkImage image);

enum { WIDTH = 37, HEIGHT = 19, GUARD = 64, STORAGE = 8192, SOURCE_SLOT = 17, RESTRICTED_SLOT = 18, SAMPLER_SLOT = 3 };
enum { REUSE = 0, UPLOAD = 1, RESTORE = 2 };
static VkCpuSampleRead focused_receipt;
static unsigned focused_receipts;
static const tex_t *focused_replacement;

// Invoked after descriptors retain the exact native read and before the real issue check.
void focused_cpu_sample_before_issue(const VkCpuSampleRead *read) {
    if (read->slot != SOURCE_SLOT && read->slot != RESTRICTED_SLOT) return;
    focused_receipt = *read;
    ++focused_receipts;
    if (focused_replacement) {
        vk_texture_register(SOURCE_SLOT, focused_replacement, NULL);
        focused_replacement = NULL;
    }
}

static unsigned focused_endpoint(unsigned generation, unsigned layer, unsigned mip, unsigned block_x, unsigned block_y) {
    return (67 * generation + 43 * layer + 91 * mip + 37 * block_x + 61 * block_y + 11) & 0xff;
}

static int focused_seed(const GfxBackend *b, const tex_t *texture, unsigned generation, uint8_t expected[STORAGE]) {
    CHECK(texture->L.size <= STORAGE, "padded source exceeded fixture storage");
    memset(expected, 0xd9, (size_t)texture->L.size);
    unsigned meaningful = 0;
    for (unsigned layer = 0; layer < 2; ++layer)
        for (unsigned mip = 0; mip < 2; ++mip) {
            const unsigned bw = ((WIDTH >> mip) + 3) / 4;
            const unsigned bh = ((HEIGHT >> mip) + 3) / 4;
            uint8_t blocks[((WIDTH + 3) / 4) * ((HEIGHT + 3) / 4) * 8] = {0};
            for (unsigned y = 0; y < bh; ++y)
                for (unsigned x = 0; x < bw; ++x)
                    blocks[(y * bw + x) * 8] = focused_endpoint(generation, layer, mip, x, y);
            CHECK(!nvn_swizzle(&texture->d, mip, layer, blocks, bw * 8, expected), "pack layer %u mip %u", layer, mip);
            meaningful += bw * bh * 8;
        }
    CHECK(meaningful < texture->L.size, "fixture requires real block-linear padding");
    memset(texture->mem - GUARD, 0x5b, GUARD);
    memcpy(texture->mem, expected, (size_t)texture->L.size);
    memset(texture->mem + texture->L.size, 0xb5, GUARD);
    b->guest_written((uintptr_t)texture->mem - GUARD, texture->L.size + 2 * GUARD);
    return 0;
}

static int focused_guard(const tex_t *source, const uint8_t expected[STORAGE]) {
    CHECK(!memcmp(source->mem, expected, (size_t)source->L.size), "source blocks or padding changed");
    for (unsigned i = 0; i < GUARD; ++i) {
        CHECK(source->mem[(int)i - GUARD] == 0x5b && source->mem[source->L.size + i] == 0xb5,
              "raw source guard %u changed", i);
    }
    return 0;
}

static int focused_draw(const GfxBackend *b, const prog_t *program, tex_t *target, unsigned layer, unsigned mip,
                        unsigned generation, const tex_t *source, int slot, int path, uint64_t *pixels_checked) {
    const unsigned w = WIDTH >> mip, h = HEIGHT >> mip, pitch = (w + 8) * 4;
    uint8_t *result = target->pool->mem + 0x80000;
    const size_t result_size = 2 * GUARD + pitch * (h + 2);
    memset(result, 0xac, result_size);
    b->guest_written((uintptr_t)result, result_size);
    _Alignas(8) uint8_t stream[4096];
    uint8_t *next = put(stream, OP_BEGIN, NULL, 0);
    const p_set_rt attachments = {.n = 1, .color = {target}};
    next = put(next, OP_SET_RT, &attachments, sizeof attachments);
    const p_scissor whole = {0, 0, WIDTH + 2, HEIGHT + 2};
    next = put(next, OP_SCISSOR, &whole, sizeof whole);
    const p_clear_color clear = {0, 0xf, {0, 1, 0, 1}};
    next = put(next, OP_CLEAR_COLOR, &clear, sizeof clear);
    p_viewports viewport = {.n = 1};
    viewport.v[0][2] = (float)w;
    viewport.v[0][3] = (float)h;
    viewport.v[0][5] = 1.0f;
    next = put(next, OP_VIEWPORTS, &viewport, sizeof viewport);
    const p_scissor scissor = {0, 0, w, h};
    next = put(next, OP_SCISSOR, &scissor, sizeof scissor);
    const p_bind_program bind = {program, 3};
    next = put(next, OP_BIND_PROGRAM, &bind, sizeof bind);
    const p_bind_handles sample = {.stage = NVN_STAGE_FS, .n = 1,
        .h = {(uint64_t)slot | ((uint64_t)SAMPLER_SLOT << 20)}};
    next = put(next, OP_BIND_TEX, &sample, sizeof sample);
    const p_draw draw = {NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3, 0, 0};
    next = put(next, OP_DRAW, &draw, sizeof draw);
    const int64_t row_stride = pitch;
    next = put(next, OP_COPY_STRIDE, &row_stride, sizeof row_stride);
    const p_copy_b2t readback = {.src = (uintptr_t)(result + GUARD), .tex = target,
                                .r = {0, 0, 0, w + 2, h + 2, 1}};
    next = put(next, OP_COPY_T2B, &readback, sizeof readback);
    put(next, OP_END, NULL, 0);

    const unsigned prior = focused_receipts;
    uint64_t handle = (uintptr_t)stream;
    const uint64_t fence = b->submit(&handle, 1);
    CHECK(fence && b->fence_wait(fence, UINT64_C(5000000000)), "mip %u draw did not complete", mip);
    b->guest_read((uintptr_t)result, result_size);
    printf("focused-cpu-mip: slot=%d layer=%u mip=%u expected-path=%d captured=%u\n",
           slot, layer, mip, path, focused_receipts - prior);
    for (unsigned y = 0; y < h + 2; ++y) {
        for (unsigned x = 0; x < w + 2; ++x) {
            const uint8_t *actual = result + GUARD + y * pitch + x * 4;
            if (x < w && y < h) {
                const unsigned expected = focused_endpoint(generation, layer, mip, x / 4, y / 4);
                CHECK(actual[0] == expected && !actual[1] && !actual[2] && actual[3] == 255,
                       "gen %u layer %u mip %u pixel %u,%u expected %u/0/0/255 got %u/%u/%u/%u",
                       generation, layer, mip, x, y, expected, actual[0], actual[1], actual[2], actual[3]);
                ++*pixels_checked;
            } else {
                CHECK(!actual[0] && actual[1] == 255 && !actual[2] && actual[3] == 255,
                      "mip %u native target guard %u,%u changed", mip, x, y);
            }
        }
        for (unsigned i = (w + 2) * 4; i < pitch; ++i)
            CHECK(result[GUARD + y * pitch + i] == 0xac, "pitched readback guard changed");
    }
    for (unsigned i = 0; i < GUARD; ++i)
        CHECK(result[i] == 0xac && result[GUARD + pitch * (h + 2) + i] == 0xac, "readback boundary guard changed");

    if (path < 0) {
        CHECK(focused_receipts == prior, "pinned parent unexpectedly entered the new multi-mip lane");
        return 0;
    }
    const VkCpuSampleRead *r = &focused_receipt;
    CHECK(focused_receipts == prior + 1 && r->slot == slot && r->serial == source->serial && r->registration &&
          r->address == (uintptr_t)source->mem && r->size == source->L.size && r->backing_buffer &&
          r->mapping && r->version.id && r->instance && r->upload && r->image && r->view && r->position.scene == fence &&
          r->material_path == path, "array draw had %u receipts, path %u expected %d", focused_receipts - prior,
          r->material_path, path);
#if FOCUSED_ARRAY_RECEIPTS
    const unsigned restricted = slot == RESTRICTED_SLOT;
    CHECK(r->format == VK_FORMAT_BC4_UNORM_BLOCK && r->layers == 2 && r->levels == 2 &&
          r->view_base == restricted && r->view_layer == restricted &&
          r->view_levels == 2 - restricted && r->view_layers == 2 - restricted,
          "actual view did not select the intended original layer/mip range");
#endif
    printf("focused-cpu-mip: slot=%d layer=%u mip=%u path=%d serial=%llu registration=%llu version=%llu image=%p "
           "view=%p instance=%llu upload=%llu read=%llu/%llu mapping=%llu backing=%p offset=%llu\n", slot, layer, mip, path,
           (unsigned long long)r->serial, (unsigned long long)r->registration, (unsigned long long)r->version.id,
           (void *)r->image, (void *)r->view, (unsigned long long)r->instance, (unsigned long long)r->upload,
           (unsigned long long)r->position.scene, (unsigned long long)r->position.ordinal,
           (unsigned long long)r->mapping, (void *)r->backing_buffer, (unsigned long long)r->backing_offset);
    return 0;
}

static int focused_cpu_sample_probe(const GfxBackend *b, uint8_t *guest) {
    const int control = getenv("NX2NAVI_PROBE_CPU_MIP_CONTROL") != NULL;
    static uint8_t controls[2][2][2][0x880], code[2][2][2][0x80];
    static char reflection[2][2][192];
    const GfxShader *vs = gfx_shader_own(hdr_fullscreen_spv, sizeof hdr_fullscreen_spv / sizeof *hdr_fullscreen_spv,
        "{\"key\":\"focused-array-vs\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}");
    CHECK(vs, "owned fullscreen module");
    const uint32_t *spirv[2][2] = {
        {focused_layer0_mip0_spv, focused_layer0_mip1_spv},
        {focused_layer1_mip0_spv, focused_layer1_mip1_spv},
    };
    const size_t word_counts[2][2] = {
        {sizeof focused_layer0_mip0_spv / sizeof(uint32_t), sizeof focused_layer0_mip1_spv / sizeof(uint32_t)},
        {sizeof focused_layer1_mip0_spv / sizeof(uint32_t), sizeof focused_layer1_mip1_spv / sizeof(uint32_t)},
    };
    prog_t programs[2][2] = {0};
    for (unsigned layer = 0; layer < 2; ++layer)
        for (unsigned mip = 0; mip < 2; ++mip) {
            snprintf(reflection[layer][mip], sizeof reflection[layer][mip],
                "{\"key\":\"focused-layer%u-mip%u\",\"stage\":\"ps\",\"cbufs\":[],\"images\":[],"
                "\"textures\":[{\"binding\":1,\"cbuf_slot\":2,\"handle\":8,\"type\":259}]}", layer, mip);
            const GfxShader *fs = gfx_shader_own(spirv[layer][mip], word_counts[layer][mip], reflection[layer][mip]);
            CHECK(fs, "owned layer %u mip %u direct sample module", layer, mip);
            programs[layer][mip] = (prog_t){.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 2};
            for (uint32_t stage = 0; stage < 2; ++stage) {
                uint8_t *ctl = controls[layer][mip][stage];
                const uint32_t size = sizeof code[layer][mip][stage];
                memcpy(ctl + 0x704, &size, sizeof size);
                memcpy(ctl + 0x714, &stage, sizeof stage);
                programs[layer][mip].sd[stage] = (NVNshaderData){.data = (uintptr_t)code[layer][mip][stage], .control = ctl};
                vk_exec_probe_shader(ctl, stage ? fs : vs);
            }
        }

    uint8_t *base = guest + 0xc00000;
    pool_t pool = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = base, .game_mem = base, .size = 0x100000};
    CHECK(b->pool_init(&pool), "actual CPU-imported pool");
    tex_t sources[2], target;
    uint8_t expected[2][STORAGE];
    for (unsigned i = 0; i < 2; ++i) {
        init_tex(&sources[i], &pool, (i + 1) * 0x10000, NVN_FORMAT_RGTC1_UNORM);
        sources[i].serial = nvn_new_serial();
        sources[i].d.target = NVN_TEXTURE_TARGET_2D_ARRAY;
        sources[i].d.width = WIDTH;
        sources[i].d.height = HEIGHT;
        sources[i].d.depth = 2;
        sources[i].d.levels = 2;
        nvn_tex_layout(&sources[i].d, &sources[i].L);
        CHECK(sources[i].L.layers == 2, "original array layout has both layers");
        if (focused_seed(b, &sources[i], i, expected[i])) return 1;
        VkMemSpan span;
        CHECK(vk_mem_lookup((uintptr_t)sources[i].mem, sources[i].L.size, &span) &&
              vk_mem_cpu_visible_span(&span, (uintptr_t)sources[i].mem, sources[i].L.size), "verified raw source import");
    }
    init_tex(&target, &pool, 0x40000, NVN_FORMAT_RGBA8);
    target.serial = nvn_new_serial();
    target.d.width = WIDTH + 2;
    target.d.height = HEIGHT + 2;
    nvn_tex_layout(&target.d, &target.L);
    const samp_par nearest = {.minf = NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST, .magf = NVN_MAG_FILTER_NEAREST,
        .ws = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wt = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wr = NVN_WRAP_MODE_CLAMP_TO_EDGE, .lod_max = 1};
    vk_sampler_register(SAMPLER_SLOT, &nearest);
    vk_texture_register(SOURCE_SLOT, &sources[0], NULL);
    const view_t restricted = {.set_levels = 1, .base_level = 1, .nlevels = 1,
        .set_layers = 1, .min_layer = 1, .nlayers = 1,
        .set_target = 1, .target = NVN_TEXTURE_TARGET_2D_ARRAY};
    vk_texture_register(RESTRICTED_SLOT, &sources[0], &restricted);
    uint64_t pixels = 0;
    const int upload = control ? -1 : UPLOAD, reuse = control ? -1 : REUSE;
    if (focused_draw(b, &programs[0][0], &target, 0, 0, 0, &sources[0], SOURCE_SLOT, upload, &pixels)) return 1;
    const VkCpuSampleRead initial = focused_receipt;
    for (unsigned layer = 0; layer < 2; ++layer)
        for (unsigned mip = 0; mip < 2; ++mip) {
            if (!layer && !mip) continue;
            if (focused_draw(b, &programs[layer][mip], &target, layer, mip, 0, &sources[0], SOURCE_SLOT, reuse, &pixels))
                return 1;
        }
    // LOD 0 and layer 0 in this one-plane view must return original layer 1, mip 1.
    if (focused_draw(b, &programs[0][0], &target, 1, 1, 0, &sources[0], RESTRICTED_SLOT, reuse, &pixels)) return 1;
    if (!control) {
        CHECK(focused_receipt.instance == initial.instance && focused_receipt.upload == initial.upload &&
              focused_receipt.view != initial.view && focused_receipt.registration != initial.registration,
              "restricted view needs its own registration and view on the reused material instance");
        const op_hdr empty[2] = {{OP_BEGIN, sizeof(op_hdr)}, {OP_END, sizeof(op_hdr)}};
        uint64_t handle = (uintptr_t)empty;
        const uint64_t fence = b->submit(&handle, 1);
        CHECK(b->fence_wait(fence, UINT64_C(5000000000)) && focused_cpu_sample_evict(&sources[0], initial.image),
              "forced native eviction preserved the exact CPU material provider");
        if (focused_draw(b, &programs[0][0], &target, 1, 1, 0, &sources[0], RESTRICTED_SLOT, RESTORE, &pixels)) return 1;
        CHECK(focused_receipt.instance != initial.instance && focused_receipt.upload != initial.upload &&
              rc_input_equal(&focused_receipt.version.input, &initial.version.input),
              "restore did not consume the original immutable provider on a new instance");
        const uint64_t restored_instance = focused_receipt.instance;
        focused_replacement = &sources[1];
        if (focused_draw(b, &programs[1][1], &target, 1, 1, 0, &sources[0], SOURCE_SLOT, reuse, &pixels)) return 1;
        CHECK(!focused_replacement && focused_receipt.instance == restored_instance &&
              focused_receipt.registration == initial.registration,
              "old acquired draw retained its array view across slot replacement");
    } else {
        vk_texture_register(SOURCE_SLOT, &sources[1], NULL);
    }
    if (focused_draw(b, &programs[1][0], &target, 1, 0, 1, &sources[1], SOURCE_SLOT, upload, &pixels) ||
        focused_draw(b, &programs[0][1], &target, 0, 1, 1, &sources[1], SOURCE_SLOT, reuse, &pixels)) return 1;
    if (!control) CHECK(focused_receipt.registration != initial.registration && focused_receipt.serial != initial.serial &&
        !rc_input_equal(&focused_receipt.version.input, &initial.version.input), "new draw did not acquire replacement identity");
    if (focused_guard(&sources[0], expected[0]) || focused_guard(&sources[1], expected[1])) return 1;

    printf("focused-cpu-mip: %s passed pixels=%llu source-storage=%llu layers=2 mips=2 receipts=%u\n",
           control ? "parent-control" : "native-candidate", (unsigned long long)pixels,
           (unsigned long long)sources[0].L.size, focused_receipts);
    b->texture_release(&sources[0]);
    b->texture_release(&sources[1]);
    b->texture_release(&target);
    b->pool_fini(&pool);
    return 0;
}
