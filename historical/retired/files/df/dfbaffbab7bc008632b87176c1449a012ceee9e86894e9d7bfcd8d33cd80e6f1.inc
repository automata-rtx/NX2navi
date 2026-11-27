
#include <math.h>
#include "hdr_fullscreen_spv.h"
#include "focused_mip_probe_spv.h"
#include "tex.h"
#include "texture_resource.h"
#include "vk_cpu_sample.h"

void vk_exec_probe_shader(const uint8_t *control, const GfxShader *shader);

#include "focused_material_observation.h"
int focused_cpu_sample_evict(const tex_t *texture, VkImage image);

enum { WIDTH = 37, HEIGHT = 19, GUARD = 64, STORAGE = 8192, SOURCE_SLOT = 17,
       RESTRICTED_SLOT = 18, SAMPLER_SLOT = 3, LATER_SLOT = 29, LATER_RED = 16 };
enum { EXTERNAL_CANCEL = -2, CONTROL = -1, REUSE = 0, UPLOAD = 1, RESTORE = 2 };

static VkCpuSampleRead observed_read;
static FocusedMaterial observed_material;
static unsigned receipt_count;
static const tex_t *current_source;
static const GfxBackend *mutation_backend;
static const uint8_t *pending_mutation, *retry_mutation, *replay_mutation;
static int replay_enabled, replay_deferred, replay_mutated;
static VkCpuSampleRead replay_original;

int focused_conversion_later_defer(int slot, VkImage image, const VkCpuSampleRead *read) {
    if (!replay_enabled || slot != LATER_SLOT || replay_deferred) return 0;
    if (!image || !read || read->slot != SOURCE_SLOT || !read->astc_policy || !read->version.id ||
        !read->version.input.payload || read->replayed || !replay_mutation)
        rt_fatal("later compatibility binding did not follow the exact original ASTC acquisition");
    replay_original = *read;
    replay_deferred = 1;
    return 1;
}

void focused_conversion_before_replay(unsigned op) {
    if (op != OP_DRAW || !replay_enabled || !replay_deferred || replay_mutated) return;
    memcpy(current_source->mem, replay_mutation, (size_t)current_source->L.size);
    mutation_backend->guest_written((uintptr_t)current_source->mem, current_source->L.size);
    replay_mutated = 1;
    printf("focused-astc-material: replay-raw-mutation scene=%llu ordinal=%llu version=%llu payload=%llu\n",
           (unsigned long long)replay_original.position.scene, (unsigned long long)replay_original.position.ordinal,
           (unsigned long long)replay_original.version.id, (unsigned long long)replay_original.version.input.payload);
}

void focused_conversion_retry_unlocked(const VkCpuSampleRead *read) {
    if (!retry_mutation) return;
    memcpy(current_source->mem, retry_mutation, (size_t)current_source->L.size);
    mutation_backend->guest_written((uintptr_t)current_source->mem, current_source->L.size);
    retry_mutation = NULL;
    printf("focused-astc-material: retry-raw-mutation scene=%llu ordinal=%llu version=%llu payload=%llu\n",
           (unsigned long long)read->position.scene, (unsigned long long)read->position.ordinal,
           (unsigned long long)read->version.id, (unsigned long long)read->version.input.payload);
}
static int discard_recording, discarded_commands;

int focused_conversion_finish_recording(int recorded) {
    if (!discard_recording || !recorded) return recorded;
    discarded_commands = recorded;
    discard_recording = 0;
    return 0;
}

void focused_cpu_sample_before_issue(const VkCpuSampleRead *read) {
    if (read->slot != SOURCE_SLOT && read->slot != RESTRICTED_SLOT) return;
    observed_read = *read;
    observed_material = focused_material_info(current_source, read->image);
    ++receipt_count;
    if (pending_mutation) {
        memcpy(current_source->mem, pending_mutation, (size_t)current_source->L.size);
        mutation_backend->guest_written((uintptr_t)current_source->mem, current_source->L.size);
        pending_mutation = NULL;
    }
}

