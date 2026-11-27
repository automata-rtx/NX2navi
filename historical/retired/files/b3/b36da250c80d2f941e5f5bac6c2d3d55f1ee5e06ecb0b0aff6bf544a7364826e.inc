#include <limits.h>
#include "hdr_fullscreen_spv.h"
#include "focused_mip_probe_spv.h"
#include "tex.h"
#include "texture_resource.h"
#include "vk_cpu_sample.h"

void vk_exec_probe_shader(const uint8_t *, const GfxShader *);

enum { VOLUME_SIDE = 8, VOLUME_SLOT = 31, VOLUME_MIP_SLOT = 32, VOLUME_GPU_SLOT = 33, VOLUME_FLAT_SLOT = 34,
       VOLUME_SAMPLER = 3, VOLUME_PITCH = 48, VOLUME_BUFFER = 480 };
static const GfxBackend *volume_backend;
static tex_t *mutated_volume;
static unsigned mutated_level, mutated_layer, pending_revision, cancel_volume, canceled_volume;
static unsigned volume_count, checked_volume_pixels;
static struct {
    VkImage image;
    VkImageView view;
    VkTextureVolumeOrigin origin;
    RcRegistryPosition position;
} volume_proof[4];
static VkCpuSampleRead volume_cpu[4];
static unsigned volume_cpu_count, volume_restores;
static RcPreparedInput volume_restored_input;

void focused_volume_restored(const RcPreparedInput *input) {
    volume_restored_input = *input;
    volume_restores++;
}

static unsigned volume_dim(unsigned size, unsigned level) {
    unsigned shifted = size >> level;
    return shifted ? shifted : 1;
}

static uint32_t volume_value(unsigned format, unsigned x, unsigned y, unsigned z, unsigned level, unsigned revision,
                             uint8_t decoded[4]) {
    unsigned color[] = {x + 3*y + 5*z + 7*level + 3*revision, 3*x + 2*y + 7*z + 11*level + 2*revision,
                        7*x + y + 11*z + 13*level + revision, 3*x + y + 2*z + 3*revision};
    uint32_t packed = 0;
    if (format == NVN_FORMAT_R11G11B10F) {
        static const uint32_t exponent[] = {0, 13, 14, 15};
        static const uint8_t expected[] = {0, 64, 128, 255};
        packed = exponent[color[0] % 4] << 6 | exponent[color[1] % 4] << 17 | exponent[color[2] % 4] << 27;
        for (unsigned c = 0; c < 3; c++) decoded[c] = expected[color[c] % 4];
        decoded[3] = 255;
        return packed;
    }
    for (unsigned c = 0; c < 4; c++) {
        unsigned value;
        if (format == NVN_FORMAT_RGBA8SN) {
            int signed_value = (int)(color[c] % 109) - 19;
            value = (uint8_t)(int8_t)signed_value;
            decoded[c] = signed_value < 0 ? 0 : (unsigned)(signed_value * 255 + 63) / 127;
        } else {
            value = 20 + color[c] % 193;
            decoded[c] = value;
        }
        packed |= value << (8 * c);
    }
    return packed;
}

static int write_tiled_volume(tex_t *texture, unsigned level, unsigned layer, unsigned revision) {
    uint32_t pixels[VOLUME_SIDE * VOLUME_SIDE * VOLUME_SIDE];
    unsigned side = volume_dim(texture->d.width, level);
    unsigned depth = texture->d.target == NVN_TEXTURE_TARGET_3D ? volume_dim(texture->d.depth, level) : 1;
    for (unsigned z = 0; z < depth; z++) for (unsigned y = 0; y < side; y++) for (unsigned x = 0; x < side; x++) {
        uint8_t decoded[4];
        pixels[(z * side + y) * side + x] = volume_value(texture->d.format, x, y, z + layer, level, revision, decoded);
    }
    if (nvn_swizzle(&texture->d, level, layer, pixels, side * 4, texture->mem)) return 0;
    unsigned tile_h, tile_d;
    uint64_t base = layer * texture->L.layer_size;
    uint64_t lo = nvn_tex_level_geometry(&texture->d, &texture->L, level, &tile_h, &tile_d);
    uint64_t hi = level + 1 == texture->d.levels ? texture->L.layer_size :
        nvn_tex_level_geometry(&texture->d, &texture->L, level + 1, &tile_h, &tile_d);
    volume_backend->guest_written((uintptr_t)texture->mem + base + lo, hi - lo);
    return 1;
}

