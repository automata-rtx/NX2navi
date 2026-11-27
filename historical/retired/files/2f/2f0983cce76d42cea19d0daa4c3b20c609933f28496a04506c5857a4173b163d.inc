#include "focused_replay_spv.h"
void vk_exec_probe_shader(const uint8_t *control, const GfxShader *shader);
void nvnp_nvnCommandBufferInitialize(Cpu *);
void nvnp_nvnCommandBufferFinalize(Cpu *);
void nvnp_nvnCommandBufferAddCommandMemory(Cpu *);
void nvnp_nvnCommandBufferAddControlMemory(Cpu *);
void nvnp_nvnCommandBufferBeginRecording(Cpu *);
void nvnp_nvnCommandBufferEndRecording(Cpu *);
void nvnp_nvnCommandBufferSetRenderTargets(Cpu *);
void nvnp_nvnCommandBufferCopyTextureToBuffer(Cpu *);
void nvnp_nvnCommandBufferUpdateUniformBuffer(Cpu *);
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

// Insert with the existing focused replay shaders/helpers in the save-free Vulkan driver.
static int focused_inline_uniform(const GfxBackend *b, pool_t *input, pool_t *output) {
    FocusedReplayProgram program = {0};
    if (focused_replay_program(&program)) return 1;
    tex_t target;
    init_tex(&target, output, 0, NVN_FORMAT_RGBA8);
    target.serial = nvn_new_serial();
    target.d.width = FOCUS_W;
    target.d.height = FOCUS_H;
    nvn_tex_layout(&target.d, &target.L);
    uint8_t *const original = input->mem + FOCUS_UBO_OLD;
    uint8_t *const before = output->mem + 0x30000;
    uint8_t *const after = output->mem + 0x40000;
    memset(original, 0, FOCUS_UBO_BYTES);
    // The selected shader reads red at 32, green at the untouched last dword, and blue from an independent SSBO.
    const uint32_t one = 1;
    memcpy(original + FOCUS_UBO_BYTES - sizeof(one), &one, sizeof(one));
    memset(input->mem + FOCUS_STORAGE, 0, 16);
    memcpy(input->mem + FOCUS_STORAGE, &one, sizeof(one));
    memset(before, 0xd4, FOCUS_REPORT);
    memset(after, 0xd4, FOCUS_REPORT);
    b->guest_written((uintptr_t)original, FOCUS_UBO_BYTES);
    b->guest_written((uintptr_t)(input->mem + FOCUS_STORAGE), 16);
    b->guest_written((uintptr_t)before, FOCUS_REPORT);
    b->guest_written((uintptr_t)after, FOCUS_REPORT);
    CHECK(vk_mem_mirror_probe((uintptr_t)original), "exact original uniform mirror exists");
    unsigned queue = 0;
    FocusedReplayRecording recording = {0};
    if (focused_replay_record_begin(&recording, input, 0)) return 1;
    focused_replay_bind(&recording, &program.program, &target, input->mem, FOCUS_UBO_OLD);
    focused_replay_draw(&recording, &target, before);
    uint32_t bytes[16] = {1};
    Cpu cpu = {.x = {(uintptr_t)&recording.cmd, (uintptr_t)original, FOCUS_UBO_BYTES, 32, sizeof(bytes), (uintptr_t)bytes}};
    nvnp_nvnCommandBufferUpdateUniformBuffer(&cpu);
    bytes[0] = 0; // The command keeps its authored update, regardless of later caller storage.
    focused_replay_draw(&recording, &target, after);
    const uint64_t handle = focused_replay_record_end(&recording);
    const uint64_t fence = focused_replay_submit(b, handle, (uintptr_t)&queue);
    CHECK(handle && fence && b->fence_wait(fence, UINT64_C(5000000000)), "real update then original UBO read completed");
    b->guest_read((uintptr_t)before, FOCUS_REPORT);
    b->guest_read((uintptr_t)after, FOCUS_REPORT);
    if (focused_replay_report(before, FOCUS_CYAN, 0) || focused_replay_report(after, UINT32_C(0xffffffff), 0)) return 1;
    printf("focused-inline-uniform: completed scene=%llu update_offset=32 update_bytes=64 guarded_bytes=%u\n",
           (unsigned long long)fence, 2 * FOCUS_REPORT);
    focused_replay_record_finish(&recording);
    return 0;
}

static int focused_inline_uniform_probe(const GfxBackend *backend, uint8_t *guest) {
    pool_t input = {.magic=NVN_POOL_MAGIC,.flags=0x22,.mem=guest+0x800000,.game_mem=guest+0x800000,.size=0x100000};
    pool_t output = {.magic=NVN_POOL_MAGIC,.flags=0x22,.mem=guest+0xa00000,.game_mem=guest+0xa00000,.size=0x100000};
    CHECK(backend->pool_init(&input) && backend->pool_init(&output), "real mirror source and report pools");
    const int failed = focused_inline_uniform(backend, &input, &output);
    backend->finish();
    backend->pool_fini(&output);
    backend->pool_fini(&input);
    return failed;
}
