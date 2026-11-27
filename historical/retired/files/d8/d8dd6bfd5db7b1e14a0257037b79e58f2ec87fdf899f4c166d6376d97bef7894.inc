#include "focused_sampler_fraction_spv.h"
#include "hdr_fullscreen_spv.h"
#include "tex.h"
#include "focused_sampler_issue.h"

void vk_exec_probe_shader(const uint8_t *, const GfxShader *);
void nvnp_nvnSamplerInitialize(Cpu *);
void nvnp_nvnSamplerFinalize(Cpu *);
void nvnp_nvnSamplerPoolInitialize(Cpu *);
void nvnp_nvnSamplerPoolFinalize(Cpu *);
void nvnp_nvnSamplerPoolRegisterSampler(Cpu *);
void nvnp_nvnTexturePoolInitialize(Cpu *);
void nvnp_nvnTexturePoolRegisterTexture(Cpu *);

enum { SP_WIDTH = 16, SP_HEIGHT = 8, SP_PITCH = 72, SP_GUARD = 32, SP_BYTES = SP_PITCH * SP_HEIGHT + 2 * SP_GUARD };
static int sampler_probe_discard;
static unsigned sampler_probe_discarded;
static uint64_t sampler_probe_canceled_fence;

int focused_sampler_finish_recording(int recorded, uint64_t fence) {
    if (!sampler_probe_discard || !recorded) return recorded;
    sampler_probe_discarded = (unsigned)recorded;
    sampler_probe_canceled_fence = fence;
    sampler_probe_discard = 0;
    return 0; // The ordinary queue cancels this recorded last part.
}

typedef struct {
    const GfxBackend *backend;
    VkSemaphore semaphore;
    VkDevice device;
    PlatThread *watch;
    volatile int32_t released, timed_out;
} SamplerGate;

static void sampler_gate_signal(SamplerGate *gate) {
    if (plat_cas32(&gate->released, 1, 0)) return;
    const VkSemaphoreSignalInfo signal = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = gate->semaphore, .value = 1};
    if (vkSignalSemaphore(gate->device, &signal) != VK_SUCCESS) rt_fatal("sampler probe timeline signal failed");
}

static void sampler_gate_watch(void *arg) {
    SamplerGate *gate = arg;
    for (unsigned i = 0; i < 400; ++i) {
        if (__atomic_load_n(&gate->released, __ATOMIC_ACQUIRE)) return;
        plat_sleep_ms(10);
    }
    __atomic_store_n(&gate->timed_out, 1, __ATOMIC_RELEASE);
    sampler_gate_signal(gate);
}

static int sampler_gate_start(SamplerGate *gate, const GfxBackend *backend) {
    const VkCtx *ctx = vk_ctx();
    const VkSemaphoreTypeCreateInfo type = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
    const VkSemaphoreCreateInfo create = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type};
    gate->backend = backend;
    gate->device = ctx->device;
    CHECK(vkCreateSemaphore(ctx->device, &create, NULL, &gate->semaphore) == VK_SUCCESS, "test-only real Vulkan timeline gate");
    const VkSemaphoreSubmitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = gate->semaphore, .value = 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    const VkSubmitInfo2 block = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .waitSemaphoreInfoCount = 1,
                                 .pWaitSemaphoreInfos = &wait};
    vk_queue_lock();
    VkResult result = vkQueueSubmit2(ctx->gfx_queue, 1, &block, VK_NULL_HANDLE);
    vk_queue_unlock();
    CHECK(result == VK_SUCCESS, "enqueue the real GPU wait before either sampled draw");
    gate->watch = plat_thread_new(sampler_gate_watch, gate, "sampler probe watchdog");
    CHECK(gate->watch, "bounded test-only GPU gate release");
    return 0;
}

static void sampler_gate_cleanup(SamplerGate *gate) {
    if (!gate->semaphore) return;
    sampler_gate_signal(gate);
    if (gate->watch) plat_thread_join(gate->watch);
    gate->backend->finish();
    vkDestroySemaphore(gate->device, gate->semaphore, NULL);
    gate->semaphore = VK_NULL_HANDLE;
}