static void authored_color(uint8_t color[4], unsigned alpha, unsigned mip, unsigned bx, unsigned by) {
    color[0] = 38 + (37 * bx + 61 * by + 29 * mip) % 180;
    color[1] = 40 + (13 * bx + 77 * by + 89 * mip) % 155;
    color[2] = 46 + (97 * bx + 23 * by + 47 * mip) % 165;
    color[3] = alpha && mip == 1 && ((bx + by) & 1) ? (bx % 3) * 64 : 255;
}

static void authored_block(uint8_t block[16], const uint8_t color[4]) {
    // ASTC LDR void extent with four authored 16-bit color channels and a constant value over its 4x4 footprint.
    const uint64_t mode = UINT64_C(0xfffffffffffffdfc);
    memcpy(block, &mode, sizeof mode);
    for (unsigned c = 0; c < 4; ++c) {
        const uint16_t encoded = color[c] * UINT16_C(257);
        memcpy(block + 8 + 2 * c, &encoded, sizeof encoded);
    }
}

static int authored_source(const tex_t *texture, unsigned alpha, uint8_t expected[STORAGE]) {
    CHECK(texture->L.size <= STORAGE, "padded ASTC source fits fixture storage");
    memset(expected, 0xd9, (size_t)texture->L.size);
    unsigned meaningful = 0;
    for (unsigned mip = 0; mip < 2; ++mip) {
        const unsigned bw = ((WIDTH >> mip) + 3) / 4;
        const unsigned bh = ((HEIGHT >> mip) + 3) / 4;
        uint8_t blocks[((WIDTH + 3) / 4) * ((HEIGHT + 3) / 4) * 16];
        for (unsigned y = 0; y < bh; ++y)
            for (unsigned x = 0; x < bw; ++x) {
                uint8_t color[4];
                authored_color(color, alpha, mip, x, y);
                authored_block(blocks + (y * bw + x) * 16, color);
            }
        CHECK(!nvn_swizzle(&texture->d, mip, 0, blocks, bw * 16, expected), "pack ASTC mip %u", mip);
        meaningful += bw * bh * 16;
    }
    CHECK(meaningful == 1040 && meaningful < texture->L.size, "exact ASTC blocks occupy part of the padded envelope");
    return 0;
}

static void write_initial(const GfxBackend *b, const tex_t *source, const uint8_t *expected) {
    memset(source->mem - GUARD, 0x5b, GUARD);
    memcpy(source->mem, expected, (size_t)source->L.size);
    memset(source->mem + source->L.size, 0xb5, GUARD);
    b->guest_written((uintptr_t)source->mem - GUARD, source->L.size + 2 * GUARD);
}

static int source_guards(const tex_t *source, const uint8_t expected[STORAGE]) {
    CHECK(!memcmp(source->mem, expected, (size_t)source->L.size), "authored ASTC blocks and contiguously padded source unchanged");
    for (unsigned i = 0; i < GUARD; ++i)
        CHECK(source->mem[(int)i - GUARD] == 0x5b && source->mem[source->L.size + i] == 0xb5,
              "raw source guard %u changed", i);
    return 0;
}

static unsigned srgb_to_linear_byte(unsigned value) {
    const double s = value / 255.0;
    double linear = s <= 0.04045 ? s / 12.92 : pow((s + 0.055) / 1.055, 2.4);
    return (unsigned)(linear * 255.0 + 0.5);
}

static uint32_t expected_format(unsigned srgb, unsigned compressed_alpha) {
    return compressed_alpha ? (srgb ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK)
                            : (srgb ? VK_FORMAT_BC1_RGB_SRGB_BLOCK : VK_FORMAT_BC1_RGB_UNORM_BLOCK);
}

