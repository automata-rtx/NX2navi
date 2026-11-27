#include "focused_texture_table_spv.h"

void nvnp_nvnTexturePoolFinalize(Cpu *);
void nvnp_nvnCommandBufferSetTexturePool(Cpu *);

enum { FP_LOW = 17, FP_HIGH = 16381 };

static int focused_texture_open(dpool_t *table, const pool_t *memory) {
    Cpu args = {.x = {(uintptr_t)table, (uintptr_t)memory, 0x80000, VK_POOL_TEX}};
    nvnp_nvnTexturePoolInitialize(&args);
    CHECK(args.x[0] && table->n == VK_POOL_TEX, "actual original NVN texture pool publication domain");
    return 0;
}

static void focused_texture_cells(dpool_t *table, const tex_t *low, const tex_t *high) {
    Cpu args = {.x = {(uintptr_t)table, FP_LOW, (uintptr_t)low}};
    nvnp_nvnTexturePoolRegisterTexture(&args);
    args = (Cpu){.x = {(uintptr_t)table, FP_HIGH, (uintptr_t)high}};
    nvnp_nvnTexturePoolRegisterTexture(&args);
}

static struct {
    dpool_t *pool;
    const tex_t *successor;
    uint64_t scene, ordinal;
    unsigned state;
} focused_table_retry;

int focused_texture_table_defer(uint32_t id, int first_resolved, RcRegistryPosition at) {
    if (id != FP_HIGH || !first_resolved || !vk_exec_recording_fence() ||
        __atomic_load_n(&focused_table_retry.state, __ATOMIC_ACQUIRE) != 1) return 0;
    focused_table_retry.scene = at.scene;
    focused_table_retry.ordinal = at.ordinal;
    __atomic_store_n(&focused_table_retry.state, 2, __ATOMIC_RELEASE);
    return 1;
}

void focused_texture_table_replay(uint64_t scene) {
    if (__atomic_load_n(&focused_table_retry.state, __ATOMIC_ACQUIRE) != 2 || scene != focused_table_retry.scene) return;
    focused_texture_cells(focused_table_retry.pool, focused_table_retry.successor, focused_table_retry.successor + 1);
    __atomic_store_n(&focused_table_retry.state, 3, __ATOMIC_RELEASE);
    printf("focused-texture-table: mutate-before-real-retry scene=%llu ordinal=%llu high=%u\n",
           (unsigned long long)scene, (unsigned long long)focused_table_retry.ordinal, FP_HIGH);
}

static uint64_t focused_texture_record(SamplerRecording *command, const dpool_t *samplers,
    const prog_t *program, const dpool_t *table, const tex_t *target, uint8_t *result) {
    if (sampler_record_begin(command, target->pool, samplers)) return 0;
    sampler_draw_ops(command, program, table, target, result);  // SetTexturePool uses the real front-end call.
    return sampler_record_end(command);
}

static int focused_texture_report(const GfxBackend *b, uint8_t *report, uint32_t low, uint32_t high, int cancel) {
    b->guest_read((uintptr_t)report, SP_BYTES);
    for (unsigned y = 0; y < SP_HEIGHT; ++y) {
        for (unsigned x = 0; x < SP_WIDTH; ++x) {
            uint32_t got;
            memcpy(&got, report + SP_GUARD + y * SP_PITCH + 4 * x, sizeof got);
            const uint32_t wanted = cancel ? UINT32_C(0xd4d4d4d4) : x < SP_WIDTH / 2 ? low : high;
            CHECK(got == wanted, "actual high/low texture-table pixel %u,%u got=%#x wanted=%#x", x, y, got, wanted);
        }
        for (unsigned x = 4 * SP_WIDTH; x < SP_PITCH; ++x)
            CHECK(report[SP_GUARD + y * SP_PITCH + x] == 0xd4, "actual texture-table row guard");
    }
    for (unsigned index = 0; index < SP_GUARD; ++index)
        CHECK(report[index] == 0xd4 && report[SP_BYTES - 1 - index] == 0xd4, "texture-table outer report guard");
    return 0;
}