static int sampler_probe_register(dpool_t *pool, int linear) {
    samp_t sampler = {0};
    const samp_builder_t builder = {.p = {
        .minf = linear ? NVN_MIN_FILTER_LINEAR : NVN_MIN_FILTER_NEAREST,
        .magf = linear ? NVN_MAG_FILTER_LINEAR : NVN_MAG_FILTER_NEAREST,
        .ws = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wt = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wr = NVN_WRAP_MODE_CLAMP_TO_EDGE,
        .lod_max = 1, .aniso = 1}};
    Cpu cpu = {.x = {(uintptr_t)&sampler, (uintptr_t)&builder}};
    nvnp_nvnSamplerInitialize(&cpu);
    CHECK(cpu.x[0], "real NVN sampler created");
    cpu.x[0] = (uintptr_t)pool;
    cpu.x[1] = FOCUSED_SAMPLER_CELL;
    cpu.x[2] = (uintptr_t)&sampler;
    nvnp_nvnSamplerPoolRegisterSampler(&cpu);
    cpu.x[0] = (uintptr_t)&sampler;
    nvnp_nvnSamplerFinalize(&cpu);
    return 0;
}

static uint64_t sampler_probe_draw(const GfxBackend *b, const prog_t *program, const dpool_t *images,
                                   const dpool_t *samplers, const tex_t *target, uint8_t *report) {
    _Alignas(8) uint8_t stream[2048];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    const p_set_pool tex_pool = {images}, samp_pool = {samplers};
    end = put(end, OP_SET_TEX_POOL, &tex_pool, sizeof tex_pool);
    end = put(end, OP_SET_SAMP_POOL, &samp_pool, sizeof samp_pool);
    const p_set_rt rt = {.n = 1, .color = {target}};
    end = put(end, OP_SET_RT, &rt, sizeof rt);
    const p_scissor rect = {0, 0, SP_WIDTH, SP_HEIGHT};
    end = put(end, OP_SCISSOR, &rect, sizeof rect);
    const p_clear_color clear = {0, 15, {0, 1, 0, 1}};
    end = put(end, OP_CLEAR_COLOR, &clear, sizeof clear);
    p_viewports viewport = {.n = 1};
    viewport.v[0][2] = SP_WIDTH;
    viewport.v[0][3] = SP_HEIGHT;
    viewport.v[0][5] = 1;
    end = put(end, OP_VIEWPORTS, &viewport, sizeof viewport);
    const p_bind_program bind = {program, 3};
    end = put(end, OP_BIND_PROGRAM, &bind, sizeof bind);
    const p_draw fullscreen = {NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3, 0, 0};
    end = put(end, OP_DRAW, &fullscreen, sizeof fullscreen);
    const int64_t stride = SP_PITCH;
    end = put(end, OP_COPY_STRIDE, &stride, sizeof stride);
    const p_copy_b2t read = {.src = (uintptr_t)(report + SP_GUARD), .tex = target, .r = {0, 0, 0, SP_WIDTH, SP_HEIGHT, 1}};
    end = put(end, OP_COPY_T2B, &read, sizeof read);
    put(end, OP_END, NULL, 0);
    const uint64_t handle = (uintptr_t)stream;
    return b->submit(&handle, 1);
}

static void sampler_report_seed(const GfxBackend *b, uint8_t *report) {
    memset(report, 0xd4, SP_BYTES);
    b->guest_written((uintptr_t)report, SP_BYTES);
}

static int sampler_report_check(const GfxBackend *b, uint8_t *report, int linear) {
    b->guest_read((uintptr_t)report, SP_BYTES);
    for (unsigned i = 0; i < SP_BYTES; ++i) {
        unsigned body = i - SP_GUARD;
        if (linear < 0 || i < SP_GUARD || body >= SP_PITCH * SP_HEIGHT || body % SP_PITCH >= SP_WIDTH * 4) {
            CHECK(report[i] == 0xd4, "sampler/readback guard byte %u changed", i);
            continue;
        }
        static const uint8_t exact[4] = {255, 0, 0, 255}, interpolated[4] = {191, 0, 64, 255};
        const unsigned channel = body % 4;
        const uint8_t value = linear ? interpolated[channel] : exact[channel];
        const int tolerance = linear && (channel == 0 || channel == 2);
        CHECK(abs((int)report[i] - value) <= tolerance, "sampler pixel channel byte %u got %u expected %u", i, report[i], value);
    }
    return 0;
}

