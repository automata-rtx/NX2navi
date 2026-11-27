enum {
    XI_WIDTH = 37, XI_HEIGHT = 23,
    XI_SC_X = 5, XI_SC_Y = 7, XI_SC_W = 19, XI_SC_H = 11,
    XI_GUARD = 32, XI_PITCH = (XI_WIDTH + 8) * 4,
    XI_BYTES = XI_GUARD * 2 + XI_PITCH * XI_HEIGHT,
};

static void xi_init_texture(tex_t *texture, pool_t *pool, uint64_t offset, int format) {
    init_tex(texture, pool, offset, format);
    texture->serial = nvn_new_serial();
    texture->d.width = XI_WIDTH;
    texture->d.height = XI_HEIGHT;
    nvn_tex_layout(&texture->d, &texture->L);
}

static uint64_t xi_submit(const GfxBackend *b, uint8_t *stream, uint8_t *end) {
    put(end, OP_END, NULL, 0);
    const uint64_t handle = (uintptr_t)stream;
    const uint64_t fence = b->submit(&handle, 1);
    return fence && b->fence_wait(fence, UINT64_C(5000000000)) ? fence : 0;
}

static int xi_check(const uint8_t *report, int depth, int patched) {
    for (unsigned y = 0; y < XI_HEIGHT; ++y) {
        for (unsigned x = 0; x < XI_WIDTH; ++x) {
            const int changed = patched && x >= XI_SC_X && x < XI_SC_X + XI_SC_W &&
                y >= XI_SC_Y && y < XI_SC_Y + XI_SC_H;
            const uint32_t old = depth ? UINT32_C(0x3e800000) : UINT32_C(0xff0000ff);
            const uint32_t next = depth ? UINT32_C(0x3f400000) : UINT32_C(0xff00ff00);
            uint32_t got;
            memcpy(&got, report + XI_GUARD + y * XI_PITCH + x * 4, sizeof got);
            CHECK(got == (changed ? next : old), "attachment depth=%d patched=%d x=%u y=%u got=%#x expected=%#x",
                  depth, patched, x, y, got, changed ? next : old);
        }
        for (unsigned i = XI_WIDTH * 4; i < XI_PITCH; ++i)
            CHECK(report[XI_GUARD + y * XI_PITCH + i] == 0xac, "attachment pitch guard y=%u offset=%u", y, i);
    }
    for (unsigned i = 0; i < XI_GUARD; ++i)
        CHECK(report[i] == 0xac && report[XI_BYTES - 1 - i] == 0xac, "attachment end guard=%u", i);
    return 0;
}

static uint8_t *xi_readback(uint8_t *end, const tex_t *texture, uint8_t *report) {
    const p_copy_b2t copy = {.src = (uintptr_t)(report + XI_GUARD), .tex = texture,
                             .r = {0, 0, 0, XI_WIDTH, XI_HEIGHT, 1}};
    return put(end, OP_COPY_T2B, &copy, sizeof copy);
}

// This offscreen fragment uses the real ordinary render-state and copy operations. The optional queue gate
// keeps the earlier actually handed draw live while the second original stream records its Vulkan copy.
#include "focused_placed_spv.h"

typedef struct {
    prog_t program;
    uint8_t control[2][0x880], code[2][0x80];
} FpProgram;

void vk_exec_probe_shader(const uint8_t *, const GfxShader *);

static int fp_program(FpProgram *p) {
    const GfxShader *shader[2] = {
        gfx_shader_own(focused_placed_vert, sizeof focused_placed_vert / sizeof(uint32_t),
            "{\"key\":\"focused-placed-vs\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}"),
        gfx_shader_own(focused_placed_frag, sizeof focused_placed_frag / sizeof(uint32_t),
            "{\"key\":\"focused-placed-fs\",\"stage\":\"ps\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}"),
    };
    CHECK(shader[0] && shader[1] && gfx_shader_write_inventory_complete(shader[0]) &&
          gfx_shader_write_inventory_complete(shader[1]), "exact shader with ordinary depth/attachment writes only");
    p->program = (prog_t){.magic=NVN_PROG_MAGIC, .serial=nvn_new_serial(), .nstage=2};
    for (uint32_t stage = 0; stage < 2; ++stage) {
        const uint32_t size = sizeof p->code[stage];
        memcpy(p->control[stage]+0x704, &size, sizeof size);
        memcpy(p->control[stage]+0x714, &stage, sizeof stage);
        p->program.sd[stage] = (NVNshaderData){.data=(uintptr_t)p->code[stage], .control=p->control[stage]};
        vk_exec_probe_shader(p->control[stage], shader[stage]);
    }
    return 0;
}

