#include "focused_replay_spv.h"
#include "resource_command_effects.h"

enum { FOCUS_W = 32, FOCUS_H = 16, FOCUS_PITCH = (FOCUS_W + 8) * 4,
       FOCUS_GUARD = 32, FOCUS_REPORT = FOCUS_PITCH * FOCUS_H + 2 * FOCUS_GUARD,
       FOCUS_UBO_BYTES = 960 };
enum { FOCUS_UBO_OLD = 0x30000, FOCUS_UBO_NEW = 0x32000, FOCUS_STORAGE = 0x40000 };
enum { FOCUS_BLACK = 0xff000000u, FOCUS_MAGENTA = 0xffff00ffu, FOCUS_CYAN = 0xffffff00u };

typedef struct {
    cmd_t cmd;
    _Alignas(8) uint8_t control[4096];
} FocusedReplayRecording;

typedef struct {
    prog_t program;
    uint8_t ctl[2][0x880], code[2][0x80];
} FocusedReplayProgram;

static struct {
    const GfxBackend *backend;
    uint8_t *input;
    unsigned mutate, mutated, testing_parts, split;
    uint64_t mut_scene, mut_capture;
    unsigned observed;
} focus_replay;

typedef struct {
    uint64_t scene, part;
    unsigned completed, canceled, uncertain;
} FocusedPart;
static FocusedPart focus_parts[2];

void vk_exec_probe_shader(const uint8_t *control, const GfxShader *shader);
void nvnp_nvnCommandBufferInitialize(Cpu *);
void nvnp_nvnCommandBufferFinalize(Cpu *);
void nvnp_nvnCommandBufferAddCommandMemory(Cpu *);
void nvnp_nvnCommandBufferAddControlMemory(Cpu *);
void nvnp_nvnCommandBufferBeginRecording(Cpu *);
void nvnp_nvnCommandBufferEndRecording(Cpu *);
void nvnp_nvnCommandBufferSetRenderTargets(Cpu *);
void nvnp_nvnCommandBufferCopyTextureToBuffer(Cpu *);
void nvnp_nvnCommandBufferWaitEvent(Cpu *);
void nvnp_nvnEventInitialize(Cpu *);
void nvnp_nvnEventFinalize(Cpu *);
void nvnp_nvnEventSignal(Cpu *);


static void focused_replay_uniform(uint8_t *p, unsigned green) {
    const uint32_t channels[2] = {!green, green};
    memcpy(p, channels, sizeof channels[0]);
    memcpy(p + FOCUS_UBO_BYTES - sizeof channels[1], channels + 1, sizeof channels[1]);
}

void focused_replay_after_snapshot(uint64_t fence, uint64_t capture, int ready) {
    if (!focus_replay.mutate || !ready || !capture) return;
    focus_replay.mutate = 0;
    focus_replay.mutated++;
    focus_replay.mut_scene = fence;
    focus_replay.mut_capture = capture;
    uint8_t *address = focus_replay.input + FOCUS_UBO_OLD;
    focused_replay_uniform(address, 0);
    focus_replay.backend->guest_written((uintptr_t)address, FOCUS_UBO_BYTES);
}

static int focused_replay_record_begin(FocusedReplayRecording *r, const pool_t *pool, uint64_t offset) {
    Cpu cpu = {.x = {(uintptr_t)&r->cmd}};
    nvnp_nvnCommandBufferInitialize(&cpu);
    CHECK(cpu.x[0], "original NVN command buffer initialization");
    cpu = (Cpu){.x = {(uintptr_t)&r->cmd, (uintptr_t)pool, offset, 65536}};
    nvnp_nvnCommandBufferAddCommandMemory(&cpu);
    cpu = (Cpu){.x = {(uintptr_t)&r->cmd, (uintptr_t)r->control, sizeof r->control}};
    nvnp_nvnCommandBufferAddControlMemory(&cpu);
    nvnp_nvnCommandBufferBeginRecording(&cpu);
    CHECK(r->cmd.cur && r->cmd.end - r->cmd.cur >= 8192, "original command body extent");
    return 0;
}

static uint64_t focused_replay_record_end(FocusedReplayRecording *r) {
    Cpu cpu = {.x = {(uintptr_t)&r->cmd}};
    nvnp_nvnCommandBufferEndRecording(&cpu);
    return cpu.x[0];
}

static void focused_replay_record_finish(FocusedReplayRecording *r) {
    Cpu cpu = {.x = {(uintptr_t)&r->cmd, (uintptr_t)r->control, sizeof r->control}};
    nvnp_nvnCommandBufferAddControlMemory(&cpu);
    nvnp_nvnCommandBufferFinalize(&cpu);
}