static int focused_sampler_test(const GfxBackend *b, uint8_t *guest) {
    const GfxShader *parts[2] = {
        gfx_shader_own(hdr_fullscreen_spv, sizeof hdr_fullscreen_spv / sizeof *hdr_fullscreen_spv,
            "{\"key\":\"focused-sampler-vs\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}"),
        gfx_shader_own(focused_sampler_fraction_spv, sizeof focused_sampler_fraction_spv / sizeof *focused_sampler_fraction_spv,
            "{\"key\":\"focused-sampler-fs\",\"stage\":\"ps\",\"cbufs\":[],\"sbufs\":[],\"images\":[],\"textures\":["
            "{\"binding\":1,\"type\":3,\"array\":32768,\"pool\":1,\"separate\":true},"
            "{\"binding\":2,\"array\":4096,\"pool\":2,\"separate\":true}]}"),
    };
    CHECK(parts[0] && parts[1], "real graphics modules for static set 2 sampler cell");
    prog_t program = {.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 2};
    uint8_t control[2][0x880] = {0}, code[2][0x80] = {0};
    for (uint32_t stage = 0; stage < 2; ++stage) {
        const uint32_t size = sizeof code[stage];
        memcpy(control[stage] + 0x704, &size, sizeof size);
        memcpy(control[stage] + 0x714, &stage, sizeof stage);
        program.sd[stage] = (NVNshaderData){.data = (uintptr_t)code[stage], .control = control[stage]};
        vk_exec_probe_shader(control[stage], parts[stage]);
    }
    uint8_t *base = guest + 0xc00000;
    pool_t pool = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = base, .game_mem = base, .size = 0x200000};
    CHECK(b->pool_init(&pool), "real imported texture, descriptor origin, and report pool");
    dpool_t image_pool = {0}, sampler_pool = {0};
    Cpu cpu = {.x = {(uintptr_t)&image_pool, (uintptr_t)&pool, 0x80000, VK_POOL_TEX}};
    nvnp_nvnTexturePoolInitialize(&cpu);
    CHECK(cpu.x[0], "real NVN texture-pool origin");
    cpu = (Cpu){.x = {(uintptr_t)&sampler_pool, (uintptr_t)&pool, 0x180000, VK_POOL_SAMP}};
    nvnp_nvnSamplerPoolInitialize(&cpu);
    CHECK(cpu.x[0] && sampler_pool.n == 4096, "real original 4096-cell NVN sampler pool");
    tex_t source, target[3];
    init_tex(&source, &pool, 0x10000, NVN_FORMAT_RGBA8);
    source.serial = nvn_new_serial();
    source.d.width = 2; source.d.height = 1;
    nvn_tex_layout(&source.d, &source.L);
    const uint32_t colors[2] = {0xff0000ff, 0xffff0000};
    CHECK(!nvn_swizzle(&source.d, 0, 0, colors, sizeof colors, source.mem), "authored red and blue source texels");
    b->guest_written((uintptr_t)source.mem, source.L.size);
    cpu = (Cpu){.x = {(uintptr_t)&image_pool, 17, (uintptr_t)&source}};
    nvnp_nvnTexturePoolRegisterTexture(&cpu);
    uint8_t *reports[] = {base + 0x50000, base + 0x51000, base + 0x52000};
    CHECK(!sampler_probe_register(&sampler_pool, 0), "register original nearest slot from guest front end");
    for (unsigned i = 0; i < 3; ++i) {
        init_tex(&target[i], &pool, 0x20000 + 0x10000 * i, NVN_FORMAT_RGBA8);
        target[i].serial = nvn_new_serial();
        target[i].d.width = SP_WIDTH; target[i].d.height = SP_HEIGHT;
        nvn_tex_layout(&target[i].d, &target[i].L);
        sampler_report_seed(b, reports[i]);
        uint64_t warm = sampler_probe_draw(b, &program, &image_pool, &sampler_pool, &target[i], reports[i]);
        CHECK(warm && b->fence_wait(warm, UINT64_C(5000000000)) && !sampler_report_check(b, reports[i], 0),
              "warm actual graphics pipeline, source and target %u", i);
        sampler_report_seed(b, reports[i]);
    }
    b->finish();
    focused_sampler_arm(&sampler_pool);
    SamplerGate gate __attribute__((cleanup(sampler_gate_cleanup))) = {0};
    if (sampler_gate_start(&gate, b)) return 1;
    const uint64_t a = sampler_probe_draw(b, &program, &image_pool, &sampler_pool, &target[0], reports[0]);
    CHECK(a && vk_sync_handed_final_fence() >= a && b->fence_done() < a, "nearest A was handed and is still pending");
    CHECK(!sampler_probe_register(&sampler_pool, 1), "replace same original cell with linear B");
    const uint64_t next = sampler_probe_draw(b, &program, &image_pool, &sampler_pool, &target[1], reports[1]);
    CHECK(next > a && vk_sync_handed_final_fence() >= next && b->fence_done() < a &&
          !__atomic_load_n(&gate.timed_out, __ATOMIC_ACQUIRE), "A and B independently handed while A's exact set stayed pending");
    sampler_gate_cleanup(&gate);
    CHECK(b->fence_wait(next, UINT64_C(5000000000)) && !sampler_report_check(b, reports[0], 0) &&
          !sampler_report_check(b, reports[1], 1), "driver observed distinct authored nearest and linear outputs");

    CHECK(!sampler_probe_register(&sampler_pool, 0), "third authored publication replaces the original cell");
    sampler_probe_discard = 1;
    const uint64_t canceled = sampler_probe_draw(b, &program, &image_pool, &sampler_pool, &target[2], reports[2]);
    CHECK(canceled > next && sampler_probe_canceled_fence == canceled && !sampler_probe_discard && sampler_probe_discarded &&
          b->fence_wait(canceled, UINT64_C(5000000000)) && !sampler_report_check(b, reports[2], -1),
          "recorded third publication never executed its guarded output");
    printf("sampler-native: known-unhanded fence=%llu commands=%u unchanged=%u\n",
           (unsigned long long)canceled, sampler_probe_discarded, SP_BYTES);

    unsigned count;
    const FocusedSamplerIssue *records = focused_sampler_issues(&count);
    CHECK(count == 3 && records[0].fence == a && records[1].fence == next && records[2].fence == canceled &&
          records[0].set && records[1].set && records[0].set != records[1].set &&
          records[0].sampler != records[1].sampler && records[1].completed < a && records[1].handed >= a &&
          records[2].sampler == records[0].sampler, "three actual draws selected distinct live publications and real cached samplers");
    const FocusedSamplerIssue oldest = records[0];
    CHECK(!sampler_probe_register(&sampler_pool, 1), "new authored B cell after the canceled recording");
    int reused = 0;
    for (unsigned i = 0; i < VK_POOL_SETS && !reused; ++i) {
        sampler_report_seed(b, reports[2]);
        const uint64_t reuse = sampler_probe_draw(b, &program, &image_pool, &sampler_pool, &target[2], reports[2]);
        CHECK(reuse > canceled && b->fence_wait(reuse, UINT64_C(5000000000)) && !sampler_report_check(b, reports[2], 1),
              "real draw after C discard and retirement");
        records = focused_sampler_issues(&count);
        const FocusedSamplerIssue reused_set = records[count - 1];
        if (reused_set.set == oldest.set) {
            CHECK(reused_set.life > oldest.life && reused_set.index == oldest.index &&
                  reused_set.recycled_fence == oldest.fence && reused_set.recycle_completed >= oldest.fence &&
                  reused_set.sampler == records[1].sampler, "same physical set reused only after old ownership completed");
            reused = 1;
        }
    }
    CHECK(reused, "completed old physical set was reused inside its actual native ring");
    focused_sampler_arm(NULL);
    cpu = (Cpu){.x = {(uintptr_t)&sampler_pool}};
    nvnp_nvnSamplerPoolFinalize(&cpu);
    for (unsigned i = 0; i < 3; ++i) b->texture_release(&target[i]);
    b->texture_release(&source);
    b->pool_fini(&pool);
    printf("sampler-native: passed pixels=%u guards=%u slots=4096 cell=%u\n",
           SP_WIDTH * SP_HEIGHT * (count - 1), (SP_BYTES - SP_WIDTH * SP_HEIGHT * 4) * (count - 1), FOCUSED_SAMPLER_CELL);
    return 0;
}
