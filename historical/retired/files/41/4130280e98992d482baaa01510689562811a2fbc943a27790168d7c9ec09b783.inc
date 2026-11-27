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
static struct {
    uint64_t cap;
    uint32_t heap;
    unsigned attempts, refusals;
    uint64_t registration, ready_registration;
    VkImage ready_image;
} named_fixture;

void focused_named_sample_limit(RcBudgetSample *sample) {
    if (!named_fixture.cap) return;
    uint32_t d = RC_BUDGET_GPU_FIRST + named_fixture.heap;
    uint64_t used = sample->total.amount[d] - sample->free.amount[d];
    sample->total.amount[d] = named_fixture.cap;
    sample->free.amount[d] = used < named_fixture.cap ? named_fixture.cap - used : 0;
}

int focused_named_dedicated(void) { return named_fixture.cap != 0; }

void focused_named_outcome(uint32_t cell, const VkTextureTableSample *sample, uint8_t reason, int kind) {
    if (cell != NAMED_RIGHT || kind >= 0 || !sample->registration) return;
    if (reason == VK_TEXTURE_TABLE_CAPACITY && sample->admission) {
        if (sample->admission != RC_ADMISSION_REFUSED || !sample->registration)
            rt_fatal("named capacity fixture did not observe the actual shared allowance decision");
        named_fixture.attempts++;
        named_fixture.registration = sample->registration;
        named_fixture.refusals++;
    }
    if (reason == VK_TEXTURE_TABLE_MATERIAL && sample->sample.image && sample->sample.image->image != named_fixture.ready_image) {
        named_fixture.attempts++;
        named_fixture.ready_registration = sample->registration;
        named_fixture.ready_image = sample->sample.image->image;
    }
}

int focused_conversion_finish_recording(int recorded) { return recorded; }
void focused_cpu_sample_before_issue(const VkCpuSampleRead *unused) { (void)unused; }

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

