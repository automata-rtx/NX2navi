#include "focused_texture_table_spv.h"
#include "vk_native_custody.h"

void nvnp_nvnTexturePoolFinalize(Cpu *);
void nvnp_nvnCommandBufferSetTexturePool(Cpu *);
void nvnp_nvnEventInitialize(Cpu *);
void nvnp_nvnEventSignal(Cpu *);
void nvnp_nvnEventFinalize(Cpu *);
void nvnp_nvnCommandBufferWaitEvent(Cpu *);
void nvnp_nvnMemoryPoolMapVirtual(Cpu *);
uint64_t vk_sync_handed_final_fence(void);

enum { FP_LOW = 17, FP_HIGH = 16381, FP_OVERFLOW = 40, FP_BULK = 4097,
       FP_STRESS_DRAWS = 388, FP_STRESS_MATERIALS = 2944,
       FP_DIRECT = 29, FP_FRAGMENT_STAGE = 1,
       FP_COMPUTE_STAGE = 5, FP_COMPUTE_PIXELS = 32, FP_COMPUTE_GUARD = 64,
       FP_COMPUTE_BODY = FP_COMPUTE_PIXELS * 4 * sizeof(float) };

static int focused_texture_open(dpool_t *table, const pool_t *memory) {
    Cpu args = {.x = {(uintptr_t)table, (uintptr_t)memory, 0x80000, VK_POOL_TEX}};
    nvnp_nvnTexturePoolInitialize(&args);
    CHECK(args.x[0] && table->n == VK_POOL_TEX, "actual original NVN texture pool publication domain");
    return 0;
}

static void focused_texture_cell(dpool_t *table, uint32_t id, const tex_t *texture) {
    Cpu args = {.x = {(uintptr_t)table, id, (uintptr_t)texture}};
    nvnp_nvnTexturePoolRegisterTexture(&args);
}

static void focused_texture_cells(dpool_t *table, const tex_t *low, const tex_t *high) {
    focused_texture_cell(table, FP_LOW, low);
    focused_texture_cell(table, FP_HIGH, high);
}

static struct {
    dpool_t *pool;
    const tex_t *sources;
    uint64_t scene, ordinal, first_prefix_ordinal;
    uint64_t dirty_address, dirty_address2;
    uint32_t max_materials, max_nodes;
    unsigned limit, draws, prefixes, first_unhanded, first_prefix_draw, continued_targets;
    unsigned retry_render_begins, retry_attachment_loads;
} focused_table_overflow;

void focused_texture_table_stress_snapshot(uint64_t dirty, uint32_t *materials, uint32_t *nodes);
static void focused_stress_arm_retry(void);
void focused_texture_effect_mutate(void);

static int focused_pressure_preserves(unsigned draw) {
    return draw && (draw < FP_OVERFLOW / 2 ? !(draw & 1) : draw & 1);
}

void focused_texture_table_before_publish(RcRegistryPosition at, VkPipelineBindPoint consumer) {
    if (!focused_table_overflow.pool || consumer != VK_PIPELINE_BIND_POINT_GRAPHICS ||
        !rc_registry_position_compare(at, (RcRegistryPosition){focused_table_overflow.scene, focused_table_overflow.ordinal})) return;
    if (!at.scene || vk_sync_handed_final_fence() >= at.scene ||
        focused_table_overflow.draws >= focused_table_overflow.limit ||
        (focused_table_overflow.scene && focused_table_overflow.scene != at.scene))
        rt_fatal("texture table fixture escaped one unsubmitted scene");
    const tex_t *source = focused_table_overflow.sources + (focused_table_overflow.draws & 1) * 2;
    focused_texture_cells(focused_table_overflow.pool, source, source + 1);
    if (focused_table_overflow.dirty_address) {
        focused_texture_table_stress_snapshot(focused_table_overflow.dirty_address,
                                               &focused_table_overflow.max_materials, &focused_table_overflow.max_nodes);
        focused_texture_table_stress_snapshot(focused_table_overflow.dirty_address2,
                                               &focused_table_overflow.max_materials, &focused_table_overflow.max_nodes);
    }
    focused_table_overflow.scene = at.scene;
    focused_table_overflow.ordinal = at.ordinal;
    focused_table_overflow.draws++;
}

void focused_texture_table_prefix_mutate(RcRegistryPosition at, uint64_t point) {
    if (!focused_table_overflow.pool || !point || at.scene != focused_table_overflow.scene ||
            at.ordinal != focused_table_overflow.ordinal || !focused_table_overflow.draws) return;
    const tex_t *replacement = focused_table_overflow.sources + (focused_table_overflow.draws & 1) * 2;
    focused_texture_cells(focused_table_overflow.pool, replacement, replacement + 1);
    focused_table_overflow.prefixes++;
    focused_table_overflow.first_unhanded = focused_table_overflow.draws - 1;
    const int continued_target = !focused_table_overflow.dirty_address &&
        focused_pressure_preserves(focused_table_overflow.first_unhanded);
    focused_table_overflow.continued_targets += continued_target;
    printf("focused-texture-table: prefix_mutation scene=%llu ordinal=%llu queue_point=%llu preserve_target=%d\n",
        (unsigned long long)at.scene, (unsigned long long)at.ordinal, (unsigned long long)point, continued_target);
    if ((focused_table_overflow.dirty_address || getenv("NX2NAVI_PROBE_TEXTURE_TABLE_EFFECT")) &&
        focused_table_overflow.prefixes == 1) {
        focused_table_overflow.first_prefix_draw = focused_table_overflow.first_unhanded;
        focused_table_overflow.first_prefix_ordinal = at.ordinal;
        focused_stress_arm_retry();
        focused_texture_effect_mutate();
    }
}

static struct {
    dpool_t *pool;
    const tex_t *successor;
    const GfxBackend *backend;
    const tex_t *direct;
    pool_t *remap_window;
    const pool_t *remap_provider;
    VkImage selected_image;
    uint64_t scene, ordinal;
    unsigned state;
} focused_table_retry;

static void focused_stress_arm_retry(void) {
    focused_table_retry.pool = focused_table_overflow.pool;
    focused_table_retry.successor = focused_table_overflow.sources + (focused_table_overflow.draws & 1) * 2;
    __atomic_store_n(&focused_table_retry.state, 1, __ATOMIC_RELEASE);
}

