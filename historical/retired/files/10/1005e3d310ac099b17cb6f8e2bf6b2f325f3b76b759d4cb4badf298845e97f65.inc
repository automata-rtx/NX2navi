#include "focused_unnamed_pool_spv.h"
#include "tex.h"
void vk_exec_probe_shader(const uint8_t *, const GfxShader *);
typedef struct {
    uint8_t control[2][0x880], code[2][0x80];
    prog_t program;
} ProbeSampleProgram;

static int test_pool_dispatch(const GfxBackend *b, uint8_t *guest, int pointer_table) {
    enum { SIDE = 32, LEFT_SLOT = 17, RIGHT_SLOT = 18, SAMP_SLOT = 3, COMPUTE = 5, SAMPLES = 32 };
    char reflection[640];
    snprintf(reflection, sizeof reflection,
        "{\"key\":\"pool-dispatch-cs\",\"stage\":\"cs\",\"cbufs\":[],\"images\":[],"
        "\"sbufs\":[{\"binding\":3,\"slot\":0,\"cb_slot\":0,\"cb_offset\":196,\"flags\":1%s}],\"textures\":["
        "{\"binding\":1,\"type\":3,\"array\":32768,\"pool\":1,\"separate\":true},"
        "{\"binding\":2,\"array\":4096,\"pool\":2,\"separate\":true}]}", pointer_table ? ",\"ptr\":0" : "");
    const GfxShader *cs = gfx_shader_own(pool_dispatch_probe_spv,
        sizeof pool_dispatch_probe_spv / sizeof *pool_dispatch_probe_spv, reflection);
    CHECK(cs, "owned pooled compute and reflected writable storage binding");
    ProbeSampleProgram definition = {0};
    definition.program = (prog_t){.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 1};
    const uint32_t stage = COMPUTE, size = sizeof definition.code[0];
    memcpy(definition.control[0] + 0x704, &size, sizeof size);
    memcpy(definition.control[0] + 0x714, &stage, sizeof stage);
    definition.program.sd[0] = (NVNshaderData){.data = (uintptr_t)definition.code[0], .control = definition.control[0]};
    vk_exec_probe_shader(definition.control[0], cs);

    pool_t pool = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0xC00000,
                   .size = 0x100000, .game_mem = guest + 0xC00000};
    CHECK(b->pool_init(&pool), "imported texture, indirect-argument and output backing");
    enum { TABLE_PAGE = 0x10000 };
    pool_t physical = {.magic=NVN_POOL_MAGIC, .flags=0x189, .size=TABLE_PAGE*2,
                       .mem=(uint8_t *)(uintptr_t)RT_GPU_VA_BASE, .game_mem=guest+0xA00000};
    pool_t virtual = {.magic=NVN_POOL_MAGIC, .flags=0x2a1, .size=TABLE_PAGE, .span=TABLE_PAGE,
                      .mem=(uint8_t *)(uintptr_t)(RT_GPU_VA_BASE+TABLE_PAGE*2)};
    if (pointer_table) CHECK(b->pool_init(&physical) && b->pool_init(&virtual),
                             "CPU-invisible physical allocation and virtual pointer table");
    tex_t texture[2];
    uint32_t texels[SIDE * SIDE];
    for (unsigned i = 0; i < 2; i++) {
        init_tex(&texture[i], &pool, i * 0x10000, NVN_FORMAT_RGBA8);
        texture[i].serial = nvn_new_serial();
        texture[i].d.width = texture[i].d.height = SIDE;
        nvn_tex_layout(&texture[i].d, &texture[i].L);
        for (unsigned j = 0; j < SIDE * SIDE; j++) texels[j] = i ? 0xff00ff00 : 0xff0000ff;
        CHECK(!nvn_swizzle(&texture[i].d, 0, 0, texels, SIDE * 4, texture[i].mem), "compute source %u swizzled", i);
        b->guest_written((uintptr_t)texture[i].mem, texture[i].L.size);
        vk_texture_register(LEFT_SLOT + i, &texture[i], NULL);
    }
    const samp_par sampler = {.minf = NVN_MIN_FILTER_NEAREST, .magf = NVN_MAG_FILTER_NEAREST,
        .ws = NVN_WRAP_MODE_REPEAT, .wt = NVN_WRAP_MODE_REPEAT, .wr = NVN_WRAP_MODE_REPEAT, .lod_max = 1};
    vk_sampler_register(SAMP_SLOT, &sampler);
    const VkDispatchIndirectCommand groups = {2, 1, 1};
    uint8_t *argument = pool.mem + 0x20000, *destination = pool.mem + 0x30000;
    memcpy(argument, &groups, sizeof groups);
    b->guest_written((uintptr_t)argument, sizeof groups);
    float samples[SAMPLES][4];
    for (unsigned phase = 0; phase < (pointer_table ? 2u : 1u); phase++) {
        uint64_t target = (uintptr_t)(destination + phase*TABLE_PAGE);
        memset((void *)(uintptr_t)target, 0xa5, sizeof samples);
        b->guest_written(target, sizeof samples);
        _Alignas(8) uint8_t stream[4096];
        uint8_t *next = put(stream, OP_BEGIN, NULL, 0);
        if (pointer_table) {
            const nvn_mapping_t mapping = { (const NVNmemoryPool *)(const void *)&physical,
                (int64_t)phase*TABLE_PAGE, 0, TABLE_PAGE };
            CHECK(b->pool_map_virtual(&virtual,1,&mapping), "publish pointer-table mapping %u", phase);
            uint8_t *staging = argument + 64;
            memcpy(staging, &target, sizeof target);
            b->guest_written((uintptr_t)staging, sizeof target);
            const p_copy_b2b seed = {(uintptr_t)staging, (uintptr_t)virtual.mem, sizeof target};
            next = put(next, OP_COPY_B2B, &seed, sizeof seed);
        }
        const p_bind_program bind = {&definition.program, 1 << COMPUTE};
        next = put(next, OP_BIND_PROGRAM, &bind, sizeof bind);
        const p_bind_buf output = {.stage = COMPUTE, .index = 0,
            .addr = pointer_table ? (uintptr_t)virtual.mem : target,
            .size = pointer_table ? sizeof target : sizeof samples};
        next = put(next, OP_BIND_SSBO, &output, sizeof output);
        const p_dispatch_ind indirect = {.ind = (uintptr_t)argument};
        next = put(next, OP_DISPATCH_IND, &indirect, sizeof indirect);
        put(next, OP_END, NULL, 0);
        uint64_t handle = (uint64_t)(uintptr_t)stream;
        CHECK(b->fence_wait(b->submit(&handle, 1), UINT64_C(5000000000)), "ordered pooled indirect compute completed");
        b->guest_read(target, sizeof samples);
        memcpy(samples, (void *)(uintptr_t)target, sizeof samples);
        for (unsigned i = 0; i < SAMPLES; i++) {
            int red = i < SAMPLES / 2;
            CHECK(samples[i][0] == red && samples[i][1] == !red && samples[i][2] == 0 && samples[i][3] == 1,
                  "compute sample %u read %.3f/%.3f/%.3f/%.3f", i, samples[i][0], samples[i][1], samples[i][2], samples[i][3]);
        }
        if (pointer_table && !phase) {
            memset(destination, 0x5a, sizeof samples);
            b->guest_written((uintptr_t)destination, sizeof samples);
        }
    }
    if (pointer_table) {
        b->guest_read((uintptr_t)destination, sizeof samples);
        for (unsigned i = 0; i < sizeof samples; i++)
            CHECK(destination[i] == 0x5a, "remapped pointer reused original output byte %u", i);
        b->pool_fini(&virtual);
        b->pool_fini(&physical);
        puts("probe-vkexec: actual CPU-invisible pointer table and new virtual mapping selected different output buffers");
    }
    for (unsigned i = 0; i < 2; i++) b->texture_release(&texture[i]);
    b->pool_fini(&pool);
    printf("probe-vkexec: ordered pooled DispatchIndirect wrote %u exact RGBA values through one native set publication\n", SAMPLES);
    return 0;
}