static int focused_replay_program(FocusedReplayProgram *p) {
    const GfxShader *vs = gfx_shader_own(focused_regular_vertex_spv,
        sizeof focused_regular_vertex_spv / sizeof(uint32_t),
        "{\"key\":\"focused-replay-vs\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}");
    const GfxShader *fs = gfx_shader_own(focused_regular_fragment_spv,
        sizeof focused_regular_fragment_spv / sizeof(uint32_t),
        "{\"key\":\"focused-replay-fs\",\"stage\":\"ps\",\"cbufs\":[{\"binding\":1,\"slot\":3},{\"binding\":4,\"slot\":3}],"
        "\"sbufs\":[{\"binding\":2,\"cb_slot\":0,\"cb_offset\":324,\"flags\":0}],\"textures\":[],\"images\":[]}");
    CHECK(vs && fs, "actual native inherited UBO shaders");
    p->program = (prog_t){.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 2};
    for (uint32_t stage = 0; stage < 2; ++stage) {
        const uint32_t bytes = sizeof p->code[stage];
        memcpy(p->ctl[stage] + 0x704, &bytes, sizeof bytes);
        memcpy(p->ctl[stage] + 0x714, &stage, sizeof stage);
        p->program.sd[stage] = (NVNshaderData){.data = (uintptr_t)p->code[stage], .control = p->ctl[stage]};
        vk_exec_probe_shader(p->ctl[stage], stage ? fs : vs);
    }
    return 0;
}

static void focused_replay_bind(FocusedReplayRecording *r, const prog_t *program, const tex_t *target,
                                const uint8_t *input, unsigned offset) {
    const tex_t *targets[] = {target};
    Cpu cpu = {.x = {(uintptr_t)&r->cmd, 1, (uintptr_t)targets}};
    nvnp_nvnCommandBufferSetRenderTargets(&cpu);
    const p_scissor scissor = {0, 0, FOCUS_W, FOCUS_H};
    p_viewports viewport = {.n = 1};
    viewport.v[0][2] = FOCUS_W;
    viewport.v[0][3] = FOCUS_H;
    viewport.v[0][5] = 1;
    const p_bind_program prog = {program, 3};
    const p_bind_buf uniform = {NVN_STAGE_FS, 0, (uintptr_t)(input + offset), FOCUS_UBO_BYTES};
    const p_bind_buf storage = {NVN_STAGE_FS, 0, (uintptr_t)(input + FOCUS_STORAGE), 16};
    uint8_t *next = r->cmd.cur;
    next = put(next, OP_SCISSOR, &scissor, sizeof scissor);
    next = put(next, OP_VIEWPORTS, &viewport, sizeof viewport);
    next = put(next, OP_BIND_PROGRAM, &prog, sizeof prog);
    next = put(next, OP_BIND_UBO, &uniform, sizeof uniform);
    r->cmd.cur = put(next, OP_BIND_SSBO, &storage, sizeof storage);
}

static void focused_replay_draw(FocusedReplayRecording *r, const tex_t *target, uint8_t *report) {
    const p_clear_color clear = {0, 15, {0, 0, 0, 1}};
    const p_draw draw = {NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 6, 0, 0};
    const int64_t stride = FOCUS_PITCH;
    uint8_t *next = put(r->cmd.cur, OP_CLEAR_COLOR, &clear, sizeof clear);
    next = put(next, OP_DRAW, &draw, sizeof draw);
    r->cmd.cur = put(next, OP_COPY_STRIDE, &stride, sizeof stride);
    const NVNcopyRegion region = {0, 0, 0, FOCUS_W, FOCUS_H, 1};
    Cpu cpu = {.x = {(uintptr_t)&r->cmd, (uintptr_t)target, 0, (uintptr_t)&region,
                      (uintptr_t)(report + FOCUS_GUARD), 0}};
    nvnp_nvnCommandBufferCopyTextureToBuffer(&cpu);
}

static int focused_replay_report(const uint8_t *p, uint32_t left, int empty) {
    for (unsigned i = 0; i < FOCUS_REPORT; ++i) {
        const unsigned off = i < FOCUS_GUARD ? FOCUS_PITCH : (i - FOCUS_GUARD) % FOCUS_PITCH;
        uint8_t expected = 0xd4;
        if (!empty && i >= FOCUS_GUARD && i < FOCUS_GUARD + FOCUS_H * FOCUS_PITCH && off < FOCUS_W * 4) {
            const uint32_t color = off < FOCUS_W * 2 ? left : FOCUS_BLACK;
            expected = (uint8_t)(color >> (8 * (off & 3)));
        }
        CHECK(p[i] == expected, "guarded real replay pixel byte %u expected %#x observed %#x", i, expected, p[i]);
    }
    return 0;
}

static uint64_t focused_replay_submit(const GfxBackend *b, uint64_t handle, uintptr_t queue) {
    gfx_submit_queue = queue;
    const uint64_t fence = b->submit(&handle, 1);
    gfx_submit_queue = 0;
    return fence;
}

