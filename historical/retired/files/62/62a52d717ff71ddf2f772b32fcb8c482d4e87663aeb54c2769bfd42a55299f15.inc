#include "hdr_fullscreen_spv.h"
#include "focused_mip_probe_spv.h"
#include "nvn_texture_pool_publication.h"
#include "nvn_sampler_publication.h"
#include "resource_core_vma.h"
#include "tex.h"
#include "texture_resource.h"
#include "vk_cpu_sample.h"
#include "vk_texture_table.h"

void nvnp_nvnTexturePoolInitialize(Cpu *);
void nvnp_nvnTexturePoolRegisterTexture(Cpu *);
void nvnp_nvnTexturePoolFinalize(Cpu *);
void nvnp_nvnSamplerPoolInitialize(Cpu *);
void nvnp_nvnSamplerPoolRegisterSampler(Cpu *);
void nvnp_nvnSamplerPoolFinalize(Cpu *);
void vk_exec_probe_shader(const uint8_t *, const GfxShader *);
VkImage focused_named_member(uint32_t, VkImageView *);
void focused_named_force_refresh(void);

enum { NAMED_LEFT = 17, NAMED_RIGHT = 18, NAMED_SAMPLER = 3, NAMED_SIDE = 32 };

static void named_register(dpool_t *texture_pool, unsigned cell, const tex_t *texture) {
    Cpu c = {.x = {(uintptr_t)texture_pool, cell, (uintptr_t)texture}};
    nvnp_nvnTexturePoolRegisterTexture(&c);
}

static int named_draw(const GfxBackend *b, const prog_t *prog, tex_t *target,
                      const dpool_t *texture_pool, const dpool_t *sampler_pool, uint32_t *pixels) {
    _Alignas(8) uint8_t stream[4096];
    const size_t bytes = NAMED_SIDE * NAMED_SIDE * sizeof *pixels;
    uint8_t *result = target->pool->mem + 0x7000;
    memset(result, 0xab, bytes);
    b->guest_written((uintptr_t)result, bytes);
    uint8_t *out = put(stream, OP_BEGIN, NULL, 0);
    const dpool_t *token = nvn_texture_pool_publication_record(texture_pool);
    const NvnTexturePoolIdentity id = nvn_texture_pool_publication_identity(token);
    CHECK(token && id.incarnation, "named descriptor pool in actual command stream");
    const p_set_pool set_texture = {.pool = token};
    out = put(out, OP_SET_TEX_POOL, &set_texture, sizeof set_texture);
    const dpool_t *sampler_token = nvn_sampler_publication_record(sampler_pool);
    CHECK(nvn_sampler_publication_token(sampler_token), "named sampler pool in actual command stream");
    const p_set_pool set_sampler = {.pool = sampler_token};
    out = put(out, OP_SET_SAMP_POOL, &set_sampler, sizeof set_sampler);
    const p_set_rt rt = {.n = 1, .color = {target}};
    out = put(out, OP_SET_RT, &rt, sizeof rt);
    const p_clear_color clear = {0, 0xf, {0, 1, 0, 1}};
    out = put(out, OP_CLEAR_COLOR, &clear, sizeof clear);
    p_viewports viewport = {.n = 1};
    viewport.v[0][2] = viewport.v[0][3] = NAMED_SIDE;
    viewport.v[0][5] = 1.0f;
    out = put(out, OP_VIEWPORTS, &viewport, sizeof viewport);
    const p_scissor scissor = {0, 0, NAMED_SIDE, NAMED_SIDE};
    out = put(out, OP_SCISSOR, &scissor, sizeof scissor);
    const p_bind_program bind = {prog, 3};
    out = put(out, OP_BIND_PROGRAM, &bind, sizeof bind);
    const p_draw draw = {NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3, 0, 0};
    out = put(out, OP_DRAW, &draw, sizeof draw);
    const int64_t tight = 0;
    out = put(out, OP_COPY_STRIDE, &tight, sizeof tight);
    const p_copy_b2t copy = {.src = (uintptr_t)result, .tex = target, .r = {0, 0, 0, NAMED_SIDE, NAMED_SIDE, 1}};
    out = put(out, OP_COPY_T2B, &copy, sizeof copy);
    put(out, OP_END, NULL, 0);
    uint64_t handle = (uintptr_t)stream;
    uint64_t fence = b->submit(&handle, 1);
    CHECK(fence && b->fence_wait(fence, UINT64_C(10000000000)), "actual named draw completed");
    b->guest_read((uintptr_t)result, bytes);
    memcpy(pixels, result, bytes);
    return 0;
}