static int sample_pixels(const uint8_t *result, unsigned width, unsigned height, size_t pitch, unsigned mip,
                         unsigned alpha, unsigned srgb, unsigned red_bias, uint64_t *pixels) {
    const int bc_error[3] = {5, 3, 5};
    uint32_t distinct_transfer = 0, alpha_texels = 0;
    for (unsigned y = 0; y < height + 2; ++y) {
        for (unsigned x = 0; x < width + 2; ++x) {
            const uint8_t *actual = result + GUARD + y * pitch + x * 4;
            if (x >= width || y >= height) {
                CHECK(!actual[0] && actual[1] == 255 && !actual[2] && actual[3] == 255,
                      "native target guard (%u,%u) changed", x, y);
                continue;
            }
            uint8_t expected[4];
            authored_color(expected, alpha, mip, x / 4, y / 4);
            for (unsigned c = 0; c < 3; ++c) {
                // The encoder stores flat ASTC colors as RGB565. Bound the encoded error first, then
                // apply the source view's sampling transfer function and the linear destination's rounding.
                unsigned lo = expected[c] - bc_error[c], hi = expected[c] + bc_error[c];
                if (srgb) {
                    lo = srgb_to_linear_byte(lo) - 1;
                    hi = srgb_to_linear_byte(hi) + 1;
                }
                if (c == 0) lo += red_bias, hi += red_bias;
                CHECK(actual[c] >= lo && actual[c] <= hi,
                      "encoding=%s mip=%u alpha=%u pixel=%u,%u channel=%u got=%u range=%u..%u",
                      srgb ? "srgb" : "unorm", mip, alpha, x, y, c, actual[c], lo, hi);
                distinct_transfer += abs((int)actual[c] - (int)(srgb ? expected[c] : srgb_to_linear_byte(expected[c]))) > 8;
            }
            CHECK(actual[3] == expected[3], "mip=%u pixel=%u,%u alpha got=%u wanted=%u",
                  mip, x, y, actual[3], expected[3]);
            alpha_texels += expected[3] != 255;
            ++*pixels;
        }
        for (size_t byte = (width + 2) * 4; byte < pitch; ++byte)
            CHECK(result[GUARD + y * pitch + byte] == 0xac, "pitch guard changed");
    }
    for (unsigned i = 0; i < GUARD; ++i)
        CHECK(result[i] == 0xac && result[GUARD + pitch * (height + 2) + i] == 0xac, "result boundary guard changed");
    CHECK(distinct_transfer >= width * height && (!alpha || !mip || alpha_texels > 0),
          "pixel oracle distinguishes sRGB conversion and replacement alpha");
    return 0;
}