static int focused_replay_event(const GfxBackend *b, pool_t *input, pool_t *output) {
    FocusedReplayProgram program = {0};
    if (focused_replay_program(&program)) return 1;
    tex_t targets[2];
    for (unsigned i = 0; i < 2; i++) {
        init_tex(&targets[i], output, i * 0x10000u, NVN_FORMAT_RGBA8);
        targets[i].serial = nvn_new_serial();
        targets[i].d.width = FOCUS_W;
        targets[i].d.height = FOCUS_H;
        nvn_tex_layout(&targets[i].d, &targets[i].L);
    }
    uint8_t *reports[] = {output->mem + 0x30000, output->mem + 0x40000};
    for (unsigned i = 0; i < 2; i++) {
        memset(reports[i], 0xd4, FOCUS_REPORT);
        b->guest_written((uintptr_t)reports[i], FOCUS_REPORT);
    }
    memset(input->mem + FOCUS_STORAGE, 0, 16);
    uint32_t blue = 1;
    memcpy(input->mem + FOCUS_STORAGE, &blue, sizeof blue);
    focused_replay_uniform(input->mem + FOCUS_UBO_OLD, 0);
    focused_replay_uniform(input->mem + FOCUS_UBO_NEW, 0);
    b->guest_written((uintptr_t)(input->mem + FOCUS_UBO_OLD), 0x12000);
    ev_t event = {0};
    memset(input->mem + 0x6f000, 0, sizeof(uint32_t));
    const ev_builder_t builder = {input, 0x6f000};
    Cpu cpu = {.x = {(uintptr_t)&event, (uintptr_t)&builder}};
    nvnp_nvnEventInitialize(&cpu);
    CHECK(cpu.x[0], "real event in original CPU-visible pool");
    unsigned queues[2] = {0};
    FocusedReplayRecording first = {0}, held = {0}, replacement = {0};
    if (focused_replay_record_begin(&first, input, 0)) return 1;
    // The first command owns the bindings. The parked recording has no uniform bind or target bind.
    focused_replay_bind(&first, &program.program, &targets[0], input->mem, FOCUS_UBO_OLD);
    const uint64_t first_handle = focused_replay_record_end(&first);
    const uint64_t bound = focused_replay_submit(b, first_handle, (uintptr_t)&queues[0]);
    CHECK(first_handle && bound && b->fence_wait(bound, UINT64_C(5000000000)), "earlier independent inherited bindings");
    focused_replay_record_finish(&first);

    if (focused_replay_record_begin(&held, input, 0x10000)) return 1;
    cpu = (Cpu){.x = {(uintptr_t)&held.cmd, (uintptr_t)&event, NVN_EVENT_WAIT_MODE_EQUAL, 1}};
    nvnp_nvnCommandBufferWaitEvent(&cpu);
    focused_replay_draw(&held, &targets[0], reports[0]);
    const uint64_t held_handle = focused_replay_record_end(&held);
    const uint64_t parked = focused_replay_submit(b, held_handle, (uintptr_t)&queues[0]);
    CHECK(held_handle && parked > bound && b->fence_wait(parked, UINT64_C(5000000000)), "original queue parked");
    if (focused_replay_report(reports[0], 0, 1)) return 1;
    focused_replay_record_finish(&held);

    if (focused_replay_record_begin(&replacement, input, 0x20000)) return 1;
    focused_replay_bind(&replacement, &program.program, &targets[1], input->mem, FOCUS_UBO_NEW);
    focused_replay_draw(&replacement, &targets[1], reports[1]);
    const uint64_t next_handle = focused_replay_record_end(&replacement);
    const uint64_t next = focused_replay_submit(b, next_handle, (uintptr_t)&queues[1]);
    CHECK(next_handle && next > parked && b->fence_wait(next, UINT64_C(5000000000)), "independent later queue completed");
    if (focused_replay_report(reports[1], FOCUS_MAGENTA, 0) || focused_replay_report(reports[0], 0, 1)) return 1;
    focused_replay_record_finish(&replacement);

    uint8_t *old = input->mem + FOCUS_UBO_OLD;
    focused_replay_uniform(old, 1);
    b->guest_written((uintptr_t)old, FOCUS_UBO_BYTES);
    cpu = (Cpu){.x = {(uintptr_t)&event, NVN_EVENT_SIGNAL_MODE_WRITE, 1}};
    nvnp_nvnEventSignal(&cpu);
    focus_replay.mutate = 1;
    const uint64_t resumed = b->submit(NULL, 0);
    CHECK(resumed > next && b->fence_wait(resumed, UINT64_C(5000000000)), "real event resumed and retired");
    CHECK(focus_replay.mutated == 1 && focus_replay.mut_scene == resumed && focus_replay.mut_capture,
          "real original eligible post-event snapshot, mutated after copy");
    if (focused_replay_report(reports[0], FOCUS_CYAN, 0) || focused_replay_report(reports[1], FOCUS_MAGENTA, 0)) return 1;
    cpu = (Cpu){.x = {(uintptr_t)&event}};
    nvnp_nvnEventFinalize(&cpu);
    printf("focused-replay: event bound=%llu parked=%llu independent=%llu resumed=%llu snapshot=%llu guarded_bytes=%u\n",
           (unsigned long long)bound, (unsigned long long)parked, (unsigned long long)next,
           (unsigned long long)resumed, (unsigned long long)focus_replay.mut_capture, 2u * FOCUS_REPORT);
    return 0;
}

