#include "hdr_fullscreen_spv.h"
#include "tex.h"

enum { FOCUSED_SAMPLER_CELL = 3 };
void vk_exec_probe_shader(const uint8_t *, const GfxShader *);
void nvnp_nvnSamplerInitialize(Cpu *);
void nvnp_nvnSamplerFinalize(Cpu *);
void nvnp_nvnSamplerPoolInitialize(Cpu *);
void nvnp_nvnSamplerPoolFinalize(Cpu *);
void nvnp_nvnSamplerPoolRegisterSampler(Cpu *);
void nvnp_nvnTexturePoolInitialize(Cpu *);
void nvnp_nvnTexturePoolRegisterTexture(Cpu *);
void nvnp_nvnCommandBufferInitialize(Cpu *);
void nvnp_nvnCommandBufferFinalize(Cpu *);
void nvnp_nvnCommandBufferAddCommandMemory(Cpu *);
void nvnp_nvnCommandBufferAddControlMemory(Cpu *);
void nvnp_nvnCommandBufferBeginRecording(Cpu *);
void nvnp_nvnCommandBufferSetSamplerPool(Cpu *);
void nvnp_nvnCommandBufferSetTexturePool(Cpu *);
void nvnp_nvnCommandBufferEndRecording(Cpu *);
void nvnp_nvnCommandBufferSetRenderTargets(Cpu *);
void nvnp_nvnCommandBufferCopyTextureToBuffer(Cpu *);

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

static int sampler_pool_initialize(dpool_t *pool, const pool_t *memory) {
    Cpu cpu = {.x = {(uintptr_t)pool, (uintptr_t)memory, 0x180000, VK_POOL_SAMP}};
    nvnp_nvnSamplerPoolInitialize(&cpu);
    CHECK(cpu.x[0] && pool->n == 4096, "real original 4096-cell NVN sampler pool");
    return 0;
}