static int focused_draw(const GfxBackend *b, const prog_t *program, tex_t *target, unsigned mip, unsigned alpha,
                        unsigned srgb, unsigned compressed_alpha, const tex_t *source, int slot,
                        int path, uint64_t *pixels_checked) {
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
    const uint64_t sampler = (uint64_t)SAMPLER_SLOT << 20;
    const p_bind_handles sample = {.stage = NVN_STAGE_FS, .n = 1 + replay_enabled,
        .h = {(uint64_t)slot | sampler, (uint64_t)LATER_SLOT | sampler}};
    next = put(next, OP_BIND_TEX, &sample, sizeof sample);
    const p_draw draw = {NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3, 0, 0};
    next = put(next, OP_DRAW, &draw, sizeof draw);
    const int64_t row_stride = pitch;
    next = put(next, OP_COPY_STRIDE, &row_stride, sizeof row_stride);
    const p_copy_b2t readback = {.src = (uintptr_t)(result + GUARD), .tex = target,
                                .r = {0, 0, 0, w + 2, h + 2, 1}};
    next = put(next, OP_COPY_T2B, &readback, sizeof readback);
    put(next, OP_END, NULL, 0);

    const unsigned prior = receipt_count;
    current_source = source;
    if (path == EXTERNAL_CANCEL) discard_recording = 1;
    uint64_t handle = (uintptr_t)stream;
    const uint64_t fence = b->submit(&handle, 1);
    CHECK(fence && b->fence_wait(fence, UINT64_C(5000000000)), "converted mip %u draw completed", mip);
    b->guest_read((uintptr_t)result, result_size);
    if (path == EXTERNAL_CANCEL) {
        CHECK(discarded_commands > 0 && !discard_recording && receipt_count == prior + 1 &&
              observed_read.position.scene == fence && observed_read.material_path == REUSE,
              "an externally canceled last part held the actual immutable read before queue disposition");
        for (size_t i = 0; i < result_size; ++i)
            CHECK(result[i] == 0xac, "known-unhanded last part changed private readback byte %zu", i);
        printf("focused-astc-material: externally-canceled scene=%llu ordinal=%llu version=%llu payload=%llu "
               "commands=%d report-untouched=1\n",
               (unsigned long long)fence, (unsigned long long)observed_read.position.ordinal,
               (unsigned long long)observed_read.version.id, (unsigned long long)observed_read.version.input.payload,
               discarded_commands);
        return 0;
    }
    if (sample_pixels(result, w, h, pitch, mip, alpha, srgb, replay_enabled ? LATER_RED : 0, pixels_checked)) return 1;

    const uint32_t format = expected_format(srgb, compressed_alpha);
    if (path == CONTROL) {
        const FocusedMaterial m = focused_material_info(source, VK_NULL_HANDLE);
        CHECK(receipt_count == prior && m.format == format,
              "parent legacy read interpreted ASTC conversion as format=%u, expected=%u", m.format, format);
        printf("focused-astc-material: parent encoding=%s mip=%u format=%u alpha=%u\n",
               srgb ? "srgb" : "unorm", mip, format, alpha);
        return 0;
    }
    const VkCpuSampleRead *r = &observed_read;
    const FocusedMaterial *m = &observed_material;
    const unsigned restricted = slot == RESTRICTED_SLOT;
    CHECK(receipt_count == prior + 1 && r->slot == slot && r->serial == source->serial && r->registration &&
          r->address == (uintptr_t)source->mem && r->size == source->L.size && r->backing_buffer && r->mapping &&
          r->version.id && r->instance && r->upload && r->image && r->view && r->position.scene == fence &&
          r->material_path == path && r->format == format && r->nvn_format == (unsigned)source->d.format &&
          r->layers == 1 && r->levels == 2 && r->view_base == restricted && r->view_levels == 2 - restricted &&
          r->view_layers == 1 && m->material && m->provider && m->format == format && m->provider_format == format &&
          m->recipe_format == (unsigned)source->d.format && m->target_encoding == (compressed_alpha ? 1u : 2u),
          "actual acquired converted receipt count=%u path=%u expected=%d vk=%u provider-vk=%u expected-vk=%u",
          receipt_count - prior, r->material_path, path, r->format, m->provider_format, format);
#if FOCUSED_CONVERTED
    CHECK(r->astc_width == 4 && r->astc_height == 4 && r->astc_srgb == srgb && r->astc_policy == 3 &&
          r->conversion == m->target_encoding, "actual converted policy and target encoding");
#endif
    printf("focused-astc-material: encoding=%s mip=%u alpha=%u path=%d nvn=%u format=%u recipe=%u "
           "material=%llu provider=%p version=%llu instance=%llu upload=%llu image=%p view=%p registration=%llu "
           "scene=%llu ordinal=%llu payload=%llu\n",
           srgb ? "srgb" : "unorm", mip, alpha, path, r->nvn_format, r->format, m->recipe_format,
           (unsigned long long)m->material, (void *)m->provider, (unsigned long long)r->version.id,
           (unsigned long long)r->instance, (unsigned long long)r->upload, (void *)r->image, (void *)r->view,
           (unsigned long long)r->registration, (unsigned long long)r->position.scene,
           (unsigned long long)r->position.ordinal, (unsigned long long)r->version.input.payload);
    return 0;
}

static int previous_target_after_cancel(const GfxBackend *b, tex_t *target, unsigned srgb, uint64_t *pixels) {
    const size_t pitch = (WIDTH + 8) * 4, size = 2 * GUARD + pitch * (HEIGHT + 2);
    uint8_t *report = target->pool->mem + 0x82000;
    memset(report, 0xac, size);
    b->guest_written((uintptr_t)report, size);
    _Alignas(8) uint8_t stream[256];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    const int64_t stride = (int64_t)pitch;
    end = put(end, OP_COPY_STRIDE, &stride, sizeof stride);
    const p_copy_b2t readback = {.src = (uintptr_t)(report + GUARD), .tex = target,
                                .r = {0, 0, 0, WIDTH + 2, HEIGHT + 2, 1}};
    end = put(end, OP_COPY_T2B, &readback, sizeof readback);
    CHECK(xf_submit(b, stream, end), "separate later real readback of the submitted target");
    b->guest_read((uintptr_t)report, size);
    if (sample_pixels(report, WIDTH, HEIGHT, pitch, 0, 0, srgb, 0, pixels)) return 1;
    printf("focused-astc-material: prior-target-after-external-cancel pixels=%u guards=exact\n", WIDTH * HEIGHT);
    return 0;
}