static int named_color(const uint32_t *pixels, uint32_t left, uint32_t right) {
    for (unsigned i = 0; i < NAMED_SIDE * NAMED_SIDE; i++) {
        const uint32_t expected = i % NAMED_SIDE < NAMED_SIDE / 2 ? left : right;
        CHECK(pixels[i] == expected, "real pooled numeric pixel %u got=%08x expected=%08x", i, pixels[i], expected);
    }
    return 0;
}

typedef struct {
    VkImage image;
    VkImageView view;
    uint64_t registration, material, native, scene, part;
    unsigned set;
} NamedHeldRead;

static const GfxBackend *held_backend;
static dpool_t *held_pool;
static tex_t *held_old, *held_replacement;
static NamedHeldRead planned[2], issued[4];
static unsigned plans, issues, retired_part, forks;
static int cancel_next, native_fallback;
static uint64_t capture_refusals;
static const uint32_t stable_color = 0xff315227, earlier_color = 0xff214569, later_color = 0xff765432;

uint64_t focused_named_held_material(const VkTextureTableViewHold *, uint64_t *native);
unsigned focused_named_set_users(unsigned);

void focused_named_source(unsigned cell, uint64_t refused, unsigned ordinary) {
    if (cell != NAMED_RIGHT) return;
    capture_refusals = refused;
    printf("focused-astc-material: named-source cell=%u ordinary=%u snapshot_refused=%llu\n",
           cell, ordinary, (unsigned long long)refused);
}

int focused_conversion_finish_recording(int recorded) {
    if (!cancel_next || !recorded) return recorded;
    cancel_next = 0;
    retired_part = (unsigned)recorded;
    return 0;
}

void focused_cpu_sample_before_issue(const VkCpuSampleRead *unused) { (void)unused; }

static int fill_held_source(const GfxBackend *b, const tex_t *texture, uint32_t color) {
    const size_t count = (size_t)texture->d.width * texture->d.height;
    uint32_t *pixels = malloc(count * sizeof *pixels);
    if (!pixels) return 0;
    for (size_t i = 0; i < count; i++) pixels[i] = color;
    int ok = !nvn_swizzle(&texture->d, 0, 0, pixels, texture->d.width * 4, texture->mem);
    free(pixels);
    if (ok) b->guest_written((uintptr_t)texture->mem, texture->L.size);
    return ok;
}

void focused_named_before_install(uint32_t cell, uint64_t registration, VkImage image, VkImageView view,
                                   const VkTextureTableViewHold *hold) {
    if (cell != NAMED_RIGHT || plans == (native_fallback ? 1 : 2) || !held_old || !image || !view) return;
    uint64_t native = 0;
    const uint64_t material = focused_named_held_material(hold, &native);
    if (!registration || !native || (native_fallback ? material || !capture_refusals : !material))
        rt_fatal("named hold: wrong original ownership material=%llu native=%llu snapshot_refused=%llu",
            (unsigned long long)material, (unsigned long long)native, (unsigned long long)capture_refusals);
    planned[plans++] = (NamedHeldRead){.image = image, .view = view, .registration = registration,
                                      .material = material, .native = native};
    if (native_fallback || plans != 1) return;
    held_backend->texture_release(held_old);
    if (!fill_held_source(held_backend, held_replacement, later_color))
        rt_fatal("named hold: could not write the replacement's authored bytes");
    named_register(held_pool, NAMED_RIGHT, held_replacement);
}

void focused_named_bound(uint64_t scene, uint64_t part, unsigned set, VkImage image, VkImageView view,
                         uint64_t material, uint64_t native) {
    if (issues == 4 || !scene || !part || !image || !view || (native_fallback ? material || !native : !material || native))
        rt_fatal("named hold: actual set did not bind one exact retained image/material use");
    issued[issues++] = (NamedHeldRead){.image = image, .view = view, .material = material,
        .native = native, .scene = scene, .part = part, .set = set};
}