void focused_cpu_sample_before_issue(const VkCpuSampleRead *read) {
    if (!read->volume) return;
    if (volume_cpu_count == 4) rt_fatal("volume fixture CPU sample count");
    volume_cpu[volume_cpu_count++] = *read;
}

void focused_volume_used(VkImage image, VkImageView view, const VkTextureVolumeOrigin *origin,
                         RcRegistryPosition position) {
    if (volume_count == 4) rt_fatal("volume fixture issue count");
    volume_proof[volume_count].image = image;
    volume_proof[volume_count].view = view;
    volume_proof[volume_count].origin = *origin;
    volume_proof[volume_count++].position = position;
    if (pending_revision) {
        if (origin->serial != mutated_volume->serial ||
            !write_tiled_volume(mutated_volume, mutated_level, mutated_layer, pending_revision))
            rt_fatal("volume fixture same-address mutation");
        pending_revision = 0;
    }
}

int focused_conversion_finish_recording(int recorded) {
    if (!cancel_volume || !recorded) return recorded;
    canceled_volume = recorded;
    cancel_volume = 0;
    return 0;
}

int focused_cpu_sample_evict(const tex_t *, VkImage);
uint64_t focused_flat_volume_evict(const tex_t *, VkImage);

static uint8_t *volume_draw(uint8_t *out, const prog_t *program, tex_t *target, unsigned side,
                            unsigned slot, uint8_t *readback) {
    const p_set_rt rt = {.n = 1, .color = {target}};
    out = put(out, OP_SET_RT, &rt, sizeof rt);
    const p_clear_color clear = {0, 0xf, {0, 1, 0, 1}};
    out = put(out, OP_CLEAR_COLOR, &clear, sizeof clear);
    p_viewports viewport = {.n = 1};
    viewport.v[0][2] = viewport.v[0][3] = (float)side;
    viewport.v[0][5] = 1.0f;
    out = put(out, OP_VIEWPORTS, &viewport, sizeof viewport);
    const p_scissor scissor = {0, 0, side, side};
    out = put(out, OP_SCISSOR, &scissor, sizeof scissor);
    const p_bind_program bind = {program, 3};
    out = put(out, OP_BIND_PROGRAM, &bind, sizeof bind);
    const p_bind_handles sample = {.stage = NVN_STAGE_FS, .n = 1, .h = {slot | ((uint64_t)VOLUME_SAMPLER << 20)}};
    out = put(out, OP_BIND_TEX, &sample, sizeof sample);
    const p_draw draw = {NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3, 0, 0};
    out = put(out, OP_DRAW, &draw, sizeof draw);
    const int64_t row_stride = VOLUME_PITCH;
    out = put(out, OP_COPY_STRIDE, &row_stride, sizeof row_stride);
    const p_copy_b2t copy = {.src = (uintptr_t)readback, .tex = target, .r = {0, 0, 0, side, side, 1}};
    return put(out, OP_COPY_T2B, &copy, sizeof copy);
}

static int volume_submit(uint8_t *stream, unsigned reads, unsigned direct) {
    volume_count = volume_cpu_count = 0;
    uint64_t handle = (uintptr_t)stream;
    uint64_t fence = volume_backend->submit(&handle, 1);
    CHECK(fence && volume_backend->fence_wait(fence, UINT64_C(10000000000)), "submit exact volume work");
    CHECK(volume_count == reads && (direct == UINT_MAX || volume_cpu_count == direct),
        "volume read count=%u CPU=%u expected=%u/%u", volume_count, volume_cpu_count, reads, direct);
    return 0;
}