void focused_texture_table_retry_gate(RcRegistryPosition at, int defer, int requested, int unrecorded) {
    if (__atomic_load_n(&focused_table_retry.state, __ATOMIC_ACQUIRE) != 2 ||
        at.scene != focused_table_retry.scene || at.ordinal != focused_table_retry.ordinal) return;
    printf("focused-texture-table: retry_gate scene=%llu ordinal=%llu deferred=%d requested=%d unrecorded=%d\n",
           (unsigned long long)at.scene, (unsigned long long)at.ordinal, defer, requested, unrecorded);
}

void focused_texture_table_load_cut(RcRegistryPosition at, const VkRenderingInfo *rendering) {
    if (!focused_table_overflow.dirty_address || focused_table_overflow.prefixes != 1 ||
        rc_registry_position_compare(at, (RcRegistryPosition){focused_table_overflow.scene,
                                                             focused_table_overflow.first_prefix_ordinal})) return;
    focused_table_overflow.retry_render_begins++;
    if (rendering->colorAttachmentCount == 1 && rendering->pColorAttachments[0].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD)
        focused_table_overflow.retry_attachment_loads++;
}

static int focused_table_map(pool_t *window, const pool_t *physical) {
    const nvn_mapping_t request = {(const NVNmemoryPool *)(const void *)physical, 0, 0, 0x100000, 0, 0};
    Cpu cpu = {.x = {(uintptr_t)window, 1, (uintptr_t)&request}};
    nvnp_nvnMemoryPoolMapVirtual(&cpu);
    return cpu.x[0] != 0;
}

int focused_texture_table_defer(uint32_t id, int first_resolved, VkImage first_image, RcRegistryPosition at) {
    if (id != FP_HIGH || !first_resolved || !vk_exec_recording_fence() ||
        __atomic_load_n(&focused_table_retry.state, __ATOMIC_ACQUIRE) != 1) return 0;
    focused_table_retry.scene = at.scene;
    focused_table_retry.ordinal = at.ordinal;
    focused_table_retry.selected_image = first_image;
    __atomic_store_n(&focused_table_retry.state, 2, __ATOMIC_RELEASE);
    return 1;
}

void focused_texture_table_replay(uint64_t scene) {
    if (__atomic_load_n(&focused_table_retry.state, __ATOMIC_ACQUIRE) != 2 || scene != focused_table_retry.scene) return;
    if (focused_table_retry.remap_window) {
        if (!focused_table_retry.selected_image ||
            !focused_table_map(focused_table_retry.remap_window, focused_table_retry.remap_provider))
            rt_fatal("texture table fixture could not remap a real GPU source after its read");
    } else focused_texture_cells(focused_table_retry.pool, focused_table_retry.successor, focused_table_retry.successor + 1);
    if (focused_table_retry.direct) {
        const tex_t *source = focused_table_retry.direct;
        const uint32_t replacement = UINT32_C(0xff000000);
        if (nvn_swizzle(&source->d, 0, 0, &replacement, sizeof replacement, source->mem))
            rt_fatal("texture table fixture raw successor packing failed");
        focused_table_retry.backend->guest_written((uintptr_t)source->mem, source->L.size);
    }
    __atomic_store_n(&focused_table_retry.state, 3, __ATOMIC_RELEASE);
    printf("focused-texture-table: mutate-before-real-retry scene=%llu ordinal=%llu high=%u\n",
           (unsigned long long)scene, (unsigned long long)focused_table_retry.ordinal, FP_HIGH);
}

static uint64_t focused_table_clear_gpu(const GfxBackend *b, const tex_t *source, int green) {
    const p_clear_tex clear = {.tex = source, .r = {0, 0, 0, 1, 1, 1}, .mask = 15,
                              .c.f = {green ? 0.f : 1.f, green ? 1.f : 0.f, 0.f, 1.f}};
    _Alignas(8) uint8_t stream[512];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    end = put(end, OP_CLEAR_TEX, &clear, sizeof clear);
    put(end, OP_END, NULL, 0);
    const uint64_t handle = (uintptr_t)stream;
    const uint64_t fence = b->submit(&handle, 1);
    return fence && b->fence_wait(fence, UINT64_C(5000000000)) ? fence : 0;
}

static uint64_t focused_texture_mixed_submit(const GfxBackend *b, const prog_t *program, const dpool_t *table,
    const dpool_t *samplers, const tex_t *target, uint8_t *report) {
    SamplerRecording command = {0};
    if (sampler_record_begin(&command, target->pool, samplers)) return 0;
    const p_bind_handles direct = {.stage = FP_FRAGMENT_STAGE, .n = 1,
        .h = {FP_DIRECT | (uint64_t)FOCUSED_SAMPLER_CELL << 20}};
    command.cmd.cur = put(command.cmd.cur, OP_BIND_TEX, &direct, sizeof direct);
    sampler_draw_ops(&command, program, table, target, report);
    const uint64_t handle = sampler_record_end(&command);
    const uint64_t fence = handle ? b->submit(&handle, 1) : 0;
    sampler_record_finish(&command);
    return fence;
}

static uint64_t focused_texture_record(SamplerRecording *command, const dpool_t *samplers,
    const prog_t *program, const dpool_t *table, const tex_t *target, uint8_t *result) {
    if (sampler_record_begin(command, target->pool, samplers)) return 0;
    sampler_draw_ops(command, program, table, target, result);  // SetTexturePool uses the real front-end call.
    return sampler_record_end(command);
}

static int focused_texture_report_halves(const GfxBackend *b, uint8_t *report, const uint32_t colors[4], int cancel) {
    b->guest_read((uintptr_t)report, SP_BYTES);
    for (unsigned y = 0; y < SP_HEIGHT; ++y) {
        for (unsigned x = 0; x < SP_WIDTH; ++x) {
            uint32_t got;
            memcpy(&got, report + SP_GUARD + y * SP_PITCH + 4 * x, sizeof got);
            const uint32_t wanted = cancel ? UINT32_C(0xd4d4d4d4) : colors[2 * (y >= SP_HEIGHT / 2) + (x >= SP_WIDTH / 2)];
            int equal = got == wanted;
            if (wanted == UINT32_C(0xff808080) && (got >> 24) == 255) {
                equal = 1;
                for (unsigned c = 0; c < 3; c++) {
                    unsigned component = (got >> (8 * c)) & 255u;
                    if (component != 127 && component != 128) equal = 0;
                }
            }
            CHECK(equal, "actual high/low texture-table pixel %u,%u got=%#x wanted=%#x", x, y, got, wanted);
        }
        for (unsigned x = 4 * SP_WIDTH; x < SP_PITCH; ++x)
            CHECK(report[SP_GUARD + y * SP_PITCH + x] == 0xd4, "actual texture-table row guard");
    }
    for (unsigned index = 0; index < SP_GUARD; ++index)
        CHECK(report[index] == 0xd4 && report[SP_BYTES - 1 - index] == 0xd4, "texture-table outer report guard");
    return 0;
}

