// Both dispatches are recorded into one original command buffer. Re-register only cell 17 before
// the second descriptor selection, while the first dispatch still owns its earlier set.
#include "focused_unnamed_pool_spv.h"
#include "tex.h"

void vk_exec_probe_shader(const uint8_t *, const GfxShader *);

enum { FOCUS_LEFT = 17, FOCUS_RIGHT = 18, FOCUS_SAMPLER = 3 };
static uint64_t focus_program;
static const GfxBackend *focus_backend;
static const tex_t *focus_replacement;
static dpool_t focus_pool;
static unsigned focus_cuts, focus_handed;

void nvnp_nvnTexturePoolInitialize(Cpu *);
void nvnp_nvnTexturePoolRegisterTexture(Cpu *);
void nvnp_nvnTexturePoolFinalize(Cpu *);
#include "nvn_texture_pool_publication.h"

static void focus_register(unsigned cell, const tex_t *texture) {
    Cpu cpu = {0};
    cpu.x[0] = (uintptr_t)&focus_pool;
    cpu.x[1] = cell;
    cpu.x[2] = (uintptr_t)texture;
    nvnp_nvnTexturePoolRegisterTexture(&cpu);
}

int focused_named_pressure(uint64_t program, uint32_t opcode) {
    return focus_program && program == focus_program && opcode == OP_DISPATCH_IND && ++focus_cuts == 2;
}

void focused_named_handoff(uint64_t program, uint64_t point) {
    if (!focus_program || program != focus_program || focus_handed++) return;
    uint32_t blue[32 * 32];
    for (unsigned i = 0; i < sizeof blue / sizeof blue[0]; i++) blue[i] = 0xffff0000;
    if (nvn_swizzle(&focus_replacement->d, 0, 0, blue, 32 * 4, focus_replacement->mem))
        rt_fatal("probe-vkexec: replacing historical guest bytes failed");
    focus_backend->guest_written((uintptr_t)focus_replacement->mem, focus_replacement->L.size);
    focus_register(FOCUS_LEFT, focus_replacement);
    rt_log("probe-vkexec: historical cell reused after queue point=%llu", (unsigned long long)point);
}