static int volume_pixels(uint8_t *out, unsigned format, unsigned side, unsigned z, unsigned level, unsigned revision) {
    volume_backend->guest_read((uintptr_t)out, VOLUME_BUFFER);
    for (unsigned y = 0; y < side; y++) {
        for (unsigned x = 0; x < side; x++) {
            uint8_t expected[4];
            volume_value(format, x, y, z, level, revision, expected);
            for (unsigned c = 0; c < 4; c++) {
                int actual = out[y * VOLUME_PITCH + x * 4 + c];
                CHECK(abs(actual - expected[c]) <= 1, "volume format=%u mip=%u z=%u revision=%u pixel=%u,%u channel=%u got=%u want=%u",
                    format, level, z, revision, x, y, c, actual, expected[c]);
            }
            checked_volume_pixels++;
        }
        for (unsigned x = side * 4; x < VOLUME_PITCH; x++)
            CHECK(out[y * VOLUME_PITCH + x] == 0xac, "volume readback row padding");
    }
    for (unsigned i = side * VOLUME_PITCH; i < VOLUME_BUFFER; i++) CHECK(out[i] == 0xac, "volume readback guard");
    return 0;
}

static int volume_case(const prog_t *program, tex_t *target, uint8_t *out, unsigned slot, unsigned side,
                        unsigned kind, unsigned format, unsigned z, unsigned level, unsigned revision) {
    memset(out, 0xac, VOLUME_BUFFER);
    volume_backend->guest_written((uintptr_t)out, VOLUME_BUFFER);
    _Alignas(8) uint8_t stream[4096];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    end = volume_draw(end, program, target, side, slot, out);
    put(end, OP_END, NULL, 0);
    if (volume_submit(stream, 1, kind == UINT_MAX ? UINT_MAX : kind == VK_VOLUME_CPU)) return 1;
    CHECK((kind == UINT_MAX || (volume_proof[0].origin.kind == kind && volume_proof[0].origin.owner)) &&
        volume_proof[0].image && volume_proof[0].view, "expected volume kind=%u observed=%u mirrored=%u gpu_owned=%u", kind,
        volume_proof[0].origin.kind, volume_proof[0].origin.mirrored, volume_proof[0].origin.gpu_owned);
    if (!canceled_volume) return volume_pixels(out, format, side, z, level, revision);
    volume_backend->guest_read((uintptr_t)out, VOLUME_BUFFER);
    for (unsigned i = 0; i < VOLUME_BUFFER; i++) CHECK(out[i] == 0xac, "canceled volume modified destination");
    return 0;
}

static int volume_queued(const prog_t *program, tex_t *source, tex_t *target, uint8_t *out, unsigned slot,
                          unsigned level, unsigned layer, unsigned z, unsigned kind) {
    unsigned side = volume_dim(source->d.width, level);
    memset(out, 0xac, 2 * VOLUME_BUFFER);
    volume_backend->guest_written((uintptr_t)out, 2 * VOLUME_BUFFER);
    mutated_volume = source; mutated_level = level; mutated_layer = layer; pending_revision = 1;
    _Alignas(8) uint8_t stream[8192];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    end = volume_draw(end, program, target, side, slot, out);
    end = volume_draw(end, program, target, side, slot, out + VOLUME_BUFFER);
    put(end, OP_END, NULL, 0);
    if (volume_submit(stream, 2, kind == VK_VOLUME_CPU ? 2 : 0)) return 1;
    CHECK(!pending_revision && volume_proof[0].origin.kind == kind && volume_proof[1].origin.kind == kind &&
        volume_proof[0].position.scene == volume_proof[1].position.scene &&
        volume_proof[0].position.ordinal < volume_proof[1].position.ordinal && volume_proof[0].image != volume_proof[1].image &&
        volume_proof[0].view != volume_proof[1].view && volume_proof[0].origin.owner != volume_proof[1].origin.owner &&
        volume_proof[0].origin.input != volume_proof[1].origin.input, "earlier same-address view preserved across replacement");
    if (kind == VK_VOLUME_DERIVED)
        CHECK(volume_proof[0].origin.layer == layer && volume_proof[1].origin.layer == layer, "original flat source layer held");
    if (volume_pixels(out, source->d.format, side, z, level, 0) ||
        volume_pixels(out + VOLUME_BUFFER, source->d.format, side, z, level, 1)) return 1;
    printf("focused-astc-material: volume queued origin=%u scene=%llu layer=%u old=%llu new=%llu\n", kind,
        (unsigned long long)volume_proof[0].position.scene, layer, (unsigned long long)volume_proof[0].origin.owner,
        (unsigned long long)volume_proof[1].origin.owner);
    return 0;
}