static int focused_cpu_sample_probe(const GfxBackend *b, uint8_t *guest) {
    const GfxShader *vs = gfx_shader_own(hdr_fullscreen_spv, sizeof hdr_fullscreen_spv / sizeof *hdr_fullscreen_spv,
        "{\"key\":\"named-admission-vs\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}");
    const GfxShader *fs = gfx_shader_own(pool_restore_probe_spv, sizeof pool_restore_probe_spv / sizeof *pool_restore_probe_spv,
        "{\"key\":\"named-admission-fs\",\"stage\":\"ps\",\"cbufs\":[],\"sbufs\":[],\"images\":[],\"textures\":["
        "{\"binding\":1,\"type\":3,\"array\":32768,\"pool\":1,\"separate\":true},"
        "{\"binding\":2,\"array\":4096,\"pool\":2,\"separate\":true}]}");
    CHECK(vs && fs, "owned dynamic named-table fragment module");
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
    CHECK(b->pool_init(&backing), "named source and output pool backing");
    dpool_t texture_pool = {0}, sampler_pool = {0};
    Cpu tc = {.x = {(uintptr_t)&texture_pool, (uintptr_t)&backing, 0x400000, 64}};
    Cpu sc = {.x = {(uintptr_t)&sampler_pool, (uintptr_t)&backing, 0x410000, 32}};
    nvnp_nvnTexturePoolInitialize(&tc);
    nvnp_nvnSamplerPoolInitialize(&sc);
    CHECK(tc.x[0] && sc.x[0], "real named NVN texture and sampler pools");
    samp_t sampler = {.p = {.minf = NVN_MIN_FILTER_NEAREST, .magf = NVN_MAG_FILTER_NEAREST,
        .ws = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wt = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wr = NVN_WRAP_MODE_CLAMP_TO_EDGE,
        .lod_max = 1}};
    sc = (Cpu){.x = {(uintptr_t)&sampler_pool, NAMED_SAMPLER, (uintptr_t)&sampler}};
    nvnp_nvnSamplerPoolRegisterSampler(&sc);
    tex_t left, right, output;
    init_tex(&left, &backing, 0x10000, NVN_FORMAT_RGBA8);
    init_tex(&right, &backing, 0x40000, NVN_FORMAT_RGBA8);
    init_tex(&output, &backing, 0x2000, NVN_FORMAT_RGBA8);
    left.d.width = left.d.height = output.d.width = output.d.height = NAMED_SIDE;
    right.d.width = right.d.height = 512;
    nvn_tex_layout(&left.d, &left.L);
    nvn_tex_layout(&right.d, &right.L);
    nvn_tex_layout(&output.d, &output.L);
    const uint32_t colors[] = {0xff285010, 0xff705020};
    tex_t *sources[] = {&left, &right};
    for (unsigned i = 0; i < 2; i++) {
        tex_t *t = sources[i];
        t->d.swizzle_r = 2, t->d.swizzle_g = 3, t->d.swizzle_b = 4, t->d.swizzle_a = 5;
        size_t count = (size_t)t->d.width * t->d.height;
        uint32_t *raw = malloc(count * 4);
        CHECK(raw, "fixture generated texels");
        for (size_t j = 0; j < count; j++) raw[j] = colors[i];
        CHECK(!nvn_swizzle(&t->d, 0, 0, raw, t->d.width * 4, t->mem), "fixture tiled source %u", i);
        free(raw);
        b->guest_written((uintptr_t)t->mem, t->L.size);
    }
    named_register(&texture_pool, NAMED_LEFT, &left);
    uint32_t pixels[NAMED_SIDE * NAMED_SIDE];
    if (named_draw(b, &program, &output, &texture_pool, &sampler_pool, pixels)) return 1;
    uint32_t empty = pixels[NAMED_SIDE - 1];
    CHECK(empty != colors[0] && empty != colors[1], "typed unregistered view distinct from both fixture colors");
    if (named_color(pixels, colors[0], empty)) {
        const NVNcopyRegion full = {0, 0, 0, NAMED_SIDE, NAMED_SIDE, 1};
        unsigned paint = 0;
        for (unsigned i = 0; i < NAMED_SIDE * NAMED_SIDE; i++) paint += pixels[i] == colors[0];
        uint32_t first = pixels[0], last = pixels[NAMED_SIDE * NAMED_SIDE - 1];
        int native = vk_texture_read_image(&left, NULL, &full, (uint8_t *)pixels, NAMED_SIDE * 4, sizeof pixels);
        printf("named admission: produced first=%08x last=%08x expected_count=%u source image=%08x ok=%d default=%08x\n",
               first, last, paint, pixels[0], native, empty);
        return 1;
    }
    VkImageView original_view;
    VkImage original_left = focused_named_member(NAMED_LEFT, &original_view);
    CHECK(original_left && original_view, "actual outgoing named set holds the ready left image");

    VkCtx *ctx = vk_ctx();
    VkBuffer competitor = VK_NULL_HANDLE;
    VmaAllocation memory = NULL;
    const VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = 32u << 20, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    const VmaAllocationCreateInfo placement = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT, .requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT};
    VmaAllocationInfo measured;
    CHECK(resource_core_vma_create_buffer(&(RcVmaRequest){.producer = RC_BUDGET_BUFFER, .required = 1}, ctx->vma,
        &buffer, &placement, &competitor, &memory, &measured, NULL) == VK_SUCCESS, "real competing Vulkan allocation");
    VkPhysicalDeviceMemoryProperties memory_types;
    vkGetPhysicalDeviceMemoryProperties(ctx->phys, &memory_types);
    named_fixture.heap = memory_types.memoryTypes[measured.memoryType].heapIndex;
    RcBudgetSnapshot actual;
    focused_named_force_refresh();
    resource_core_budget_snapshot(&actual);
    uint32_t heap = RC_BUDGET_GPU_FIRST + named_fixture.heap;
    uint64_t used = actual.sample.total.amount[heap] - actual.sample.free.amount[heap];
    const uint64_t mib = UINT64_C(1) << 20;
    uint64_t cap = used + 128 * mib;
    for (unsigned i = 0; i < 12; i++) {
        uint64_t margin = cap / 16;
        if (margin < 128*mib) margin = 128*mib;
        if (margin > 1024*mib) margin = 1024*mib;
        cap = used + margin;
    }
    named_fixture.cap = cap;
    focused_named_force_refresh();
    RcBudgetSnapshot limited;
    resource_core_budget_snapshot(&limited);
    CHECK((limited.sample.known_mask & (1u << heap)) && limited.optional_available.amount[heap] == 0,
        "shared optional room on the selected heap reached zero, room=%llu heap=%u",
        (unsigned long long)limited.optional_available.amount[heap], named_fixture.heap);
    named_register(&texture_pool, NAMED_RIGHT, &right);
    if (named_draw(b, &program, &output, &texture_pool, &sampler_pool, pixels) || named_color(pixels, colors[0], empty) ||
        named_fixture.refusals != 1 || named_fixture.ready_image) {
        resource_core_vma_destroy_buffer(ctx->vma, competitor, memory);
        CHECK(0, "cold right cell received exact shared refusal actual=%u attempts=%u",
              named_fixture.refusals, named_fixture.attempts);
    }
    const unsigned attempts = named_fixture.attempts;
    for (unsigned again = 0; again < 4; again++) {
        if (named_draw(b, &program, &output, &texture_pool, &sampler_pool, pixels) || named_color(pixels, colors[0], empty)) return 1;
        VkImageView current_view;
        VkImage current_left = focused_named_member(NAMED_LEFT, &current_view);
        CHECK(current_left == original_left && current_view == original_view && named_fixture.attempts == attempts,
              "ready view continues to draw without cold admission retry storm: original_view=%d attempts=%u expected=%u",
              current_left == original_left && current_view == original_view, named_fixture.attempts, attempts);
    }
    resource_core_vma_destroy_buffer(ctx->vma, competitor, memory);
    focused_named_force_refresh();
    RcBudgetSnapshot freed;
    resource_core_budget_snapshot(&freed);
    CHECK(freed.optional_available.amount[heap] >= right.L.size,
        "actual budget sample credits freed Vulkan allocation room=%llu expected=%llu",
        (unsigned long long)freed.optional_available.amount[heap], (unsigned long long)right.L.size);
    __atomic_fetch_add(&gfx_counters.frames, 1, __ATOMIC_RELAXED);
    if (named_draw(b, &program, &output, &texture_pool, &sampler_pool, pixels) || named_color(pixels, colors[0], colors[1])) return 1;
    CHECK(named_fixture.ready_image && named_fixture.ready_registration == named_fixture.registration &&
        named_fixture.attempts == attempts + 1, "same cold registration materialized after actual capacity retirement");
    VkImageView restored_view;
    VkImage recovered = focused_named_member(NAMED_RIGHT, &restored_view);
    if (named_draw(b, &program, &output, &texture_pool, &sampler_pool, pixels) || named_color(pixels, colors[0], colors[1])) return 1;
    VkImageView final_view;
    CHECK(recovered == named_fixture.ready_image && recovered == focused_named_member(NAMED_RIGHT, &final_view) &&
        final_view == restored_view && named_fixture.attempts == attempts + 1, "stable recovered named read");
    named_fixture.cap = 0;
    focused_named_force_refresh();
    printf("focused-astc-material: named admission competitor=%llu actual_refusals=%u registration=%llu "
        "attempts=%u reused_left=1 retry_recovered=1 optional_room_before=%llu optional_room_after=%llu\n",
        (unsigned long long)measured.size, named_fixture.refusals, (unsigned long long)named_fixture.registration,
        named_fixture.attempts, (unsigned long long)limited.optional_available.amount[heap],
        (unsigned long long)freed.optional_available.amount[heap]);
    tc = (Cpu){.x = {(uintptr_t)&texture_pool}};
    sc = (Cpu){.x = {(uintptr_t)&sampler_pool}};
    nvnp_nvnTexturePoolFinalize(&tc);
    nvnp_nvnSamplerPoolFinalize(&sc);
    b->texture_release(&left);
    b->texture_release(&right);
    b->texture_release(&output);
    b->pool_fini(&backing);
    printf("focused-astc-material: named admission fixture passed pixels=%u\n", 8 * NAMED_SIDE * NAMED_SIDE);
    return 0;
}
