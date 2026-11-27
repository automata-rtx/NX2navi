// This offscreen fragment uses the real ordinary render-state and copy operations. The optional queue gate
// keeps the earlier actually handed draw live while the second original stream records its Vulkan copy.
#include "focused_placed_spv.h"

typedef struct {
    prog_t program;
    uint8_t control[2][0x880], code[2][0x80];
} FpProgram;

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

static int fp_rendered_depth(const GfxBackend *b, uint8_t *guest) {
    pool_t device = {.magic=NVN_POOL_MAGIC, .flags=0x18c, .mem=guest+0xa00000,
                     .game_mem=guest+0xa00000, .size=0x100000};
    pool_t window = {.magic=NVN_POOL_MAGIC, .flags=0x2a1, .mem=(uint8_t *)(uintptr_t)RT_GPU_VA_BASE, .size=0x100000};
    pool_t host = {.magic=NVN_POOL_MAGIC,.flags=0x22,.mem=guest+0x800000,.game_mem=guest+0x800000,.size=0x100000};
    CHECK(b->pool_init(&device) && b->pool_init(&window) && b->pool_init(&host) && c0_map(b, &window, &device),
          "real planned pool for placed Vulkan draw source and copy destination");
    FpProgram program = {0};
    if (fp_program(&program)) return 1;
    tex_t source, dest;
    xi_init_texture(&source, &window, 0x10000, NVN_FORMAT_DEPTH32F);
    xi_init_texture(&dest, &window, 0x40000, NVN_FORMAT_DEPTH32F);
    _Alignas(8) uint8_t warm[4096], draw[4096], copy[4096];
    uint8_t *end = put(warm, OP_BEGIN, NULL, 0);
    end = ft_clear(end, &source, 0.25f);
    end = ft_clear(end, &dest, 0.125f);
    const uint64_t seed_scene = xi_submit(b, warm, end);
    CHECK(seed_scene, "real known full source and destination Vulkan initialization");
    VkImage input, output;
    VkNativeImageFact in, out;
    if (fp_snapshot(&source, 1, &input, &in) || fp_snapshot(&dest, 1, &output, &out)) return 1;
    CHECK(in.placement.memory == out.placement.memory && !vk_native_placed_overlap(input, output),
          "independent disjoint footprints within the same explicitly bound device allocation");
    uint8_t *report = host.mem + 0x40000;
    memset(report, 0xac, XI_BYTES);
    b->guest_written((uintptr_t)report, XI_BYTES);
    end = put(draw, OP_BEGIN, NULL, 0);
    end = fp_draw(end, &program, &source, 1);
    put(end, OP_END, NULL, 0);
    end = put(copy, OP_BEGIN, NULL, 0);
    end = ft_copy(end, &source, &dest, 0);
    const int64_t pitch = XI_PITCH;
    end = put(end, OP_COPY_STRIDE, &pitch, sizeof pitch);
    end = xi_readback(end, &dest, report);
    put(end, OP_END, NULL, 0);

    VkCtx *ctx = vk_ctx();
    const VkSemaphoreTypeCreateInfo type = {.sType=VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                           .semaphoreType=VK_SEMAPHORE_TYPE_TIMELINE};
    const VkSemaphoreCreateInfo create = {.sType=VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,.pNext=&type};
    VkSemaphore gate;
    CHECK(vkCreateSemaphore(ctx->device, &create, NULL, &gate) == VK_SUCCESS, "driver handoff gate created");
    const VkSemaphoreSubmitInfo wait = {.sType=VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,.semaphore=gate,
                                        .value=1,.stageMask=VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    const VkSubmitInfo2 queued = {.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO_2,.waitSemaphoreInfoCount=1,.pWaitSemaphoreInfos=&wait};
    vk_queue_lock();
    const VkResult waiting = vkQueueSubmit2(ctx->gfx_queue, 1, &queued, VK_NULL_HANDLE);
    vk_queue_unlock();
    CHECK(waiting == VK_SUCCESS, "actual graphics queue holds the upcoming physical writer");
    const uint64_t writer_stream = (uintptr_t)draw, reader_stream = (uintptr_t)copy;
    const uint64_t writer = b->submit(&writer_stream, 1);
    const uint64_t handed = vk_sync_handed_final_fence();
    const int writer_still_in_flight = writer && !b->fence_wait(writer, 0);
    const uint64_t reader = b->submit(&reader_stream, 1);
    const VkSemaphoreSignalInfo release = {.sType=VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,.semaphore=gate,.value=1};
    const VkResult signaled = vkSignalSemaphore(ctx->device, &release);
    const int done = reader && b->fence_wait(reader, UINT64_C(5000000000));
    if (done) vkDestroySemaphore(ctx->device, gate, NULL);
    CHECK(signaled == VK_SUCCESS && done && writer > seed_scene && handed >= writer && writer_still_in_flight && reader > writer,
          "copy recorded while earlier writer was already truly handed and still in flight");
    b->guest_read((uintptr_t)report, XI_BYTES);
    if (ft_check(report, 0, 0)) return 1;
    printf("focused-placed-attachment: seed=%llu writer=%llu reader=%llu handed=%llu prior_inflight=%d "
           "source_birth=%llu destination_birth=%llu pixels=%u guards=%u\n",
           (unsigned long long)seed_scene, (unsigned long long)writer, (unsigned long long)reader,
           (unsigned long long)handed, writer_still_in_flight, (unsigned long long)in.generation,
           (unsigned long long)out.generation, XI_WIDTH * XI_HEIGHT, 2 * XI_GUARD + XI_HEIGHT*(XI_PITCH-XI_WIDTH*4));
    b->pool_fini(&window);
    b->pool_fini(&device);
    b->pool_fini(&host);
    return 0;
}