static int focused_unnamed_pool_test(const GfxBackend *backend, uint8_t *guest) {
    enum { SIDE = 32, COMPUTE = 5, SAMPLES = 32 };
    const char reflect[] = "{\"key\":\"focus-unnamed-pool\",\"stage\":\"cs\",\"cbufs\":[],\"images\":[],"
        "\"sbufs\":[{\"binding\":3,\"slot\":0,\"cb_slot\":0,\"cb_offset\":196,\"flags\":1}],\"textures\":["
        "{\"binding\":1,\"type\":3,\"array\":32768,\"pool\":1,\"separate\":true},"
        "{\"binding\":2,\"array\":4096,\"pool\":2,\"separate\":true}]}";
    const GfxShader *shader = gfx_shader_own(pool_dispatch_probe_spv, sizeof pool_dispatch_probe_spv /
                                           sizeof *pool_dispatch_probe_spv, reflect);
    CHECK(shader, "pooled mutation shader");
    uint8_t control[0x880] = {0}, code[0x80] = {0};
    const uint32_t stage = COMPUTE, size = sizeof code;
    memcpy(control + 0x704, &size, sizeof size);
    memcpy(control + 0x714, &stage, sizeof stage);
    prog_t program = {.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 1};
    program.sd[0] = (NVNshaderData){.data = (uintptr_t)code, .control = control};
    vk_exec_probe_shader(control, shader);

    pool_t pool = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0xC00000,
                   .size = 0x100000, .game_mem = guest + 0xC00000};
    CHECK(backend->pool_init(&pool), "imported fixture backing");
    tex_t textures[3];
    const uint32_t rgba[3] = {0xff0000ff, 0xff00ff00, 0xffff0000};
    uint32_t texels[SIDE * SIDE];
    for (unsigned i = 0; i < 2; i++) {
        init_tex(&textures[i], &pool, i * 0x10000, NVN_FORMAT_RGBA8);
        textures[i].serial = nvn_new_serial();
        textures[i].d.width = textures[i].d.height = SIDE;
        nvn_tex_layout(&textures[i].d, &textures[i].L);
        for (unsigned j = 0; j < SIDE * SIDE; j++) texels[j] = rgba[i];
        CHECK(!nvn_swizzle(&textures[i].d, 0, 0, texels, SIDE * 4, textures[i].mem), "fixture input %u", i);
        backend->guest_written((uintptr_t)textures[i].mem, textures[i].L.size);
        const VkTexImage *native = vk_texture_get(&textures[i]);
        CHECK(native && native->image, "fixture resident texture %u", i);
    }
    vk_upload_flush(1);
    textures[2] = textures[0];
    textures[2].serial = nvn_new_serial();
    Cpu cpu = {0};
    cpu.x[0] = (uintptr_t)&focus_pool;
    cpu.x[1] = (uintptr_t)&pool;
    cpu.x[3] = 32;
    nvnp_nvnTexturePoolInitialize(&cpu);
    CHECK(cpu.x[0], "open named fixture texture pool");
    const dpool_t *token = nvn_texture_pool_publication_record(&focus_pool);
    CHECK(nvn_texture_pool_publication_token(token), "record actual authored pool incarnation");
    focus_register(FOCUS_LEFT, &textures[0]);
    focus_register(FOCUS_RIGHT, &textures[1]);
    const samp_par sampler = {.minf = NVN_MIN_FILTER_NEAREST, .magf = NVN_MAG_FILTER_NEAREST,
        .ws = NVN_WRAP_MODE_REPEAT, .wt = NVN_WRAP_MODE_REPEAT, .wr = NVN_WRAP_MODE_REPEAT, .lod_max = 1};
    vk_sampler_register(FOCUS_SAMPLER, &sampler);
    uint8_t *groups = pool.mem + 0x30000;
    memcpy(groups, &(VkDispatchIndirectCommand){2, 1, 1}, sizeof(VkDispatchIndirectCommand));
    backend->guest_written((uintptr_t)groups, sizeof(VkDispatchIndirectCommand));

    float results[SAMPLES][4];
    uint8_t *destinations[3] = {pool.mem + 0x40000, pool.mem + 0x50000, pool.mem + 0x60000};
    _Alignas(8) uint8_t stream[4096];
    uint8_t *next = put(stream, OP_BEGIN, NULL, 0);
    const p_set_pool image_table = {.pool = token};
    next = put(next, OP_SET_TEX_POOL, &image_table, sizeof image_table);
    const p_bind_program bind = {&program, 1 << COMPUTE};
    next = put(next, OP_BIND_PROGRAM, &bind, sizeof bind);
    const p_dispatch_ind indirect = {.ind = (uintptr_t)groups};
    for (unsigned phase = 0; phase < 3; phase++) {
        memset(destinations[phase], 0xa5, sizeof results);
        backend->guest_written((uintptr_t)destinations[phase], sizeof results);
        const p_bind_buf output = {.stage = COMPUTE, .index = 0,
            .addr = (uintptr_t)destinations[phase], .size = sizeof results};
        next = put(next, OP_BIND_SSBO, &output, sizeof output);
        next = put(next, OP_DISPATCH_IND, &indirect, sizeof indirect);
    }
    put(next, OP_END, NULL, 0);
    uint64_t handle = (uint64_t)(uintptr_t)stream;
    focus_backend = backend;
    focus_program = program.serial;
    focus_replacement = &textures[2];
    CHECK(backend->fence_wait(backend->submit(&handle, 1), UINT64_C(5000000000)), "both pooled dispatches completed");
    CHECK(focus_handed == 1, "the original prefix handed exactly once");
    nvn_texture_pool_publication_ref(token, -1);
    cpu.x[0] = (uintptr_t)&focus_pool;
    nvnp_nvnTexturePoolFinalize(&cpu);
    focus_program = 0;
    for (unsigned phase = 0; phase < 3; phase++) {
        backend->guest_read((uintptr_t)destinations[phase], sizeof results);
        memcpy(results, destinations[phase], sizeof results);
        for (unsigned i = 0; i < SAMPLES; i++) {
            const int changed_cell = i < SAMPLES / 2;
            CHECK(results[i][0] == (changed_cell && phase < 2) && results[i][1] == !changed_cell &&
                results[i][2] == (changed_cell && phase == 2) && results[i][3] == 1,
                "pooled mutation phase %u lane %u read %.3f/%.3f/%.3f/%.3f", phase, i,
                results[i][0], results[i][1], results[i][2], results[i][3]);
        }
    }
    for (unsigned i = 0; i < 3; i++) backend->texture_release(&textures[i]);
    backend->pool_fini(&pool);
    puts("probe-vkexec: historical named pool checked 96 exact RGBA values and 48 unchanged-cell controls");
    return 0;
}