static int focused_texture_report(const GfxBackend *b, uint8_t *report, uint32_t low, uint32_t high, int cancel) {
    const uint32_t colors[4] = {low, high, low, high};
    return focused_texture_report_halves(b, report, colors, cancel);
}

static int focused_texture_compute(const GfxBackend *b, const pool_t *pool, const dpool_t *table, const dpool_t *samplers,
    uint8_t *report, uint32_t low, uint32_t high, uint64_t *recorded) {
    const GfxShader *module = gfx_shader_own(focused_texture_array_spv,
        sizeof focused_texture_array_spv / sizeof *focused_texture_array_spv,
        "{\"key\":\"focused-image-table-array-cs\",\"stage\":\"cs\",\"cbufs\":[],\"images\":[],\"textures\":["
        "{\"binding\":1,\"type\":259,\"array\":32768,\"pool\":1,\"separate\":true},"
        "{\"binding\":2,\"array\":4096,\"pool\":2,\"separate\":true}],"
        "\"sbufs\":[{\"binding\":3,\"slot\":0,\"cb_slot\":0,\"cb_offset\":196,\"flags\":1}]}");
    CHECK(module, "real compute array sampled texture and typed writable SSBO reflection");
    prog_t definition = {.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 1};
    uint8_t control[0x880] = {0}, code[0x80] = {0};
    const uint32_t stage = FP_COMPUTE_STAGE, bytes = sizeof code;
    memcpy(control + 0x704, &bytes, sizeof bytes);
    memcpy(control + 0x714, &stage, sizeof stage);
    definition.sd[0] = (NVNshaderData){.data = (uintptr_t)code, .control = control};
    vk_exec_probe_shader(control, module);

    const size_t size = FP_COMPUTE_BODY + 2 * FP_COMPUTE_GUARD;
    memset(report, 0xd4, size);
    b->guest_written((uintptr_t)report, size);
    SamplerRecording command = {0};
    if (sampler_record_begin(&command, pool, samplers)) return 1;
    Cpu pool_args = {.x = {(uintptr_t)&command.cmd, (uintptr_t)table}};
    nvnp_nvnCommandBufferSetTexturePool(&pool_args);
    const p_bind_program program = {&definition, 1 << FP_COMPUTE_STAGE};
    const p_bind_buf output = {.stage = FP_COMPUTE_STAGE, .index = 0,
        .addr = (uintptr_t)(report + FP_COMPUTE_GUARD), .size = FP_COMPUTE_BODY};
    const p_dispatch dispatch = {.x = 2, .y = 1, .z = 1};
    uint8_t *end = put(command.cmd.cur, OP_BIND_PROGRAM, &program, sizeof program);
    end = put(end, OP_BIND_SSBO, &output, sizeof output);
    command.cmd.cur = put(end, OP_DISPATCH, &dispatch, sizeof dispatch);
    const uint64_t handle = sampler_record_end(&command);
    *recorded = handle ? b->submit(&handle, 1) : 0;
    CHECK(*recorded && b->fence_wait(*recorded, UINT64_C(5000000000)), "actual array sampled compute finished");
    sampler_record_finish(&command);

    b->guest_read((uintptr_t)report, size);
    for (uint32_t pixel = 0; pixel < FP_COMPUTE_PIXELS; pixel++) {
        uint32_t expected = pixel < FP_COMPUTE_PIXELS / 2 ? low : high;
        for (uint32_t channel = 0; channel < 4; channel++) {
            uint32_t actual;
            uint32_t value = (expected >> (8 * channel)) & 255u;
            CHECK(value == 0 || value == 255, "exact UNORM endpoint in compute oracle");
            memcpy(&actual, report + FP_COMPUTE_GUARD + (4 * pixel + channel) * sizeof actual, sizeof actual);
            uint32_t wanted = value ? UINT32_C(0x3f800000) : 0;
            CHECK(actual == wanted, "compute array pixel %u channel %u got=%#x wanted=%#x", pixel, channel, actual, wanted);
        }
    }
    for (uint32_t i = 0; i < FP_COMPUTE_GUARD; i++)
        CHECK(report[i] == 0xd4 && report[size - 1 - i] == 0xd4, "compute array output did not change adjacent bytes");
    return 0;
}