void focused_named_material_fork(uint32_t entry, VkImage image, uint64_t material) {
    if (entry != VK_POOL_TEX * 2 + NAMED_RIGHT) return;
    for (unsigned i = 0; i < plans; i++) {
        if (planned[i].image != image) continue;
        if (material != planned[i].material) rt_fatal("named hold: actual set forked a different material use");
        forks |= 1u << i;
        return;
    }
    rt_fatal("named hold: actual set forked an unplanned material use");
}

static int read_is_planned(NamedHeldRead actual, NamedHeldRead expected) {
    return actual.image == expected.image && actual.view == expected.view && actual.material == expected.material &&
        (!native_fallback || actual.native == expected.native);
}

static int focused_cpu_sample_probe(const GfxBackend *b, uint8_t *guest) {
    native_fallback = getenv("NX2NAVI_NAMED_HELD_FALLBACK") != NULL;
    const GfxShader *vs = gfx_shader_own(hdr_fullscreen_spv, sizeof hdr_fullscreen_spv / sizeof *hdr_fullscreen_spv,
        "{\"key\":\"named-held-vs\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}");
    const GfxShader *fs = gfx_shader_own(pool_restore_probe_spv, sizeof pool_restore_probe_spv / sizeof *pool_restore_probe_spv,
        "{\"key\":\"named-held-fs\",\"stage\":\"ps\",\"cbufs\":[],\"sbufs\":[],\"images\":[],\"textures\":["
        "{\"binding\":1,\"type\":3,\"array\":32768,\"pool\":1,\"separate\":true},"
        "{\"binding\":2,\"array\":4096,\"pool\":2,\"separate\":true}]}");
    CHECK(vs && fs, "owned dynamic named-table shader pair");
    static uint8_t control[2][0x880], binary[2][0x80];
    prog_t program = {.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 2};
    for (uint32_t stage = 0; stage < 2; stage++) {
        const uint32_t size = sizeof binary[stage];
        memcpy(control[stage] + 0x704, &size, sizeof size);
        memcpy(control[stage] + 0x714, &stage, sizeof stage);
        program.sd[stage] = (NVNshaderData){.data = (uintptr_t)binary[stage], .control = control[stage]};
        vk_exec_probe_shader(control[stage], stage ? fs : vs);
    }
    uint8_t *base = guest + 0x900000;
    pool_t backing = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = base, .game_mem = base, .size = 0x500000};
    CHECK(b->pool_init(&backing), "named held source and output backing");
    dpool_t texture_pool = {0}, sampler_pool = {0};
    Cpu tc = {.x = {(uintptr_t)&texture_pool, (uintptr_t)&backing, 0x400000, 64}};
    Cpu sc = {.x = {(uintptr_t)&sampler_pool, (uintptr_t)&backing, 0x410000, 32}};
    nvnp_nvnTexturePoolInitialize(&tc);
    nvnp_nvnSamplerPoolInitialize(&sc);
    CHECK(tc.x[0] && sc.x[0], "actual authored descriptor pools");
    samp_t sampler = {.p = {.minf = NVN_MIN_FILTER_NEAREST, .magf = NVN_MAG_FILTER_NEAREST,
        .ws = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wt = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wr = NVN_WRAP_MODE_CLAMP_TO_EDGE,
        .lod_max = 1}};
    sc = (Cpu){.x = {(uintptr_t)&sampler_pool, NAMED_SAMPLER, (uintptr_t)&sampler}};
    nvnp_nvnSamplerPoolRegisterSampler(&sc);
    tex_t left, old, replacement, output;
    init_tex(&left, &backing, 0x10000, NVN_FORMAT_RGBA8);
    init_tex(&old, &backing, 0x40000, NVN_FORMAT_RGBA8);
    init_tex(&output, &backing, 0x2000, NVN_FORMAT_RGBA8);
    left.d.width = left.d.height = output.d.width = output.d.height = NAMED_SIDE;
    old.d.width = old.d.height = 512;
    old.serial = nvn_new_serial();
    nvn_tex_layout(&left.d, &left.L);
    nvn_tex_layout(&old.d, &old.L);
    nvn_tex_layout(&output.d, &output.L);
    replacement = old;
    replacement.serial = nvn_new_serial();
    replacement.d.pkg_block_h = 2;
    nvn_tex_layout(&replacement.d, &replacement.L);
    CHECK(fill_held_source(b, &left, stable_color) && fill_held_source(b, &old, earlier_color), "exact original tiled inputs");
    named_register(&texture_pool, NAMED_LEFT, &left);
    named_register(&texture_pool, NAMED_RIGHT, &old);
    held_backend = b;
    held_pool = &texture_pool;
    held_old = &old;
    held_replacement = &replacement;
    uint32_t pixels[NAMED_SIDE * NAMED_SIDE];
    if (named_draw(b, &program, &output, &texture_pool, &sampler_pool, pixels) || named_color(pixels, stable_color, earlier_color)) return 1;
    CHECK(plans == 1 && issues == 1 && forks == (native_fallback ? 0 : 1) && read_is_planned(issued[0], planned[0]),
          "actual first binding retained the exact earlier image, view and material through live replacement");
    if (native_fallback) {
        if (named_draw(b, &program, &output, &texture_pool, &sampler_pool, pixels) || named_color(pixels, stable_color, earlier_color)) return 1;
        CHECK(issues == 2 && read_is_planned(issued[1], planned[0]), "repeat uses the same named native-only image/view/hold");
        printf("focused-astc-material: named-native-fallback fixture passed pixels=%u original_parts=%llu,%llu\n",
               2 * NAMED_SIDE * NAMED_SIDE, (unsigned long long)issued[0].part, (unsigned long long)issued[1].part);
        goto finish;
    }
    if (named_draw(b, &program, &output, &texture_pool, &sampler_pool, pixels) || named_color(pixels, stable_color, later_color)) return 1;
    CHECK(plans == 2 && issues == 2 && forks == 3 && read_is_planned(issued[1], planned[1]) &&
          planned[0].image != planned[1].image && planned[0].view != planned[1].view &&
          planned[0].material != planned[1].material && planned[0].registration != planned[1].registration,
          "later actual binding got a distinct physical source, material and authored registration at the same address");
    cancel_next = 1;
    if (named_draw(b, &program, &output, &texture_pool, &sampler_pool, pixels)) return 1;
    CHECK(!cancel_next && retired_part && issues == 3 && !focused_named_set_users(issued[2].set), "canceled named part released its actual set lease");
    for (unsigned i = 0; i < NAMED_SIDE * NAMED_SIDE; i++) CHECK(pixels[i] == 0xabababab, "unhanded named result guard %u", i);
    if (named_draw(b, &program, &output, &texture_pool, &sampler_pool, pixels) || named_color(pixels, stable_color, later_color)) return 1;
    CHECK(issues == 4 && read_is_planned(issued[3], planned[1]), "a later handed use retains the replacement exact material");
    printf("focused-astc-material: named-held registration=%llu->%llu material=%llu->%llu original_parts=%llu,%llu cancel_part=%llu\n",
        (unsigned long long)planned[0].registration, (unsigned long long)planned[1].registration,
        (unsigned long long)planned[0].material, (unsigned long long)planned[1].material,
        (unsigned long long)issued[0].part, (unsigned long long)issued[1].part, (unsigned long long)issued[2].part);
finish:
    tc = (Cpu){.x = {(uintptr_t)&texture_pool}};
    sc = (Cpu){.x = {(uintptr_t)&sampler_pool}};
    nvnp_nvnTexturePoolFinalize(&tc);
    nvnp_nvnSamplerPoolFinalize(&sc);
    b->texture_release(&left);
    b->texture_release(native_fallback ? &old : &replacement);
    b->texture_release(&output);
    b->pool_fini(&backing);
    if (!native_fallback) printf("focused-astc-material: named-held fixture passed pixels=%u\n", 4 * NAMED_SIDE * NAMED_SIDE);
    return 0;
}