static int evict_next_scope(const GfxBackend *b, const tex_t *source, VkImage image) {
    // Advance the normal submit epoch after the texture's last completed use.
    const op_hdr empty[2] = {{OP_BEGIN, sizeof(op_hdr)}, {OP_END, sizeof(op_hdr)}};
    uint64_t handle = (uintptr_t)empty;
    const uint64_t fence = b->submit(&handle, 1);
    CHECK(b->fence_wait(fence, UINT64_C(5000000000)) && focused_cpu_sample_evict(source, image),
          "production eviction left the exact provider associated with its original source");
    return 0;
}

static int focused_case(const GfxBackend *b, pool_t *pool, tex_t *target, prog_t programs[2],
                        unsigned srgb, int control, uint64_t *pixels) {
    tex_t source;
    init_tex(&source, pool, 0x10000 + 0x10000 * srgb,
             srgb ? NVN_FORMAT_RGBA_ASTC_4x4_SRGB : NVN_FORMAT_RGBA_ASTC_4x4);
    source.serial = nvn_new_serial();
    source.d.width = WIDTH;
    source.d.height = HEIGHT;
    source.d.levels = 2;
    nvn_tex_layout(&source.d, &source.L);
    uint8_t opaque[STORAGE], alpha[STORAGE];
    if (authored_source(&source, 0, opaque) || authored_source(&source, 1, alpha)) return 1;
    write_initial(b, &source, opaque);
    VkMemSpan span;
    CHECK(vk_mem_lookup((uintptr_t)source.mem, source.L.size, &span) &&
          vk_mem_cpu_visible_span(&span, (uintptr_t)source.mem, source.L.size) &&
          !vk_mem_shadow_storage(), "actual raw CPU import");

    vk_texture_register(SOURCE_SLOT, &source, NULL);
    const view_t restricted = {.set_levels = 1, .base_level = 1, .nlevels = 1};
    vk_texture_register(RESTRICTED_SLOT, &source, &restricted);
    const int upload = control ? CONTROL : UPLOAD, reuse = control ? CONTROL : REUSE;
    const int inject = !control && getenv("NX2NAVI_PROBE_ASTC_MATERIAL_FAULTS");
    const int external_cancel = !control && (inject || getenv("NX2NAVI_PROBE_ASTC_EXTERNAL_CANCEL"));
    if (focused_draw(b, &programs[0], target, 0, 0, srgb, 0, &source, SOURCE_SLOT, upload, pixels)) return 1;
    const VkCpuSampleRead original = observed_read;
    const FocusedMaterial original_material = observed_material;
    if (external_cancel && !srgb) {
        if (focused_draw(b, &programs[1], target, 1, 0, srgb, 0, &source, SOURCE_SLOT, EXTERNAL_CANCEL, pixels) ||
            previous_target_after_cancel(b, target, srgb, pixels)) return 1;
        CHECK(observed_read.view == original.view && observed_read.instance == original.instance &&
              rc_input_equal(&observed_read.version.input, &original.version.input),
              "the externally canceled part carried the real retained BC1 view");
    }
    if (focused_draw(b, &programs[1], target, 1, 0, srgb, 0, &source, SOURCE_SLOT, reuse, pixels) ||
        focused_draw(b, &programs[0], target, 1, 0, srgb, 0, &source, RESTRICTED_SLOT, reuse, pixels)) return 1;
    if (!control) {
        CHECK(observed_read.instance == original.instance && observed_read.view != original.view &&
              observed_read.registration != original.registration && observed_material.provider == original_material.provider,
              "restricted view reuses the exact BC1 provider with its own view");
        if (evict_next_scope(b, &source, original.image) ||
            focused_draw(b, &programs[0], target, 1, 0, srgb, 0, &source, RESTRICTED_SLOT, RESTORE, pixels)) return 1;
        const VkCpuSampleRead restored = observed_read;
        CHECK(restored.instance != original.instance && restored.upload != original.upload &&
              observed_material.material == original_material.material && observed_material.provider == original_material.provider &&
              rc_input_equal(&restored.version.input, &original.version.input),
              "evicted BC1 restored the exact provider and format on a new native instance");
        mutation_backend = b;
        pending_mutation = alpha;
        if (focused_draw(b, &programs[0], target, 1, 0, srgb, 0, &source, RESTRICTED_SLOT, REUSE, pixels)) return 1;
        CHECK(!pending_mutation && observed_read.view == restored.view && observed_read.instance == restored.instance,
              "draw acquired BC1 before source opacity mutation and retained its original view");
    } else {
        memcpy(source.mem, alpha, (size_t)source.L.size);
        b->guest_written((uintptr_t)source.mem, source.L.size);
    }
    if (focused_draw(b, &programs[0], target, 0, 1, srgb, 1, &source, SOURCE_SLOT, upload, pixels)) return 1;
    const VkCpuSampleRead widened = observed_read;
    const FocusedMaterial alpha_material = observed_material;
    if (!control) {
        CHECK(widened.registration == original.registration && widened.mapping == original.mapping &&
              widened.instance != original.instance && alpha_material.provider != original_material.provider &&
              !rc_input_equal(&widened.version.input, &original.version.input),
              "the next read of the same registration captured the revised source as BC3");
    }
    if (focused_draw(b, &programs[0], target, 1, 1, srgb, 1, &source, RESTRICTED_SLOT, reuse, pixels)) return 1;
    if (!control) {
        if (evict_next_scope(b, &source, widened.image)) return 1;
        if (focused_draw(b, &programs[1], target, 1, 1, srgb, 1, &source, SOURCE_SLOT, RESTORE, pixels)) return 1;
        CHECK(observed_read.instance != widened.instance && observed_read.upload != widened.upload &&
              observed_material.material == alpha_material.material && observed_material.provider == alpha_material.provider &&
              rc_input_equal(&observed_read.version.input, &widened.version.input),
              "evicted BC3 restored exact alpha encoding and version");
    }
    if (source_guards(&source, alpha)) return 1;
    b->texture_release(&source);
    return 0;
}