static int focused_texture_overflow(const GfxBackend *b, pool_t *memory, dpool_t *table, dpool_t *samplers,
    const prog_t *program, const tex_t *sources, const uint32_t *colors, int discard) {
    tex_t targets[FP_OVERFLOW];
    uint8_t *reports[FP_OVERFLOW];
    for (uint32_t i = 0; i < FP_OVERFLOW; i++) {
        init_tex(&targets[i], memory, 0x30000 + i * 0x1000, NVN_FORMAT_RGBA8);
        targets[i].serial = nvn_new_serial();
        targets[i].d.width = SP_WIDTH;
        targets[i].d.height = SP_HEIGHT;
        nvn_tex_layout(&targets[i].d, &targets[i].L);
        reports[i] = memory->mem + 0x100000 + i * 0x1000;
        sampler_report_seed(b, reports[i]);
    }
    for (uint32_t id = 32; id < 32 + FP_BULK; ++id) focused_texture_cell(table, id, &sources[4 + (id & 1)]);
    SamplerRecording warm_recording = {0};
    const uint64_t warm_handle = focused_texture_record(&warm_recording, samplers, program, table, &targets[0], reports[0]);
    const uint64_t warm = warm_handle ? b->submit(&warm_handle, 1) : 0;
    CHECK(warm && b->fence_wait(warm, UINT64_C(5000000000)), "first actual high-population publication completed");
    sampler_record_finish(&warm_recording);
    sampler_report_seed(b, reports[0]);
    SamplerRecording command = {0};
    if (sampler_record_begin(&command, memory, samplers)) return 1;
    for (uint32_t i = 0; i < FP_OVERFLOW; i++) {
        const int preserve = focused_pressure_preserves(i);
        const p_scissor clip = {0, preserve ? SP_HEIGHT / 2 : 0, SP_WIDTH, SP_HEIGHT / 2};
        sampler_draw_clipped(&command, program, table, &targets[i - preserve], reports[i], &clip, preserve);
    }
    const uint64_t handle = sampler_record_end(&command);
    CHECK(handle, "original recording with more real image publications than usual physical sets");
    focused_table_overflow = (typeof(focused_table_overflow)){.pool = table, .sources = sources, .limit = FP_OVERFLOW};
    sampler_probe_discard = discard;
    const uint64_t fence = b->submit(&handle, 1);
    const int completed = fence && b->fence_wait(fence, UINT64_C(5000000000));
    focused_table_overflow.pool = NULL;
    CHECK(completed && focused_table_overflow.scene == fence && focused_table_overflow.draws == FP_OVERFLOW &&
        focused_table_overflow.prefixes && focused_table_overflow.continued_targets &&
        (!discard || sampler_probe_canceled_fence == fence), "one actual recorded scene completed all alternating publications");
    sampler_record_finish(&command);
    for (uint32_t i = 0; i < FP_OVERFLOW; i++) {
        const int preserve = focused_pressure_preserves(i);
        const uint32_t *top = colors + 2 * ((i - preserve) & 1), *bottom = colors + 2 * (i & 1);
        const uint32_t clear = 0xff00ff00;
        const uint32_t expected[4] = {top[0], top[1], preserve ? bottom[0] : clear, preserve ? bottom[1] : clear};
        // Each prefix is triggered by the first draw after the previous bank is full. The final
        // one through four recorded draws are in the unhanded tail when this mode cancels it.
        int canceled = discard && i >= focused_table_overflow.first_unhanded;
        if (focused_texture_report_halves(b, reports[i], expected, canceled)) return 1;
        b->texture_release(&targets[i]);
    }
    printf("focused-texture-table: overflow scene=%llu warm=%llu draws=%u active=%u prefixes=%u canceled=%d tail=%u pixels=%u\n",
           (unsigned long long)fence, (unsigned long long)warm, FP_OVERFLOW, FP_BULK + 2,
           focused_table_overflow.prefixes, discard, FP_OVERFLOW - focused_table_overflow.first_unhanded,
           (discard ? focused_table_overflow.first_unhanded : FP_OVERFLOW) * SP_WIDTH * SP_HEIGHT);
    return 0;
}

static int focused_texture_event(const GfxBackend *b, pool_t *memory, dpool_t *table, dpool_t *samplers,
    const prog_t *program, const tex_t *sources, const uint32_t *colors, tex_t *target, uint8_t **reports) {
    ev_t event = {0};
    const ev_builder_t builder = {memory, 0x6f000};
    memset(memory->mem + 0x6f000, 0, sizeof(uint32_t));
    Cpu args = {.x = {(uintptr_t)&event, (uintptr_t)&builder}};
    nvnp_nvnEventInitialize(&args);
    CHECK(args.x[0], "actual NVN event in original CPU-visible storage");
    args = (Cpu){.x = {(uintptr_t)&event, NVN_EVENT_SIGNAL_MODE_WRITE, 0}};
    nvnp_nvnEventSignal(&args);
    focused_texture_cells(table, &sources[0], &sources[1]);
    sampler_report_seed(b, reports[0]);
    sampler_report_seed(b, reports[1]);
    SamplerRecording held = {0};
    if (sampler_record_begin(&held, memory, samplers)) return 1;
    args = (Cpu){.x = {(uintptr_t)&held.cmd, (uintptr_t)table}};
    nvnp_nvnCommandBufferSetTexturePool(&args);
    args = (Cpu){.x = {(uintptr_t)&held.cmd, (uintptr_t)&event, NVN_EVENT_WAIT_MODE_EQUAL, 1}};
    nvnp_nvnCommandBufferWaitEvent(&args);
    sampler_draw_ops(&held, program, NULL, &target[0], reports[0]); // No later texture-pool command to restore state.
    const uint64_t held_handle = sampler_record_end(&held);
    CHECK(held_handle, "real original texture pool followed by an original event wait");
    unsigned queues[2] = {0};
    gfx_submit_queue = (uintptr_t)&queues[0];
    const uint64_t stopped = b->submit(&held_handle, 1);
    gfx_submit_queue = 0;
    CHECK(stopped && b->fence_wait(stopped, UINT64_C(5000000000)) &&
          !focused_texture_report(b, reports[0], 0, 0, 1), "no sample issued past the unsignaled original event");
    sampler_record_finish(&held); // Even the original recording retires while the runtime owns its continuation.
    args = (Cpu){.x = {(uintptr_t)table}};
    nvnp_nvnTexturePoolFinalize(&args);
    if (focused_texture_open(table, memory)) return 1;
    focused_texture_cells(table, &sources[2], &sources[3]);

    args = (Cpu){.x = {(uintptr_t)&event, NVN_EVENT_SIGNAL_MODE_WRITE, 1}};
    nvnp_nvnEventSignal(&args);
    _Alignas(8) uint8_t wake[32];
    put(put(wake, OP_BEGIN, NULL, 0), OP_END, NULL, 0);
    const uint64_t wake_handle = (uintptr_t)wake;
    gfx_submit_queue = (uintptr_t)&queues[1];
    const uint64_t resumed = b->submit(&wake_handle, 1);
    gfx_submit_queue = 0;
    CHECK(resumed > stopped && b->fence_wait(resumed, UINT64_C(5000000000)) &&
          !focused_texture_report(b, reports[0], colors[0], colors[1], 0),
          "original earlier pool survived event resume and same-pointer reinitialization");
    const uint64_t next = sampler_probe_draw(b, program, table, samplers, &target[1], reports[1]);
    CHECK(next > resumed && b->fence_wait(next, UINT64_C(5000000000)) &&
          !focused_texture_report(b, reports[1], colors[2], colors[3], 0), "later draw reads the new original pool only");
    args = (Cpu){.x = {(uintptr_t)&event}};
    nvnp_nvnEventFinalize(&args);
    printf("focused-texture-table: event stopped_scene=%llu resumed_scene=%llu next_scene=%llu guarded=1\n",
           (unsigned long long)stopped, (unsigned long long)resumed, (unsigned long long)next);
    return 0;
}