static uint8_t *fp_draw(uint8_t *end, const FpProgram *program, const tex_t *target, int depth) {
    const p_set_rt configured = depth ? (p_set_rt){.depth=target} : (p_set_rt){.n=1,.color={target}};
    const p_set_rt detached = {0};
    const p_scissor clip = {XI_SC_X, XI_SC_Y, XI_SC_W, XI_SC_H};
    const p_viewports viewport = {.n=1,.v={{0,0,XI_WIDTH,XI_HEIGHT,0,1}}};
    const p_bind_program selected = {&program->program, 3};
    p_bind_state depth_state = {.kind=5};
    const ds_st ds = {.dt=!!depth,.dw=!!depth,.df=NVN_DEPTH_FUNC_ALWAYS};
    memcpy(depth_state.bytes, &ds, sizeof ds);
    const p_draw draw = {.prim=NVN_DRAW_PRIMITIVE_TRIANGLES,.count=3};
    end = put(end, OP_SET_RT, &configured, sizeof configured);
    end = put(end, OP_VIEWPORTS, &viewport, sizeof viewport);
    end = put(end, OP_SCISSOR, &clip, sizeof clip);
    end = put(end, OP_BIND_PROGRAM, &selected, sizeof selected);
    end = put(end, OP_BIND_STATE, &depth_state, sizeof depth_state);
    end = put(end, OP_DRAW, &draw, sizeof draw);
    return put(end, OP_SET_RT, &detached, sizeof detached);
}

void focused_graphics_begin(unsigned);
void focused_graphics_held(void);
void focused_graphics_retired(unsigned);
void focused_graphics_libraries(void);
uint64_t vk_sync_handed_final_fence(void);

static int focused_graphics_draws(const GfxBackend *b, uint8_t *guest) {
    pool_t pool = {.magic=NVN_POOL_MAGIC, .flags=0x22, .mem=guest+0x800000,
                   .game_mem=guest+0x800000, .size=0x100000};
    CHECK(b->pool_init(&pool), "offscreen depth and public readback backing");
    tex_t target;
    xi_init_texture(&target, &pool, 0x10000, NVN_FORMAT_DEPTH32F);
    FpProgram program = {0};
    if (fp_program(&program)) return 1;
    uint8_t *report = pool.mem + 0x40000;
    VkCtx *ctx = vk_ctx();
    for (unsigned phase = 0; phase < 2; ++phase) {
        _Alignas(8) uint8_t stream[4096];
        uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
        const p_clear_tex clear = {.tex=&target, .r={0,0,0,XI_WIDTH,XI_HEIGHT,1}, .mask=15, .c.f={0.25f}};
        end = put(end, OP_CLEAR_TEX, &clear, sizeof clear);
        CHECK(xf_submit(b, stream, end), "initialize every offscreen depth pixel");
        VkSemaphore gate = VK_NULL_HANDLE;
        if (!phase) {
            const VkSemaphoreTypeCreateInfo type = {.sType=VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                .semaphoreType=VK_SEMAPHORE_TYPE_TIMELINE};
            const VkSemaphoreCreateInfo create = {.sType=VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,.pNext=&type};
            CHECK(vkCreateSemaphore(ctx->device, &create, NULL, &gate) == VK_SUCCESS, "create genuine GPU hold");
            const VkSemaphoreSubmitInfo wait = {.sType=VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,.semaphore=gate,
                .value=1,.stageMask=VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
            const VkSubmitInfo2 queued = {.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO_2,.waitSemaphoreInfoCount=1,.pWaitSemaphoreInfos=&wait};
            vk_queue_lock();
            const VkResult queued_result = vkQueueSubmit2(ctx->gfx_queue, 1, &queued, VK_NULL_HANDLE);
            vk_queue_unlock();
            CHECK(queued_result == VK_SUCCESS, "queue the real earlier hold");
        }
        focused_graphics_begin(phase);
        end = put(stream, OP_BEGIN, NULL, 0);
        end = fp_draw(end, &program, &target, 1);
        put(end, OP_END, NULL, 0);
        const uint64_t stream_handle = (uintptr_t)stream;
        const uint64_t fence = b->submit(&stream_handle, 1);
        if (!phase) {
            const int pending = fence && vk_sync_handed_final_fence() >= fence && !b->fence_wait(fence, 0);
            if (pending) focused_graphics_held();
            const VkSemaphoreSignalInfo release = {.sType=VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,.semaphore=gate,.value=1};
            const VkResult released = vkSignalSemaphore(ctx->device, &release);
            CHECK(pending && released == VK_SUCCESS, "earlier original graphics draw was handed and still pending under pressure");
        }
        CHECK(fence && b->fence_wait(fence, UINT64_C(5000000000)), "offscreen graphics fence completed");
        b->finish();
        if (gate) vkDestroySemaphore(ctx->device, gate, NULL);
        focused_graphics_retired(phase);

        memset(report, 0xac, XI_BYTES);
        b->guest_written((uintptr_t)report, XI_BYTES);
        end = put(stream, OP_BEGIN, NULL, 0);
        const int64_t pitch = XI_PITCH;
        end = put(end, OP_COPY_STRIDE, &pitch, sizeof pitch);
        end = xi_readback(end, &target, report);
        CHECK(xf_submit(b, stream, end), "public offscreen readback completed");
        b->guest_read((uintptr_t)report, XI_BYTES);
        if (xi_check(report, 1, 1)) return 1;
    }
    focused_graphics_libraries();
    b->texture_release(&target);
    b->program_release(&program.program);
    b->pool_fini(&pool);
    rt_log("focused graphics residency: held=1 retired=2 rebuilt=1 stable_metadata=1 libraries=4 exact_depth=%u",
           2u*XI_WIDTH*XI_HEIGHT);
    return 0;
}