int focused_replay_parts_active(void) { return focus_replay.testing_parts; }

static void focused_replay_child_completed(void *p) {
    ((FocusedPart *)p)->completed++;
}

static void focused_replay_child_canceled(void *p, int uncertain) {
    FocusedPart *receipt = p;
    receipt->canceled++;
    receipt->uncertain += !!uncertain;
}

void focused_replay_child(ResourceCommandEffects *e, uint64_t scene, uint64_t part) {
    if (!part || focus_replay.observed >= 2) rt_fatal("focused replay requires a real command part");
    FocusedPart *receipt = &focus_parts[focus_replay.observed++];
    *receipt = (FocusedPart){.scene = scene, .part = part};
    resource_effects_own_recorded(e, receipt, focused_replay_child_completed, focused_replay_child_canceled);
}

int focused_replay_first_cut(void) {
    if (!focus_replay.testing_parts || focus_replay.observed != 1 || focus_replay.split) return 0;
    return ++focus_replay.split;
}

int focused_replay_tail(int recorded) {
    if (!focus_replay.testing_parts) return recorded;
    if (!recorded || focus_replay.observed != 2 || focus_replay.split != 1) rt_fatal("focused replay lost its recorded tail");
    return 0; // Known-unhanded tail. The original earlier split still enters the native queue.
}

static int focused_replay_parts(const GfxBackend *b, pool_t *output) {
    uint8_t *raw = output->mem + 0x80000;
    memset(raw, 0xd4, 128);
    b->guest_written((uintptr_t)raw, 128);
    const p_clear_buf first = {(uintptr_t)(raw + 16), 16, UINT32_C(0x39393939), 0};
    const p_clear_buf second = {(uintptr_t)(raw + 64), 16, UINT32_C(0x73737373), 0};
    _Alignas(8) uint8_t ops[128];
    uint8_t *end = put(ops, OP_BEGIN, NULL, 0);
    end = put(end, OP_CLEAR_BUF, &first, sizeof first);
    end = put(end, OP_CLEAR_BUF, &second, sizeof second);
    put(end, OP_END, NULL, 0);
    const uint64_t handle = (uintptr_t)ops;
    focus_replay.testing_parts = 1;
    const uint64_t fence = b->submit(&handle, 1);
    focus_replay.testing_parts = 0;
    CHECK(fence && b->fence_wait(fence, UINT64_C(5000000000)), "earlier real part plus canceled tail");
    CHECK(focus_parts[0].scene == fence && focus_parts[1].scene == fence &&
          focus_parts[0].part != focus_parts[1].part && focus_parts[0].completed == 1 && !focus_parts[0].canceled &&
          !focus_parts[1].completed && focus_parts[1].canceled == 1 && !focus_parts[1].uncertain,
          "same original scene conveys distinct completed and known-unhanded effect owners");
    for (unsigned i = 0; i < 128; i++)
        CHECK(raw[i] == (i >= 16 && i < 32 ? 0x39 : 0xd4), "true recorded producer or untouched guard at %u", i);
    printf("focused-replay: fates scene=%llu completed_part=%llu canceled_part=%llu guarded_bytes=128\n",
           (unsigned long long)fence, (unsigned long long)focus_parts[0].part, (unsigned long long)focus_parts[1].part);
    return 0;
}

static int focused_replay_probe(const GfxBackend *b, uint8_t *guest, const char *mode) {
    pool_t input = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x800000,
        .game_mem = guest + 0x800000, .size = 0x100000};
    pool_t output = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0xa00000,
        .game_mem = guest + 0xa00000, .size = 0x100000};
    CHECK(b->pool_init(&input) && b->pool_init(&output), "real original CPU-visible replay inputs");
    focus_replay.backend = b;
    focus_replay.input = input.mem;
    int bad = !strcmp(mode, "event") ? focused_replay_event(b, &input, &output) :
              !strcmp(mode, "parts") ? focused_replay_parts(b, &output) : 1;
    b->finish();
    b->pool_fini(&output);
    b->pool_fini(&input);
    return bad;
}