static int focused_texture_mixed(const GfxBackend *b, pool_t *memory, dpool_t *table, dpool_t *samplers,
    const GfxShader *vs, const tex_t *sources, const uint32_t *colors, tex_t *target, uint8_t **reports) {
    const GfxShader *module = gfx_shader_own(focused_texture_mixed_spv,
        sizeof focused_texture_mixed_spv / sizeof *focused_texture_mixed_spv,
        "{\"key\":\"focused-table-mixed-cpu-fs\",\"stage\":\"ps\",\"cbufs\":[],\"sbufs\":[],\"images\":[],\"textures\":["
        "{\"binding\":1,\"type\":3,\"array\":32768,\"pool\":1,\"separate\":true},"
        "{\"binding\":2,\"array\":4096,\"pool\":2,\"separate\":true},"
        "{\"binding\":3,\"type\":3,\"cbuf_slot\":2,\"handle\":8}]}");
    CHECK(module, "real fragment directly samples a separate original CPU material before the pooled table bind");
    prog_t program = {.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 2};
    uint8_t control[2][0x880] = {0}, code[2][0x80] = {0};
    for (uint32_t stage = 0; stage < 2; ++stage) {
        const uint32_t size = sizeof code[stage];
        memcpy(control[stage] + 0x704, &size, sizeof size);
        memcpy(control[stage] + 0x714, &stage, sizeof stage);
        program.sd[stage] = (NVNshaderData){.data = (uintptr_t)code[stage], .control = control[stage]};
        vk_exec_probe_shader(control[stage], stage == FP_FRAGMENT_STAGE ? module : vs);
    }
    tex_t direct;
    init_tex(&direct, memory, 0x1e000, NVN_FORMAT_RGBA8);
    direct.serial = nvn_new_serial();
    direct.d.width = direct.d.height = 1;
    nvn_tex_layout(&direct.d, &direct.L);
    const uint32_t original = UINT32_C(0xff0000ff);
    CHECK(!nvn_swizzle(&direct.d, 0, 0, &original, sizeof original, direct.mem), "known direct material before table defer");
    b->guest_written((uintptr_t)direct.mem, direct.L.size);
    focused_texture_cell(table, FP_DIRECT, &direct);
    focused_texture_cells(table, &sources[0], &sources[1]);
    sampler_report_seed(b, reports[0]);
    sampler_report_seed(b, reports[1]);
    focused_table_retry = (typeof(focused_table_retry)){.pool = table, .successor = &sources[2], .backend = b, .direct = &direct};
    __atomic_store_n(&focused_table_retry.state, 1, __ATOMIC_RELEASE);
    const uint64_t held = focused_texture_mixed_submit(b, &program, table, samplers, &target[0], reports[0]);
    CHECK(held && b->fence_wait(held, UINT64_C(5000000000)) && focused_table_retry.scene == held &&
          __atomic_load_n(&focused_table_retry.state, __ATOMIC_ACQUIRE) == 3 &&
          !focused_texture_report(b, reports[0], colors[0], colors[1], 0),
          "real mixed draw resumed once with held direct alpha and old dynamic low/high colors");
    const uint64_t next = focused_texture_mixed_submit(b, &program, table, samplers, &target[1], reports[1]);
    CHECK(next > held && b->fence_wait(next, UINT64_C(5000000000)) &&
          !focused_texture_report(b, reports[1], colors[2] & UINT32_C(0xffffff), colors[3] & UINT32_C(0xffffff), 0),
          "later read selects rewritten direct bytes and new dynamic low/high colors");
    focused_table_retry.direct = NULL;
    b->texture_release(&direct);
    printf("focused-texture-table: mixed resumed_scene=%llu next_scene=%llu ordinal=%llu direct=%u guarded=1\n",
           (unsigned long long)held, (unsigned long long)next, (unsigned long long)focused_table_retry.ordinal, FP_DIRECT);
    return 0;
}

static uint64_t cold_refusal_address, cold_measured_delay_address;
static unsigned cold_refusals;

int focused_texture_table_capacity_refusal(uint64_t address) {
    if (address == cold_measured_delay_address) {
        cold_measured_delay_address = 0;
        plat_sleep_ms(3);
    }
    if (address != cold_refusal_address || !cold_refusals) return 0;
    cold_refusals--;
    return 1;
}

static int focused_texture_cold_policy(const GfxBackend *b, pool_t *memory, dpool_t *table,
    dpool_t *samplers, const prog_t *program, tex_t *target, uint8_t *report) {
    enum { COUNT = 620, FIRST = 42 };
    const uint32_t colors[] = {UINT32_C(0xff8a311c), UINT32_C(0xffdb9035)};
    const uint32_t dummy = UINT32_C(0xff808080);
    tex_t *textures = calloc(COUNT, sizeof *textures);
    CHECK(textures, "authored cold pool fixture metadata");
    // One real low image, a large burst of independent stored images, and the real high selection last.
    for (uint32_t i = 0; i < COUNT; i++) {
        tex_t *tex = &textures[i];
        init_tex(tex, memory, 0x70000 + i * 0x400, NVN_FORMAT_RGBA8);
        tex->serial = nvn_new_serial();
        tex->d.width = tex->d.height = 1;
        nvn_tex_layout(&tex->d, &tex->L);
        CHECK(tex->L.size <= 0x400 && !nvn_swizzle(&tex->d, 0, 0, &colors[i == COUNT - 1], sizeof(uint32_t), tex->mem),
              "independent stored texture %u", i);
        b->guest_written((uintptr_t)tex->mem, tex->L.size);
        const int id = !i ? FP_LOW : i == COUNT - 1 ? FP_HIGH : FIRST + (int)i;
        focused_texture_cell(table, id, tex);
    }
    cold_measured_delay_address = (uintptr_t)textures[0].mem;
    cold_refusal_address = (uintptr_t)textures[COUNT - 1].mem;
    cold_refusals = 1;
    __atomic_store_n(&gfx_counters.frames, 70, __ATOMIC_RELAXED);
    uint64_t scenes[4];
    for (unsigned i = 0; i < 4; ++i) {
        if (i == 2 || i == 3) __atomic_fetch_add(&gfx_counters.frames, 1, __ATOMIC_RELAXED);
        sampler_report_seed(b, report);
        scenes[i] = sampler_probe_draw(b, program, table, samplers, target, report);
        CHECK(scenes[i] && b->fence_wait(scenes[i], UINT64_C(5000000000)) &&
              !focused_texture_report(b, report, colors[0], i == 3 ? colors[1] : dummy, 0),
              "complete original cold table produced expected guarded pixels on attempt %u", i);
        CHECK(cold_refusals == (i < 2), "required budget held the unscheduled high cell, then native preparation retried");
    }
    printf("focused-texture-table: budget initial=%llu same_frame=%llu capacity=%llu recovered=%llu active=%u guarded=1\n",
           (unsigned long long)scenes[0], (unsigned long long)scenes[1],
           (unsigned long long)scenes[2], (unsigned long long)scenes[3], COUNT);
    cold_refusal_address = 0;
    for (unsigned i = 0; i < COUNT; i++) b->texture_release(&textures[i]);
    free(textures);
    return 0;
}