static int focused_texture_table_test(const GfxBackend *b, uint8_t *guest) {
    static const uint32_t colors[4] = {0xff0000ff, 0xffff0000, 0xff00ff00, 0xff00ffff};
    const GfxShader *modules[2] = {
        gfx_shader_own(hdr_fullscreen_spv, sizeof hdr_fullscreen_spv / sizeof *hdr_fullscreen_spv,
            "{\"key\":\"focused-image-table-vs\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}"),
        gfx_shader_own(focused_texture_table_spv, sizeof focused_texture_table_spv / sizeof *focused_texture_table_spv,
            "{\"key\":\"focused-image-table-fs\",\"stage\":\"ps\",\"cbufs\":[],\"sbufs\":[],\"images\":[],\"textures\":["
            "{\"binding\":1,\"type\":3,\"array\":32768,\"pool\":1,\"separate\":true},"
            "{\"binding\":2,\"array\":4096,\"pool\":2,\"separate\":true}]}"),
    };
    CHECK(modules[0] && modules[1], "original graphics reflection for actual set2 sampled images");
    prog_t program = {.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 2};
    uint8_t control[2][0x880] = {0}, code[2][0x80] = {0};
    for (uint32_t stage = 0; stage < 2; ++stage) {
        const uint32_t size = sizeof code[stage];
        memcpy(control[stage] + 0x704, &size, sizeof size);
        memcpy(control[stage] + 0x714, &stage, sizeof stage);
        program.sd[stage] = (NVNshaderData){.data = (uintptr_t)code[stage], .control = control[stage]};
        vk_exec_probe_shader(control[stage], modules[stage]);
    }
    uint8_t *base = guest + 0xc00000;
    pool_t pool = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = base, .game_mem = base, .size = 0x200000};
    CHECK(b->pool_init(&pool), "original imported pool for texels and actual descriptor table");
    dpool_t table = {0}, sampler = {0};
    if (focused_texture_open(&table, &pool) || sampler_pool_initialize(&sampler, &pool) ||
        sampler_probe_register(&sampler, 0)) return 1;
    tex_t source[4], target[3];
    for (unsigned i = 0; i < 4; ++i) {
        init_tex(&source[i], &pool, 0x10000 + i * 0x1000, NVN_FORMAT_RGBA8);
        source[i].serial = nvn_new_serial();
        source[i].d.width = source[i].d.height = 1;
        nvn_tex_layout(&source[i].d, &source[i].L);
        CHECK(!nvn_swizzle(&source[i].d, 0, 0, &colors[i], sizeof colors[i], source[i].mem),
              "independent authored texture color %u", i);
        b->guest_written((uintptr_t)source[i].mem, source[i].L.size);
    }
    uint8_t *reports[3];
    for (unsigned i = 0; i < 3; ++i) {
        init_tex(&target[i], &pool, 0x22000 + i * 0x1000, NVN_FORMAT_RGBA8);
        target[i].serial = nvn_new_serial();
        target[i].d.width = SP_WIDTH; target[i].d.height = SP_HEIGHT;
        nvn_tex_layout(&target[i].d, &target[i].L);
        reports[i] = base + 0x50000 + i * 0x1000;
        sampler_report_seed(b, reports[i]);
    }

    // No recording has resolved either of A's texel sources yet. That authored table must survive
    // reinitialization of the guest object at exactly the same address before the original submit.
    focused_texture_cells(&table, &source[0], &source[1]);
    SamplerRecording cold = {0};
    const uint64_t old_handle = focused_texture_record(&cold, &sampler, &program, &table, &target[0], reports[0]);
    CHECK(old_handle, "cold texture table's exact original command copy");
    Cpu done = {.x = {(uintptr_t)&table}};
    nvnp_nvnTexturePoolFinalize(&done);
    if (focused_texture_open(&table, &pool)) return 1;
    focused_texture_cells(&table, &source[2], &source[3]);
    const uint64_t old_scene = b->submit(&old_handle, 1);
    CHECK(old_scene && b->fence_wait(old_scene, UINT64_C(5000000000)) &&
          !focused_texture_report(b, reports[0], colors[0], colors[1], 0),
          "cold earlier pool sampled its retained low and high cells after same pointer reinitialization");
    sampler_record_finish(&cold);
    const uint64_t new_scene = sampler_probe_draw(b, &program, &table, &sampler, &target[1], reports[1]);
    CHECK(new_scene > old_scene && b->fence_wait(new_scene, UINT64_C(5000000000)) &&
          !focused_texture_report(b, reports[1], colors[2], colors[3], 0),
          "replacement pool sampled new original low and high cell content");
    printf("focused-texture-table: cold old_scene=%llu new_scene=%llu pool=%p low=%u high=%u pixels=%u\n",
           (unsigned long long)old_scene, (unsigned long long)new_scene, (void *)&table,
           FP_LOW, FP_HIGH, 2u * SP_WIDTH * SP_HEIGHT);

    // Exercise two warm publications while the first real submitted set remains in flight.
    b->finish();
    sampler_report_seed(b, reports[0]);
    sampler_report_seed(b, reports[1]);
    focused_texture_cells(&table, &source[0], &source[1]);
    SamplerGate gate __attribute__((cleanup(sampler_gate_cleanup))) = {0};
    if (sampler_gate_start(&gate, b)) return 1;
    const uint64_t handed = sampler_probe_draw(b, &program, &table, &sampler, &target[0], reports[0]);
    CHECK(handed && vk_sync_handed_final_fence() >= handed && b->fence_done() < handed,
          "first original texture set is actually handed and still pending");
    focused_texture_cells(&table, &source[2], &source[3]);
    const uint64_t successor = sampler_probe_draw(b, &program, &table, &sampler, &target[1], reports[1]);
    CHECK(successor > handed && vk_sync_handed_final_fence() >= successor && b->fence_done() < handed &&
          !__atomic_load_n(&gate.timed_out, __ATOMIC_ACQUIRE), "both actual selected sets remain live");
    sampler_gate_cleanup(&gate);
    CHECK(!focused_texture_report(b, reports[0], colors[0], colors[1], 0) &&
          !focused_texture_report(b, reports[1], colors[2], colors[3], 0),
          "physically held publications preserve both guarded results across original replacement");
    printf("focused-texture-table: handed old_scene=%llu new_scene=%llu guarded=1\n",
           (unsigned long long)handed, (unsigned long long)successor);

    sampler_report_seed(b, reports[0]);
    sampler_report_seed(b, reports[1]);
    focused_texture_cells(&table, &source[0], &source[1]);
    focused_table_retry.pool = &table;
    focused_table_retry.successor = &source[2];
    __atomic_store_n(&focused_table_retry.state, 1, __ATOMIC_RELEASE);
    const uint64_t retry_scene = sampler_probe_draw(b, &program, &table, &sampler, &target[0], reports[0]);
    CHECK(retry_scene > successor && b->fence_wait(retry_scene, UINT64_C(5000000000)) &&
          __atomic_load_n(&focused_table_retry.state, __ATOMIC_ACQUIRE) == 3 &&
          focused_table_retry.scene == retry_scene && !focused_texture_report(b, reports[0], colors[0], colors[1], 0),
          "original held low and high texture content survives real replay after partial resolution");
    const uint64_t retry_successor = sampler_probe_draw(b, &program, &table, &sampler, &target[1], reports[1]);
    CHECK(retry_successor > retry_scene && b->fence_wait(retry_successor, UINT64_C(5000000000)) &&
          !focused_texture_report(b, reports[1], colors[2], colors[3], 0),
          "only the later original read selects the changed high and low cells");
    printf("focused-texture-table: replay old_scene=%llu new_scene=%llu ordinal=%llu guarded=1\n",
           (unsigned long long)retry_scene, (unsigned long long)retry_successor,
           (unsigned long long)focused_table_retry.ordinal);

    focused_texture_cells(&table, &source[0], &source[1]);
    sampler_probe_discard = 1;
    const uint64_t abandoned = sampler_probe_draw(b, &program, &table, &sampler, &target[2], reports[2]);
    CHECK(abandoned > retry_successor && sampler_probe_canceled_fence == abandoned && sampler_probe_discarded &&
          b->fence_wait(abandoned, UINT64_C(5000000000)) && !focused_texture_report(b, reports[2], 0, 0, 1),
          "known-unhanded publication did not produce any target or guard write");
    printf("focused-texture-table: canceled scene=%llu guarded=%u\n", (unsigned long long)abandoned, SP_BYTES);
    done = (Cpu){.x = {(uintptr_t)&table}};
    nvnp_nvnTexturePoolFinalize(&done);
    sampler_pool_finalize(&sampler);
    for (unsigned i = 0; i < 4; ++i) b->texture_release(&source[i]);
    for (unsigned i = 0; i < 3; ++i) b->texture_release(&target[i]);
    b->pool_fini(&pool);
    return 0;
}