static void sampler_pool_finalize(dpool_t *pool) {
    Cpu cpu = {.x = {(uintptr_t)pool}};
    nvnp_nvnSamplerPoolFinalize(&cpu);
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

typedef struct {
    cmd_t cmd;
    _Alignas(8) uint8_t control[4096];
} SamplerRecording;

static int sampler_record_begin_sized(SamplerRecording *record, const pool_t *memory,
                                      const dpool_t *samplers, uint64_t offset, uint64_t bytes) {
    Cpu cpu = {.x = {(uintptr_t)&record->cmd}};
    nvnp_nvnCommandBufferInitialize(&cpu);
    CHECK(cpu.x[0], "real NVN command recording initialized");
    cpu = (Cpu){.x = {(uintptr_t)&record->cmd, (uintptr_t)memory, offset, bytes}};
    nvnp_nvnCommandBufferAddCommandMemory(&cpu);
    cpu = (Cpu){.x = {(uintptr_t)&record->cmd, (uintptr_t)record->control, sizeof record->control}};
    nvnp_nvnCommandBufferAddControlMemory(&cpu);
    nvnp_nvnCommandBufferBeginRecording(&cpu);
    cpu.x[1] = (uintptr_t)samplers;
    nvnp_nvnCommandBufferSetSamplerPool(&cpu);
    CHECK(record->cmd.cur && record->cmd.end - record->cmd.cur >= 8192, "private body fits this real NVN recording");
    return 0;
}

static int sampler_record_begin(SamplerRecording *record, const pool_t *memory, const dpool_t *samplers) {
    return sampler_record_begin_sized(record, memory, samplers, 0, 65536);
}

static uint64_t sampler_record_end(SamplerRecording *record) {
    Cpu cpu = {.x = {(uintptr_t)&record->cmd}};
    nvnp_nvnCommandBufferEndRecording(&cpu);
    return cpu.x[0];
}

static void sampler_record_finish(SamplerRecording *record) {
    Cpu cpu = {.x = {(uintptr_t)&record->cmd, (uintptr_t)record->control, sizeof record->control}};
    nvnp_nvnCommandBufferAddControlMemory(&cpu); // Release this retired command handle through its real control memory.
    nvnp_nvnCommandBufferFinalize(&cpu);
}

static void sampler_draw_clipped(SamplerRecording *record, const prog_t *program, const dpool_t *images,
                                     const tex_t *target, uint8_t *report, const p_scissor *clip, int preserve) {
    if (images) {
        Cpu pool = {.x = {(uintptr_t)&record->cmd, (uintptr_t)images}};
        nvnp_nvnCommandBufferSetTexturePool(&pool);
    }
    uint8_t *end = record->cmd.cur;
    const tex_t *colors[] = {target};
    Cpu cpu = {.x = {(uintptr_t)&record->cmd, 1, (uintptr_t)colors}};
    nvnp_nvnCommandBufferSetRenderTargets(&cpu);
    // The synthetic records below bypass cmd_alloc. Give them real encoder backing before writing.
    extern void focused_sampler_reserve(cmd_t *, size_t);
    focused_sampler_reserve(&record->cmd, 8192);
    end = record->cmd.cur;
    const p_scissor rect = {0, 0, SP_WIDTH, SP_HEIGHT};
    end = put(end, OP_SCISSOR, &rect, sizeof rect);
    const p_clear_color clear = {0, 15, {0, 1, 0, 1}};
    if (!preserve) end = put(end, OP_CLEAR_COLOR, &clear, sizeof clear);
    if (clip) end = put(end, OP_SCISSOR, clip, sizeof *clip);
    p_viewports viewport = {.n = 1};
    viewport.v[0][2] = SP_WIDTH;
    viewport.v[0][3] = SP_HEIGHT;
    viewport.v[0][5] = 1;
    end = put(end, OP_VIEWPORTS, &viewport, sizeof viewport);
    const p_bind_program bind = {program, 3};
    end = put(end, OP_BIND_PROGRAM, &bind, sizeof bind);
    extern int focused_effect_commands(const prog_t *, uint8_t *, uint8_t **);
    const int original_base = focused_effect_commands(program, report, &end);
    const p_draw fullscreen = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .first = 0, .count = 3, .base_instance = original_base};
    end = put(end, OP_DRAW, &fullscreen, sizeof fullscreen);
    const int64_t stride = SP_PITCH;
    end = put(end, OP_COPY_STRIDE, &stride, sizeof stride);
    record->cmd.cur = end;
    const NVNcopyRegion region = {0, 0, 0, SP_WIDTH, SP_HEIGHT, 1};
    cpu = (Cpu){.x = {(uintptr_t)&record->cmd, (uintptr_t)target, 0, (uintptr_t)&region,
                      (uintptr_t)(report + SP_GUARD), 0}};
    nvnp_nvnCommandBufferCopyTextureToBuffer(&cpu);
}

static void sampler_draw_ops(SamplerRecording *record, const prog_t *program, const dpool_t *images,
                                 const tex_t *target, uint8_t *report) {
    sampler_draw_clipped(record, program, images, target, report, NULL, 0);
}

static uint64_t sampler_probe_draw(const GfxBackend *b, const prog_t *program, const dpool_t *images,
                                   const dpool_t *samplers, const tex_t *target, uint8_t *report) {
    SamplerRecording record = {0};
    if (sampler_record_begin(&record, target->pool, samplers)) return 0;
    sampler_draw_ops(&record, program, images, target, report);
    const uint64_t handle = sampler_record_end(&record);
    const uint64_t fence = handle ? b->submit(&handle, 1) : 0;
    sampler_record_finish(&record);
    return fence;
}

static void sampler_report_seed(const GfxBackend *b, uint8_t *report) {
    memset(report, 0xd4, SP_BYTES);
    b->guest_written((uintptr_t)report, SP_BYTES);
}