uint64_t focused_texture_marks_state(const tex_t *, int);

static int focused_texture_mark_scope(const GfxBackend *b, pool_t *memory, dpool_t *table, dpool_t *samplers,
    const prog_t *program, tex_t *target, uint8_t *report) {
    enum { UNUSED = 33 };
    const uint32_t colors[] = {UINT32_C(0xff123489), UINT32_C(0xff78aa17), UINT32_C(0xffd09920),
                               UINT32_C(0xff793ac1), UINT32_C(0xffb27543)};
    tex_t source[5], variants[5];
    __atomic_store_n(&gfx_counters.frames, 20, __ATOMIC_RELAXED);
    for (unsigned i = 0; i < 5; ++i) {
        tex_t *t = &source[i];
        init_tex(t, memory, 0x70000 + i * 0x1000, NVN_FORMAT_RGBA8);
        t->serial = nvn_new_serial();
        t->d.width = t->d.height = 1;
        nvn_tex_layout(&t->d, &t->L);
        CHECK(!nvn_swizzle(&t->d, 0, 0, &colors[i], sizeof(uint32_t), t->mem), "raw legacy marker source");
        b->guest_written((uintptr_t)t->mem, t->L.size);
        // Make a second interpretation of these same raw bytes. The real ordinary immutable
        // material path excludes aliases, so the selected texture is a normal disuse candidate.
        variants[i] = *t;
        variants[i].serial = nvn_new_serial();
        variants[i].d.swizzle_r = NVN_TEXTURE_SWIZZLE_G;
        CHECK(vk_texture_get(&variants[i]) && vk_texture_get(t) && focused_texture_marks_state(t, 3),
              "real CPU-backed alias with eligible non-material selected view at slot %u", i);
    }
    focused_texture_cells(table, &source[0], &source[1]);
    focused_texture_cell(table, UNUSED, &source[2]);
    __atomic_store_n(&gfx_counters.frames, 9001, __ATOMIC_RELAXED);
    sampler_report_seed(b, report);
    const uint64_t earlier = sampler_probe_draw(b, program, table, samplers, target, report);
    CHECK(earlier && b->fence_wait(earlier, UINT64_C(5000000000)) &&
          !focused_texture_report(b, report, colors[0], colors[1], 0), "actual original marked samples before pool reuse");
    Cpu done = {.x = {(uintptr_t)table}};
    nvnp_nvnTexturePoolFinalize(&done);
    if (focused_texture_open(table, memory)) return 1;
    focused_texture_cells(table, &source[3], &source[4]);
    focused_texture_cell(table, UNUSED, &source[2]);
    sampler_report_seed(b, report);
    sampler_probe_discard = 1;
    const uint64_t canceled = sampler_probe_draw(b, program, table, samplers, target, report);
    CHECK(canceled > earlier && sampler_probe_canceled_fence == canceled && sampler_probe_discarded &&
          b->fence_wait(canceled, UINT64_C(5000000000)) &&
          !focused_texture_report(b, report, 0, 0, 1) && focused_texture_marks_state(&source[3], 0) == 20,
          "known-unhanded marked draw cannot credit the successor or touch its readback");
    sampler_report_seed(b, report);
    const uint64_t later = sampler_probe_draw(b, program, table, samplers, target, report);
    CHECK(later > earlier && b->fence_wait(later, UINT64_C(5000000000)) &&
          !focused_texture_report(b, report, colors[3], colors[4], 0), "later real pool receives different selected images");
    CHECK(focused_texture_marks_state(&source[0], 0) == 9001 &&
          focused_texture_marks_state(&source[1], 0) == 9001 &&
          focused_texture_marks_state(&source[2], 0) == 20 &&
          focused_texture_marks_state(&source[3], 0) == 20 &&
          focused_texture_marks_state(&source[4], 0) == 20,
          "old sealed scope credits only its exact sampled cells across original pool reinitialization");

    sampler_report_seed(b, report);
    const uint64_t harvested = sampler_probe_draw(b, program, table, samplers, target, report);
    CHECK(harvested > later && b->fence_wait(harvested, UINT64_C(5000000000)) &&
          !focused_texture_report(b, report, colors[3], colors[4], 0) &&
          focused_texture_marks_state(&source[3], 0) == 9001 &&
          focused_texture_marks_state(&source[4], 0) == 9001,
          "healthy rollover periodically consumes the actual new named readback");
    CHECK(focused_texture_marks_state(&source[2], 1) &&
          focused_texture_marks_state(&source[0], 3) && focused_texture_marks_state(&source[3], 3),
          "production disuse selection retires the unsampled eligible cell and preserves used images");
    uint64_t reclaim = 0;
    for (unsigned pass = 0; pass < 5 && !focused_texture_marks_state(&source[2], 4); pass++) {
        sampler_report_seed(b, report);
        reclaim = sampler_probe_draw(b, program, table, samplers, target, report);
        CHECK(reclaim > harvested && b->fence_wait(reclaim, UINT64_C(5000000000)) &&
              !focused_texture_report(b, report, colors[3], colors[4], 0), "typed sets advance through real physical custody");
    }
    CHECK(reclaim && focused_texture_marks_state(&source[2], 2),
          "unused physical image genuinely reclaimed with hold for its original bytes");
    printf("focused-texture-table: marks earlier=%llu canceled=%llu later=%llu harvested=%llu reclaimed=%llu unused=%u guarded=1\n",
           (unsigned long long)earlier, (unsigned long long)canceled, (unsigned long long)later,
           (unsigned long long)harvested, (unsigned long long)reclaim, UNUSED);
    for (unsigned i = 0; i < 5; ++i) {
        b->texture_release(&source[i]);
        b->texture_release(&variants[i]);
    }
    return 0;
}

#include "focused_texture_stress_probe.inc"
#include "focused_texture_effect_probe.inc"