static int focused_pressure_case(const GfxBackend *b, pool_t *pool, tex_t *target, prog_t programs[2],
                                 unsigned srgb, int terminal, uint64_t *pixels) {
    tex_t source;
    init_tex(&source, pool, 0x30000 + 0x20000 * srgb,
             srgb ? NVN_FORMAT_RGBA_ASTC_4x4_SRGB : NVN_FORMAT_RGBA_ASTC_4x4);
    source.serial = nvn_new_serial();
    source.d.width = WIDTH;
    source.d.height = HEIGHT;
    source.d.levels = 2;
    nvn_tex_layout(&source.d, &source.L);
    uint8_t opaque[STORAGE], alpha[STORAGE];
    if (authored_source(&source, 0, opaque) || authored_source(&source, 1, alpha)) return 1;

    write_initial(b, &source, opaque);
    vk_texture_register(SOURCE_SLOT, &source, NULL);
    uint64_t first_version;
    if (terminal) {
        // This first operation has no completed converter and no compatible older recording to release.
        vk_astc_scratch_fail(3);
        printf("focused-astc-material: triggering isolated no-progress required operation\n");
        fflush(stdout);
        focused_draw(b, &programs[0], target, 0, 0, srgb, 0, &source, SOURCE_SLOT, UPLOAD, pixels);
        CHECK(0, "required binding returned from a sustained no-compatible-progress condition");
    }
    if (!srgb) {
        mutation_backend = b;
        retry_mutation = alpha;
    }
    vk_astc_scratch_fail(srgb ? 1 : 2);
    if (focused_draw(b, &programs[0], target, 0, 0, srgb, 0, &source, SOURCE_SLOT, UPLOAD, pixels)) return 1;
    first_version = observed_read.version.id;
    CHECK(srgb || !retry_mutation, "first retry mutated original storage while its immutable version was owned");

    // A distinct later original read selects these bytes. The first draw had already acquired its opaque snapshot.
    if (srgb) write_initial(b, &source, alpha);
    if (focused_draw(b, &programs[0], target, 0, 1, srgb, 1, &source, SOURCE_SLOT, UPLOAD, pixels)) return 1;
    CHECK(observed_read.version.id != first_version, "later draw acquired its own source version after retry");
    const VkCpuSampleRead widened = observed_read;
    const FocusedMaterial alpha_material = observed_material;
    if (evict_next_scope(b, &source, widened.image)) return 1;
    vk_astc_scratch_fail(1);
    if (focused_draw(b, &programs[1], target, 1, 1, srgb, 1, &source, SOURCE_SLOT, RESTORE, pixels)) return 1;
    CHECK(observed_read.instance != widened.instance && observed_read.upload != widened.upload &&
          observed_material.material == alpha_material.material && observed_material.provider == alpha_material.provider &&
          rc_input_equal(&observed_read.version.input, &widened.version.input),
          "pressure restore used one exact BC3 provider on fresh residency");
    if (source_guards(&source, alpha)) return 1;
    b->texture_release(&source);
    return 0;
}