static int focused_cpu_sample_probe(const GfxBackend *b, uint8_t *guest) {
    volume_backend = b;
    static uint8_t controls[10][2][0x880], binary[10][2][0x80];
    static char reflection[10][192];
    const GfxShader *vertex = gfx_shader_own(hdr_fullscreen_spv, sizeof hdr_fullscreen_spv / sizeof *hdr_fullscreen_spv,
        "{\"key\":\"volume-sample-vs\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}");
    CHECK(vertex, "volume vertex module");
    prog_t program[10];
    for (unsigned i = 0; i < 10; i++) {
        snprintf(reflection[i], sizeof reflection[i],
            "{\"key\":\"volume-sample-%u\",\"stage\":\"ps\",\"cbufs\":[],\"images\":[],"
            "\"textures\":[{\"binding\":1,\"cbuf_slot\":2,\"handle\":8,\"type\":4}]}", i);
        const GfxShader *fragment = gfx_shader_own(volume_modules[i], volume_words[i], reflection[i]);
        CHECK(fragment, "3D typed fetch %u", i);
        program[i] = (prog_t){.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 2};
        for (uint32_t stage = 0; stage < 2; stage++) {
            unsigned entry = stage ? i : 0;
            uint8_t *control = controls[entry][stage];
            uint32_t size = sizeof binary[entry][stage];
            memcpy(control + 0x704, &size, sizeof size);
            memcpy(control + 0x714, &stage, sizeof stage);
            program[i].sd[stage] = (NVNshaderData){.data = (uintptr_t)binary[entry][stage], .control = control};
            if (stage || !i) vk_exec_probe_shader(control, stage ? fragment : vertex);
        }
    }
    uint8_t *base = guest + 0x900000;
    pool_t cpu = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = base, .game_mem = base, .size = 0x200000};
    CHECK(b->pool_init(&cpu), "CPU-imported texture and transfer pool backing");
    tex_t target, source, flat, native;
    init_tex(&target, &cpu, 0x4000, NVN_FORMAT_RGBA8);
    target.d.width = target.d.height = VOLUME_SIDE;
    nvn_tex_layout(&target.d, &target.L);
    const samp_par nearest = {.minf = NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST, .magf = NVN_MAG_FILTER_NEAREST,
        .ws = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wt = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wr = NVN_WRAP_MODE_CLAMP_TO_EDGE, .lod_max = 4};
    vk_sampler_register(VOLUME_SAMPLER, &nearest);
    init_tex(&source, &cpu, 0x10000, NVN_FORMAT_R11G11B10F);
    source.d.target = NVN_TEXTURE_TARGET_3D;
    source.d.width = source.d.height = source.d.depth = VOLUME_SIDE;
    source.d.levels = 3;
    nvn_tex_layout(&source.d, &source.L);
    CHECK(source.L.layers == 1 && source.L.size > 2048, "tiled 8-cube mip layout");
    memset(source.mem, 0x9d, source.L.size);
    for (unsigned mip = 0; mip < 3; mip++) CHECK(write_tiled_volume(&source, mip, 0, 0), "CPU volume original mip");
    const view_t base_one = {.set_levels = 1, .base_level = 1, .nlevels = 1, .set_target = 1, .target = NVN_TEXTURE_TARGET_3D};
    vk_texture_register(VOLUME_SLOT, &source, NULL);
    vk_texture_register(VOLUME_MIP_SLOT, &source, &base_one);
    uint8_t *out = cpu.mem + 0x1000;
    const unsigned samples[][2] = {{0, 0}, {0, 4}, {0, 7}, {1, 0}, {1, 2}, {1, 3}, {2, 1}};
    for (unsigned i = 0; i < 7; i++) {
        unsigned level = samples[i][0];
        if (volume_case(&program[i], &target, out, VOLUME_SLOT, volume_dim(VOLUME_SIDE, level), VK_VOLUME_CPU,
            source.d.format, samples[i][1], level, 0)) return 1;
        CHECK(volume_cpu[0].depth == 8 && volume_cpu[0].levels == 3 && volume_cpu[0].format == VK_FORMAT_B10G11R11_UFLOAT_PACK32,
            "retained CPU volume recipe and typed view");
    }
    if (volume_queued(&program[7], &source, &target, out, VOLUME_MIP_SLOT, 1, 0, 2, VK_VOLUME_CPU)) return 1;
    VkCpuSampleRead updated = volume_cpu[1];
    CHECK(updated.view_base == 1 && updated.view_levels == 1, "rebased original mip still selected");
    const _Alignas(8) op_hdr empty[2] = {{OP_BEGIN, sizeof(op_hdr)}, {OP_END, sizeof(op_hdr)}};
    if (volume_submit((uint8_t *)empty, 0, 0)) return 1;
    CHECK(focused_cpu_sample_evict(&source, updated.image), "shared pressure detaches CPU volume with original bytes held");
    volume_restores = 0;
    if (volume_case(&program[7], &target, out, VOLUME_MIP_SLOT, 4, VK_VOLUME_CPU, source.d.format, 2, 1, 1)) return 1;
    CHECK(volume_cpu[0].instance != updated.instance && rc_input_equal(&volume_cpu[0].version.input, &updated.version.input) &&
        volume_restores == 1 && rc_input_equal(&volume_restored_input, &updated.version.input),
        "restoration uses original captured bytes old=%llu/%llu current=%llu/%llu path=%u restored=%u/%llu",
        (unsigned long long)updated.instance, (unsigned long long)updated.version.input.payload,
        (unsigned long long)volume_cpu[0].instance, (unsigned long long)volume_cpu[0].version.input.payload,
        volume_cpu[0].material_path, volume_restores, (unsigned long long)volume_restored_input.payload);
    printf("focused-astc-material: volume CPU restore old=%llu new=%llu payload=%llu\n",
        (unsigned long long)updated.instance, (unsigned long long)volume_cpu[0].instance,
        (unsigned long long)updated.version.input.payload);

    tex_t repacked = source;
    repacked.serial = nvn_new_serial();
    repacked.d.pkg_block_h = 0x11;
    nvn_tex_layout(&repacked.d, &repacked.L);
    CHECK(repacked.L.tileD != source.L.tileD, "same-address texture uses a genuinely different original depth tiling");
    b->texture_release(&source);
    memset(repacked.mem, 0xd4, repacked.L.size);
    for (unsigned mip = 0; mip < 3; mip++) CHECK(write_tiled_volume(&repacked, mip, 0, 2), "same-address repacking");
    vk_texture_register(VOLUME_SLOT, &repacked, NULL);
    if (volume_case(&program[2], &target, out, VOLUME_SLOT, 8, UINT_MAX, repacked.d.format, 7, 0, 2)) return 1;
    CHECK(volume_proof[0].origin.serial == repacked.serial &&
        (volume_proof[0].origin.kind != VK_VOLUME_CPU || volume_proof[0].origin.input != updated.version.input.payload),
        "repacked volume did not adopt obsolete original source provenance");
    printf("focused-astc-material: volume original tileD=%u replacement tileD=%u selected_serial=%llu\n",
        source.L.tileD, repacked.L.tileD, (unsigned long long)volume_proof[0].origin.serial);

    init_tex(&flat, &cpu, 0x20000, NVN_FORMAT_RGBA8);
    flat.d.target = NVN_TEXTURE_TARGET_2D_ARRAY;
    flat.d.width = flat.d.height = 4;
    flat.d.depth = flat.d.levels = 2;
    nvn_tex_layout(&flat.d, &flat.L);
    for (unsigned level = 0; level < 2; level++) for (unsigned layer = 0; layer < 2; layer++)
        CHECK(write_tiled_volume(&flat, level, layer, 0), "tiled flat data layer=%u mip=%u", layer, level);
    const view_t flat_layer = {.set_layers = 1, .min_layer = 1, .nlayers = 1};
    vk_texture_register(VOLUME_FLAT_SLOT, &flat, &flat_layer);
    cancel_volume = 1;
    if (volume_case(&program[0], &target, out, VOLUME_FLAT_SLOT, 4, VK_VOLUME_DERIVED, flat.d.format, 1, 0, 0)) return 1;
    CHECK(canceled_volume && !cancel_volume, "flat copy and read canceled before handover");
    uint64_t abandoned = volume_proof[0].origin.owner;
    canceled_volume = 0;
    if (volume_case(&program[0], &target, out, VOLUME_FLAT_SLOT, 4, VK_VOLUME_DERIVED, flat.d.format, 1, 0, 0)) return 1;
    CHECK(volume_proof[0].origin.owner != abandoned, "canceled derived contents were never reused");
    if (volume_queued(&program[3], &flat, &target, out, VOLUME_FLAT_SLOT, 1, 1, 1, VK_VOLUME_DERIVED)) return 1;
    uint64_t previous = volume_proof[1].origin.owner;
    VkImage previous_flat = volume_proof[1].image;
    if (volume_submit((uint8_t *)empty, 0, 0)) return 1;
    uint64_t reclaimed = focused_flat_volume_evict(&flat, previous_flat);
    CHECK(reclaimed, "flat physical residency returned to the shared pressure path");
    if (volume_case(&program[3], &target, out, VOLUME_FLAT_SLOT, 2, VK_VOLUME_DERIVED, flat.d.format, 1, 1, 1)) return 1;
    CHECK(volume_proof[0].origin.owner != previous && volume_proof[0].origin.layer == 1, "fresh actual copy after pressure");
    printf("focused-astc-material: volume flat canceled=%llu reclaimed=%llu rebuilt=%llu\n", (unsigned long long)abandoned,
        (unsigned long long)reclaimed, (unsigned long long)volume_proof[0].origin.owner);

    init_tex(&native, &cpu, 0x60000, NVN_FORMAT_RGBA8SN);
    native.d.target = NVN_TEXTURE_TARGET_3D;
    native.d.width = native.d.height = native.d.depth = 32;
    nvn_tex_layout(&native.d, &native.L);
    memset(native.mem, 0xa5, native.L.size);
    b->guest_written((uintptr_t)native.mem, native.L.size);
    vk_texture_register(VOLUME_GPU_SLOT, &native, NULL);
    uint32_t *linear = (uint32_t *)(cpu.mem + 0x30000);
    for (unsigned z = 0; z < 32; z++) for (unsigned y = 0; y < 32; y++) for (unsigned x = 0; x < 32; x++) {
        uint8_t decoded[4];
        linear[(z * 32 + y) * 32 + x] = volume_value(native.d.format, x, y, z, 0, 0, decoded);
    }
    b->guest_written((uintptr_t)linear, 131072);
    _Alignas(8) uint8_t stream[8192];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    const int64_t tight = 0;
    end = put(end, OP_COPY_STRIDE, &tight, sizeof tight);
    const p_copy_b2t initialize = {.src = (uintptr_t)linear, .tex = &native, .r = {0, 0, 0, 32, 32, 32}};
    end = put(end, OP_COPY_B2T, &initialize, sizeof initialize);
    memset(out, 0xac, 3 * VOLUME_BUFFER);
    b->guest_written((uintptr_t)out, 3 * VOLUME_BUFFER);
    end = volume_draw(end, &program[0], &target, 8, VOLUME_GPU_SLOT, out);
    end = volume_draw(end, &program[8], &target, 8, VOLUME_GPU_SLOT, out + VOLUME_BUFFER);
    end = volume_draw(end, &program[9], &target, 8, VOLUME_GPU_SLOT, out + 2 * VOLUME_BUFFER);
    put(end, OP_END, NULL, 0);
    if (volume_submit(stream, 3, 0)) return 1;
    for (unsigned i = 0; i < 3; i++) {
        CHECK(volume_proof[i].origin.kind == VK_VOLUME_NATIVE && volume_proof[i].origin.owner && volume_proof[i].origin.writer &&
            volume_proof[i].origin.mirrored && volume_proof[i].origin.gpu_owned &&
            volume_proof[i].origin.revision && volume_proof[i].origin.nvn_format == NVN_FORMAT_RGBA8SN,
            "B2T native volume sampled without CPU source reinterpretation, origin=%u", volume_proof[i].origin.kind);
        if (volume_pixels(out + i * VOLUME_BUFFER, native.d.format, 8, i == 0 ? 0 : i == 1 ? 16 : 31, 0, 0)) return 1;
    }
    printf("focused-astc-material: volume GPU B2T bytes=131072 origin=%u owner=%llu\n", volume_proof[0].origin.kind,
        (unsigned long long)volume_proof[0].origin.owner);
    b->finish();
    b->texture_release(&native);
    b->texture_release(&flat);
    b->texture_release(&repacked);
    b->texture_release(&target);
    b->pool_fini(&cpu);
    printf("focused-astc-material: volume fixture passed pixels=%u\n", checked_volume_pixels);
    return 0;
}