static int focused_texture_table_remap(const GfxBackend *b, uint8_t *guest, pool_t *memory,
    dpool_t *original, dpool_t *sampler, const prog_t *program, const tex_t *right,
    const tex_t *target, uint8_t *report, uint32_t right_color) {
    pool_t physical[2] = {
        {.magic = NVN_POOL_MAGIC, .flags = 0x18c, .mem = guest + 0x900000, .game_mem = guest + 0x900000, .size = 0x100000},
        {.magic = NVN_POOL_MAGIC, .flags = 0x18c, .mem = guest + 0xa00000, .game_mem = guest + 0xa00000, .size = 0x100000},
    };
    pool_t window = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1,
                     .mem = (uint8_t *)(uintptr_t)RT_GPU_VA_BASE, .size = 0x100000};
    CHECK(b->pool_init(&physical[0]) && b->pool_init(&physical[1]) && b->pool_init(&window) &&
          focused_table_map(&window, &physical[0]), "normal GPU virtual pool and first real NVN mapping");
    tex_t device;
    init_tex(&device, &window, 0x10200, NVN_FORMAT_RGBA8);
    device.serial = nvn_new_serial();
    device.d.width = device.d.height = 1;
    nvn_tex_layout(&device.d, &device.L);
    focused_texture_cells(original, &device, right);
    VkNativeMapping first, second, last;
    CHECK(vk_native_mapping_capture(&device, &first) && focused_table_clear_gpu(b, &device, 0),
          "actual first affine placement and complete clear");
    const uint64_t old = sampler_probe_draw(b, program, original, sampler, target, report);
    CHECK(old && b->fence_wait(old, UINT64_C(5000000000)) &&
          !focused_texture_report(b, report, UINT32_C(0xff0000ff), right_color, 0), "first original GPU sample");

    CHECK(focused_table_map(&window, NULL), "ordinary actual GPU unmap while registrations remain live");
    sampler_report_seed(b, report);
    const uint64_t gap = sampler_probe_draw(b, program, original, sampler, target, report);
    CHECK(gap > old && b->fence_wait(gap, UINT64_C(5000000000)) &&
          !focused_texture_report(b, report, UINT32_C(0xff808080), right_color, 0), "unmapped slot takes its actual typed default");

    CHECK(focused_table_map(&window, &physical[1]) && vk_native_mapping_capture(&device, &second) &&
          second.interval.mapping != first.interval.mapping && second.interval.range.backing != first.interval.range.backing &&
          focused_table_clear_gpu(b, &device, 1), "same registration over a newly initialized physical backing");
    sampler_report_seed(b, report);
    const uint64_t before = sampler_probe_draw(b, program, original, sampler, target, report);
    CHECK(before > gap && b->fence_wait(before, UINT64_C(5000000000)) &&
          !focused_texture_report(b, report, UINT32_C(0xff00ff00), right_color, 0), "original read observes legal pre-read remap");

    dpool_t pending = {0};
    if (focused_texture_open(&pending, memory)) return 1;
    focused_texture_cells(&pending, &device, right);
    sampler_report_seed(b, report);
    focused_table_retry.remap_window = &window;
    focused_table_retry.remap_provider = &physical[0];
    __atomic_store_n(&focused_table_retry.state, 1, __ATOMIC_RELEASE);
    const uint64_t paused = sampler_probe_draw(b, program, &pending, sampler, target, report);
    CHECK(paused > before && b->fence_wait(paused, UINT64_C(5000000000)) &&
          __atomic_load_n(&focused_table_retry.state, __ATOMIC_ACQUIRE) == 3 && focused_table_retry.scene == paused &&
          focused_table_retry.selected_image && vk_native_mapping_capture(&device, &last) &&
          last.interval.mapping != second.interval.mapping && last.interval.range.backing == first.interval.range.backing &&
          !focused_texture_report(b, report, UINT32_C(0xff00ff00), right_color, 0),
          "genuine remap after earlier selected GPU view preserves the original read through replay");
    focused_table_retry.remap_window = NULL;

    CHECK(focused_table_clear_gpu(b, &device, 0), "actual new provider is initialized before later read");
    sampler_report_seed(b, report);
    const uint64_t following = sampler_probe_draw(b, program, &pending, sampler, target, report);
    CHECK(following > paused && b->fence_wait(following, UINT64_C(5000000000)) &&
          !focused_texture_report(b, report, UINT32_C(0xff0000ff), right_color, 0), "later original read uses the replacement backing");
    printf("focused-texture-table: remap old=%llu gap=%llu before=%llu paused=%llu following=%llu old_mapping=%llu "
        "before_mapping=%llu following_mapping=%llu held=%p ordinal=%llu pixels=%u\n", (unsigned long long)old,
        (unsigned long long)gap, (unsigned long long)before, (unsigned long long)paused, (unsigned long long)following,
        (unsigned long long)first.interval.mapping, (unsigned long long)second.interval.mapping,
        (unsigned long long)last.interval.mapping, (void *)focused_table_retry.selected_image,
        (unsigned long long)focused_table_retry.ordinal, 5 * SP_WIDTH * SP_HEIGHT);
    Cpu done = {.x = {(uintptr_t)&pending}};
    nvnp_nvnTexturePoolFinalize(&done);
    b->texture_release(&device);
    b->pool_fini(&window);
    b->pool_fini(&physical[1]);
    b->pool_fini(&physical[0]);
    return 0;
}