static int focused_replay_case(const GfxBackend *b, pool_t *pool, tex_t *target, const prog_t *normal,
                               const prog_t *replay, uint64_t *pixels) {
    tex_t source, later;
    init_tex(&source, pool, 0x60000, NVN_FORMAT_RGBA_ASTC_4x4);
    source.serial = nvn_new_serial();
    source.d.width = WIDTH;
    source.d.height = HEIGHT;
    source.d.levels = 2;
    nvn_tex_layout(&source.d, &source.L);
    uint8_t opaque[STORAGE], alpha[STORAGE];
    if (authored_source(&source, 0, opaque) || authored_source(&source, 1, alpha)) return 1;
    write_initial(b, &source, opaque);
    init_tex(&later, pool, 0x70000, NVN_FORMAT_RGB8);
    later.serial = nvn_new_serial();
    later.d.width = later.d.height = 1;
    nvn_tex_layout(&later.d, &later.L);
    const uint8_t red[3] = {LATER_RED, 0x53, 0xba};
    memset(later.mem, 0, (size_t)later.L.size);
    CHECK(!nvn_swizzle(&later.d, 0, 0, red, sizeof red, later.mem), "authored compatibility texture");
    b->guest_written((uintptr_t)later.mem, later.L.size);
    vk_texture_register(SOURCE_SLOT, &source, NULL);
    vk_texture_register(LATER_SLOT, &later, NULL);

    replay_enabled = 1;
    replay_mutation = alpha;
    mutation_backend = b;
    if (focused_draw(b, replay, target, 1, 0, 0, 0, &source, SOURCE_SLOT, UPLOAD, pixels)) return 1;
    CHECK(replay_deferred && replay_mutated && observed_read.replayed && observed_read.version.id == replay_original.version.id &&
          observed_read.version.input.payload == replay_original.version.input.payload &&
          observed_read.image == replay_original.image && observed_read.view == replay_original.view,
          "same original BC1 version, payload and native view on exact operation replay");
    const uint64_t previous_version = observed_read.version.id;
    const uint64_t previous_payload = observed_read.version.input.payload;
    replay_enabled = 0;
    replay_mutation = NULL;
    if (focused_draw(b, normal, target, 1, 1, 0, 1, &source, SOURCE_SLOT, UPLOAD, pixels)) return 1;
    CHECK(!observed_read.replayed && observed_read.version.id != previous_version &&
          observed_read.version.input.payload != previous_payload && !source_guards(&source, alpha),
          "a later separate original read earned its own BC3 version and exact rewritten bytes");
    printf("focused-astc-material: replay-progress original=%llu successor=%llu later_red=%u\n",
           (unsigned long long)previous_version, (unsigned long long)observed_read.version.id, LATER_RED);
    b->texture_release(&later);
    b->texture_release(&source);
    return 0;
}