static int focused_texture_table_test(const GfxBackend *b, uint8_t *guest) {
    static const uint32_t colors[4] = {0xff0000ff, 0xffff0000, 0xff00ff00, 0xff00ffff};
    const int mark_test = getenv("NX2NAVI_PROBE_TEXTURE_TABLE_MARKS") != NULL;
    const int effect_test = getenv("NX2NAVI_PROBE_TEXTURE_TABLE_EFFECT") != NULL;
    const GfxShader *modules[2] = {
        effect_test ? gfx_shader_own(focused_table_effect_vertex_spv,
            sizeof focused_table_effect_vertex_spv / sizeof *focused_table_effect_vertex_spv,
            "{\"key\":\"focused-table-effect-vs\",\"stage\":\"vs\",\"textures\":[],\"images\":[],"
            "\"cbufs\":[{\"binding\":4,\"slot\":0}],\"sbufs\":[{\"binding\":2,\"cb_slot\":0,\"cb_offset\":68,\"flags\":0},"
            "{\"binding\":3,\"cb_slot\":0,\"cb_offset\":72,\"flags\":1}]}"
        ) : gfx_shader_own(hdr_fullscreen_spv, sizeof hdr_fullscreen_spv / sizeof *hdr_fullscreen_spv,
            "{\"key\":\"focused-image-table-vs\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}"),
        gfx_shader_own(mark_test ? focused_texture_marked_spv : focused_texture_table_spv,
            sizeof focused_texture_table_spv / sizeof *focused_texture_table_spv,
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
    tex_t source[6], target[3];
    for (unsigned i = 0; i < 4; ++i) {
        init_tex(&source[i], &pool, 0x10000 + i * 0x1000, NVN_FORMAT_RGBA8);
        source[i].serial = nvn_new_serial();
        source[i].d.width = source[i].d.height = 1;
        nvn_tex_layout(&source[i].d, &source[i].L);
        CHECK(!nvn_swizzle(&source[i].d, 0, 0, &colors[i], sizeof colors[i], source[i].mem),
              "independent authored texture color %u", i);
        b->guest_written((uintptr_t)source[i].mem, source[i].L.size);
    }
    for (unsigned i = 0; i < 2; i++) {
        tex_t *array = &source[4 + i];
        init_tex(array, &pool, 0x16000 + i * 0x2000, NVN_FORMAT_RGBA8);
        array->serial = nvn_new_serial();
        array->d.width = array->d.height = 1;
        array->d.depth = 2;
        array->d.target = NVN_TEXTURE_TARGET_2D_ARRAY;
        nvn_tex_layout(&array->d, &array->L);
        for (unsigned layer = 0; layer < 2; layer++)
            CHECK(!nvn_swizzle(&array->d, 0, layer, &colors[i + 2 * layer], sizeof(uint32_t), array->mem),
                "independent native array texture %u layer %u", i, layer);
        b->guest_written((uintptr_t)array->mem, array->L.size);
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

    const int pressure_only = getenv("NX2NAVI_PROBE_TEXTURE_TABLE_PRESSURE_ONLY") != NULL;
    const int remap_test = getenv("NX2NAVI_PROBE_TEXTURE_TABLE_REMAP") != NULL;
    const int stress = getenv("NX2NAVI_PROBE_TEXTURE_TABLE_STRESS") != NULL;
    if (mark_test || pressure_only || remap_test || stress || effect_test || getenv("NX2NAVI_PROBE_TEXTURE_TABLE_COLD_POLICY")) {
        int bad;
        if (mark_test) bad = focused_texture_mark_scope(b, &pool, &table, &sampler, &program, &target[0], reports[0]);
        else if (effect_test) bad = focused_texture_effect_inputs(b, guest, &pool, &table, &sampler, &program,
                                    source, &target[0], colors);
        else if (stress) bad = focused_texture_table_stress(b, guest, &pool, &table, &sampler, &program, source, &target[0], colors);
        else if (remap_test) bad = focused_texture_table_remap(b, guest, &pool, &table, &sampler, &program,
                                    &source[1], &target[0], reports[0], colors[1]);
        else if (pressure_only) {
            focused_texture_cells(&table, &source[0], &source[1]);
            bad = focused_texture_overflow(b, &pool, &table, &sampler, &program, source, colors,
                getenv("NX2NAVI_PROBE_TEXTURE_TABLE_PREFIX_CANCEL") != NULL);
        } else bad = focused_texture_cold_policy(b, &pool, &table, &sampler, &program, &target[0], reports[0]);
        Cpu done = {.x = {(uintptr_t)&table}};
        nvnp_nvnTexturePoolFinalize(&done);
        sampler_pool_finalize(&sampler);
        for (unsigned i = 0; i < 6; ++i) b->texture_release(&source[i]);
        for (unsigned i = 0; i < 3; ++i) b->texture_release(&target[i]);
        b->pool_fini(&pool);
        return bad;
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

    focused_texture_cells(&table, &source[4], &source[5]);
    sampler_report_seed(b, reports[0]);
    const uint64_t array_graphics = sampler_probe_draw(b, &program, &table, &sampler, &target[0], reports[0]);
    CHECK(array_graphics > abandoned && b->fence_wait(array_graphics, UINT64_C(5000000000)) &&
          !focused_texture_report(b, reports[0], colors[0], colors[1], 0), "graphics bound 2D views of both array cells");
    uint64_t array_compute;
    if (focused_texture_compute(b, &pool, &table, &sampler, base + 0x55000,
        colors[2], colors[3], &array_compute)) return 1;
    CHECK(array_compute > array_graphics, "same original array population used typed compute sampled views");
    printf("focused-texture-table: typed graphics_scene=%llu compute_scene=%llu graphics_binding=2 compute_binding=3 pixels=%u\n",
           (unsigned long long)array_graphics, (unsigned long long)array_compute, SP_WIDTH * SP_HEIGHT + FP_COMPUTE_PIXELS);
    dpool_t pressure_table = {0};
    if (focused_texture_open(&pressure_table, &pool)) return 1;
    focused_texture_cells(&pressure_table, &source[0], &source[1]);
    if (focused_texture_overflow(b, &pool, &pressure_table, &sampler, &program, source, colors,
        getenv("NX2NAVI_PROBE_TEXTURE_TABLE_PREFIX_CANCEL") != NULL)) return 1;
    Cpu pressure_done = {.x = {(uintptr_t)&pressure_table}};
    nvnp_nvnTexturePoolFinalize(&pressure_done);

    dpool_t sparse = {0};
    if (focused_texture_open(&sparse, &pool)) return 1;
    focused_texture_cell(&sparse, FP_LOW, &source[0]);
    sampler_report_seed(b, reports[0]);
    const uint64_t defaults = sampler_probe_draw(b, &program, &sparse, &sampler, &target[0], reports[0]);
    CHECK(defaults && b->fence_wait(defaults, UINT64_C(5000000000)) &&
          !focused_texture_report(b, reports[0], colors[0], UINT32_C(0xff808080), 0),
          "unregistered high cell used the renderer's exact typed default after namespace change");
    printf("focused-texture-table: default scene=%llu active=1 guarded=1\n", (unsigned long long)defaults);
    done = (Cpu){.x = {(uintptr_t)&sparse}};
    nvnp_nvnTexturePoolFinalize(&done);

    if (getenv("NX2NAVI_PROBE_TEXTURE_TABLE_EVENT") &&
        focused_texture_event(b, &pool, &table, &sampler, &program, source, colors, target, reports)) return 1;
    if (getenv("NX2NAVI_PROBE_TEXTURE_TABLE_MIXED") &&
        focused_texture_mixed(b, &pool, &table, &sampler, modules[0], source, colors, target, reports)) return 1;

    done = (Cpu){.x = {(uintptr_t)&table}};
    nvnp_nvnTexturePoolFinalize(&done);
    sampler_pool_finalize(&sampler);
    for (unsigned i = 0; i < 6; ++i) b->texture_release(&source[i]);
    for (unsigned i = 0; i < 3; ++i) b->texture_release(&target[i]);
    b->pool_fini(&pool);
    return 0;
}