static int focused_cpu_sample_probe(const GfxBackend *b, uint8_t *guest) {
    const int control = getenv("NX2NAVI_PROBE_ASTC_MATERIAL_CONTROL") != NULL;
    static uint8_t controls[3][2][0x880], code[3][2][0x80];
    const GfxShader *vs = gfx_shader_own(hdr_fullscreen_spv, sizeof hdr_fullscreen_spv / sizeof *hdr_fullscreen_spv,
        "{\"key\":\"focused-astc-vs\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}");
    const uint32_t *modules[] = {focused_mip0_spv, focused_mip1_spv, focused_replay_spv};
    const size_t words[] = {sizeof focused_mip0_spv / sizeof(uint32_t), sizeof focused_mip1_spv / sizeof(uint32_t),
                            sizeof focused_replay_spv / sizeof(uint32_t)};
    const char *reflection[] = {
        "{\"key\":\"focused-astc-mip0\",\"stage\":\"ps\",\"cbufs\":[],\"sbufs\":[],\"images\":[],"
        "\"textures\":[{\"binding\":1,\"cbuf_slot\":2,\"handle\":8,\"type\":3}]}",
        "{\"key\":\"focused-astc-mip1\",\"stage\":\"ps\",\"cbufs\":[],\"sbufs\":[],\"images\":[],"
        "\"textures\":[{\"binding\":1,\"cbuf_slot\":2,\"handle\":8,\"type\":3}]}",
        "{\"key\":\"focused-astc-replay\",\"stage\":\"ps\",\"cbufs\":[],\"sbufs\":[],\"images\":[],"
        "\"textures\":[{\"binding\":1,\"cbuf_slot\":2,\"handle\":8,\"type\":3},"
        "{\"binding\":2,\"cbuf_slot\":2,\"handle\":10,\"type\":3}]}"
    };
    prog_t programs[3] = {0};
    for (unsigned mip = 0; mip < 3; ++mip) {
        const GfxShader *fs = gfx_shader_own(modules[mip], words[mip], reflection[mip]);
        CHECK(vs && fs, "two authored sampled-mip modules");
        programs[mip] = (prog_t){.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 2};
        for (uint32_t stage = 0; stage < 2; ++stage) {
            uint8_t *ctl = controls[mip][stage];
            const uint32_t size = sizeof code[mip][stage];
            memcpy(ctl + 0x704, &size, sizeof size);
            memcpy(ctl + 0x714, &stage, sizeof stage);
            programs[mip].sd[stage] = (NVNshaderData){.data = (uintptr_t)code[mip][stage], .control = ctl};
            vk_exec_probe_shader(ctl, stage ? fs : vs);
        }
    }

    uint8_t *base = guest + 0xc00000;
    pool_t pool = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = base, .game_mem = base, .size = 0x100000};
    CHECK(b->pool_init(&pool), "actual CPU-imported pool");
    CHECK(vk_astc_gpu() && vk_astc_bc() && vk_astc_bc1(), "enabled Vulkan ASTC transcode and BC1/BC3 features");
    tex_t target;
    init_tex(&target, &pool, 0x40000, NVN_FORMAT_RGBA8);
    target.serial = nvn_new_serial();
    target.d.width = WIDTH + 2;
    target.d.height = HEIGHT + 2;
    nvn_tex_layout(&target.d, &target.L);
    const samp_par nearest = {.minf = NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST, .magf = NVN_MAG_FILTER_NEAREST,
        .ws = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wt = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wr = NVN_WRAP_MODE_CLAMP_TO_EDGE,
        .lod_max = 1};
    vk_sampler_register(SAMPLER_SLOT, &nearest);
    uint64_t pixels = 0;
    if (getenv("NX2NAVI_PROBE_ASTC_NO_PROGRESS"))
        return focused_pressure_case(b, &pool, &target, programs, 0, 1, &pixels);
    if (focused_case(b, &pool, &target, programs, 0, control, &pixels) ||
        focused_case(b, &pool, &target, programs, 1, control, &pixels)) return 1;
    if (!control && getenv("NX2NAVI_PROBE_ASTC_MATERIAL_FAULTS") &&
        (focused_pressure_case(b, &pool, &target, programs, 0, 0, &pixels) ||
         focused_pressure_case(b, &pool, &target, programs, 1, 0, &pixels) ||
         focused_replay_case(b, &pool, &target, &programs[1], &programs[2], &pixels))) return 1;
    printf("focused-astc-material: %s passed pixels=%llu meaningful-source-bytes=1040 encodings=unorm,srgb mips=2 receipts=%u\n",
           control ? "parent-control" : "converted-candidate", (unsigned long long)pixels, receipt_count);
    b->texture_release(&target);
    b->pool_fini(&pool);
    return 0;
}

