// This offscreen fragment uses the real ordinary render-state and copy operations. The optional queue gate
// keeps the earlier actually handed draw live while the second original stream records its Vulkan copy.
#include "focused_placed_spv.h"

typedef struct {
    prog_t program;
    uint8_t control[2][0x880], code[2][0x80];
} FpProgram;

static uintptr_t fp_uncertified_seed, fp_opaque_target;
int focused_placed_forget_seed(uintptr_t address) { return fp_uncertified_seed && fp_uncertified_seed == address; }
int focused_placed_opaque_copy_target(uintptr_t address) { return fp_opaque_target && fp_opaque_target == address; }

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

// Probe-only, disjoint actual draw. Its conservative declaration is intentional so that the ordinary
// opaque reservation, native recording stamp and queue disposition can be tested without touching the D32 plane.
static unsigned fp_frontier_case, fp_frontier_tag;
static const prog_t *fp_frontier_program;
static int fp_frontier_cancel;
static uint64_t fp_frontier_canceled_scene;
static struct {
    int stamped, completed, maybe, unhanded, closed;
} fp_frontier_stat;

unsigned focused_frontier_guard(const prog_t *program, unsigned opcode) {
    return program && program == fp_frontier_program && opcode == OP_DRAW ? fp_frontier_tag : 0;
}

int focused_frontier_disposition(uint64_t scene, int recorded) {
    if (!recorded || !fp_frontier_cancel) return recorded;
    fp_frontier_cancel = 0;
    fp_frontier_canceled_scene = scene;
    return 0;
}

void focused_frontier_note(RcRegistryPosition at, int opaque, int completed, int maybe, int unhanded,
                           RcRegistryGraphicsStamp stamp) {
    if (!fp_frontier_tag || !opaque) return;
    fp_frontier_stat = (typeof(fp_frontier_stat)){.stamped = !!stamp.part, .completed = completed,
                                                .maybe = maybe, .unhanded = unhanded};
    printf("focused-placed-frontier-effect: tag=%u scene=%llu ordinal=%llu complete=%d maybe=%d unhanded=%d "
           "epoch=%llu point=%llu part=%llu\n", fp_frontier_tag, (unsigned long long)at.scene,
           (unsigned long long)at.ordinal, completed, maybe, unhanded, (unsigned long long)stamp.epoch,
           (unsigned long long)stamp.point, (unsigned long long)stamp.part);
}

void focused_frontier_settled(RcRegistryPosition at, int closed, RcRegistryResult result) {
    if (!fp_frontier_tag) return;
    fp_frontier_stat.closed = closed;
    printf("focused-placed-frontier-guard: tag=%u scene=%llu ordinal=%llu closed=%d result=%d\n", fp_frontier_tag,
           (unsigned long long)at.scene, (unsigned long long)at.ordinal, closed, result);
}

static uint64_t fp_frontier_draw(const GfxBackend *b, const FpProgram *program, const tex_t *outsider,
                                 unsigned tag, int canceled) {
    _Alignas(8) uint8_t commands[4096];
    uint8_t *end = put(commands, OP_BEGIN, NULL, 0);
    memset(&fp_frontier_stat, 0, sizeof(fp_frontier_stat));
    fp_frontier_tag = tag;
    fp_frontier_cancel = canceled;
    fp_frontier_canceled_scene = 0;
    end = fp_draw(end, program, outsider, 0);
    const uint64_t fence = xi_submit(b, commands, end);
    b->finish();
    fp_frontier_tag = 0;
    return canceled ? fp_frontier_canceled_scene : fence;
}

static int fp_rendered_depth(const GfxBackend *b, uint8_t *guest, int keep_in_flight, int opaque) {
    pool_t device = {.magic=NVN_POOL_MAGIC, .flags=0x18c, .mem=guest+0xa00000,
                     .game_mem=guest+0xa00000, .size=0x100000};
    pool_t window = {.magic=NVN_POOL_MAGIC, .flags=0x2a1, .mem=(uint8_t *)(uintptr_t)RT_GPU_VA_BASE, .size=0x100000};
    pool_t host = {.magic=NVN_POOL_MAGIC,.flags=0x22,.mem=guest+0x800000,.game_mem=guest+0x800000,.size=0x100000};
    CHECK(b->pool_init(&device) && b->pool_init(&window) && b->pool_init(&host) && c0_map(b, &window, &device),
          "real planned pool for placed Vulkan draw source and copy destination");
    FpProgram program = {0};
    if (fp_program(&program)) return 1;
    FpProgram other = {0};
    tex_t outsider;
    RcRegistryOpaqueFrontier previous = {0};
    uint64_t superseding = 0;
    if (fp_frontier_case) {
        if (fp_program(&other)) return 1;
        xi_init_texture(&outsider, &host, 0x70000, NVN_FORMAT_RGBA8);
        fp_frontier_program = &other.program;
        // Every arm has a genuinely issued and physically completed unresolved graphics effect.
        const uint64_t settled = fp_frontier_draw(b, &other, &outsider, 1, 0);
        CHECK(settled && fp_frontier_stat.stamped && fp_frontier_stat.closed && fp_frontier_stat.completed && !fp_frontier_stat.maybe,
              "actual earlier opaque draw settled with a real graphics queue stamp");
        previous = rc_registry_opaque_frontier_before(rc_registry_runtime(), vk_sync_graphics_queue_epoch(),
            (RcRegistryPosition){settled + 1, 1});
        CHECK(previous.epoch && previous.point && previous.revision, "actual closed opaque prefix confirmed");
        if (fp_frontier_case == 3 || fp_frontier_case == 4) {
            superseding = fp_frontier_draw(b, &other, &outsider, fp_frontier_case, fp_frontier_case == 4);
            CHECK(superseding && (fp_frontier_case == 4 ? fp_frontier_stat.unhanded && !fp_frontier_stat.completed :
                  !fp_frontier_stat.closed && fp_frontier_stat.completed), "actual unknown or canceled later effect");
        }
    }

    tex_t source, dest;
    xi_init_texture(&source, &window, 0x10000, NVN_FORMAT_DEPTH32F);
    xi_init_texture(&dest, &window, opaque ? 0x40200 : 0x40000, NVN_FORMAT_DEPTH32F);
    if (opaque) fp_opaque_target = (uintptr_t)dest.mem;
    _Alignas(8) uint8_t warm[4096], draw[4096], copy[4096];
    uint8_t *end = put(warm, OP_BEGIN, NULL, 0);
    if (opaque) {
        fp_uncertified_seed = (uintptr_t)source.mem;
        const p_set_rt prepared = {.depth=&source}, detached = {0};
        end = put(end, OP_SET_RT, &prepared, sizeof prepared);
        const p_viewports vp = {.n=1,.v={{0,0,XI_WIDTH,XI_HEIGHT,0,1}}};
        end = put(end, OP_VIEWPORTS, &vp, sizeof vp);
        // The first scissored draw makes the actual depth layout current without an authored whole clear.
        end = fp_draw(end, &program, &source, 1);
        end = put(end, OP_SET_RT, &detached, sizeof detached);
    } else end = ft_clear(end, &source, 0.25f);
    end = ft_clear(end, &dest, 0.125f);
    const uint64_t seed_scene = xi_submit(b, warm, end);
    CHECK(seed_scene, "real known full source and destination Vulkan initialization");
    if (fp_frontier_case == 2) {
        superseding = fp_frontier_draw(b, &other, &outsider, 2, 0);
        CHECK(superseding > seed_scene && fp_frontier_stat.stamped && fp_frontier_stat.closed && fp_frontier_stat.completed,
              "different real completed opaque output after source initialization");
    }

    VkImage input, output;
    VkNativeImageFact in, out;
    if (fp_snapshot(&source, 1, &input, &in) || fp_snapshot(&dest, !opaque, &output, &out)) return 1;
    CHECK((opaque || in.placement.memory == out.placement.memory) && !vk_native_placed_overlap(input, output),
          "distinct physical source and destination footprint");
    uint8_t *report = host.mem + 0x40000;
    memset(report, 0xac, XI_BYTES);
    b->guest_written((uintptr_t)report, XI_BYTES);
    end = put(draw, OP_BEGIN, NULL, 0);
    end = fp_draw(end, &program, &source, 1);
    put(end, OP_END, NULL, 0);
    end = put(copy, OP_BEGIN, NULL, 0);
    // Device writes outside both image requirements remain ordered and do not displace the source.
    const p_clear_buf other_range = {(uintptr_t)window.mem + 0x80000, 256, UINT32_C(0x7d1585a1), 0};
    end = put(end, OP_CLEAR_BUF, &other_range, sizeof other_range);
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
    const VkSemaphoreSignalInfo release = {.sType=VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,.semaphore=gate,.value=1};
    const VkSemaphoreSubmitInfo wait = {.sType=VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,.semaphore=gate,
                                        .value=1,.stageMask=VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    const VkSubmitInfo2 queued = {.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO_2,.waitSemaphoreInfoCount=1,.pWaitSemaphoreInfos=&wait};
    vk_queue_lock();
    const VkResult waiting = vkQueueSubmit2(ctx->gfx_queue, 1, &queued, VK_NULL_HANDLE);
    vk_queue_unlock();
    CHECK(waiting == VK_SUCCESS, "actual graphics queue holds the upcoming physical writer");
    if (!keep_in_flight) CHECK(vkSignalSemaphore(ctx->device, &release) == VK_SUCCESS, "allow waited writer to execute now");
    const uint64_t writer_stream = (uintptr_t)draw, reader_stream = (uintptr_t)copy;
    const uint64_t writer = b->submit(&writer_stream, 1);
    const uint64_t handed = vk_sync_handed_final_fence();
    if (!keep_in_flight) {
        CHECK(writer && b->fence_wait(writer, UINT64_C(5000000000)), "public wait for actual earlier native writer");
        uint64_t complete_upload;
        vk_upload_progress(NULL, &complete_upload);
        vk_texture_uses_complete(writer, complete_upload);
    }
    const int writer_still_in_flight = writer && !b->fence_wait(writer, 0);
    const uint64_t reader = b->submit(&reader_stream, 1);
    const VkResult signaled = keep_in_flight ? vkSignalSemaphore(ctx->device, &release) : VK_SUCCESS;
    const int done = reader && b->fence_wait(reader, UINT64_C(5000000000));
    if (done) vkDestroySemaphore(ctx->device, gate, NULL);
    CHECK(signaled == VK_SUCCESS && done && writer > seed_scene && handed >= writer &&
          writer_still_in_flight == keep_in_flight && reader > writer,
          "copy recorded after genuinely handed writer in requested pending or completed state");
    b->guest_read((uintptr_t)report, XI_BYTES);
    if (!opaque) {
        if (ft_check(report, 0, 0)) return 1;
    } else {
        for (unsigned i=0; i<XI_BYTES;) {
            if (i>=XI_GUARD && i<XI_GUARD+XI_HEIGHT*XI_PITCH && (i-XI_GUARD)%XI_PITCH<XI_WIDTH*4) {
                const unsigned x = ((i-XI_GUARD)%XI_PITCH)/4, y = (i-XI_GUARD)/XI_PITCH;
                uint32_t value;
                memcpy(&value, report+i, sizeof value);
                CHECK(value == (ft_source_patch(x,y) ? UINT32_C(0x3f400000) : 0u), "exact copy of opaque bound native bytes");
                i += 4;
            } else {
                CHECK(report[i] == 0xac, "opaque native copy still preserves requested row and slice guards");
                ++i;
            }
        }
    }
    printf("focused-placed-attachment: seed=%llu writer=%llu reader=%llu handed=%llu prior_inflight=%d "
           "source_birth=%llu destination_birth=%llu pixels=%u guards=%u opaque=%d disjoint=%#llx\n",
           (unsigned long long)seed_scene, (unsigned long long)writer, (unsigned long long)reader,
           (unsigned long long)handed, writer_still_in_flight, (unsigned long long)in.generation,
           (unsigned long long)out.generation, XI_WIDTH * XI_HEIGHT, 2 * XI_GUARD + XI_HEIGHT*(XI_PITCH-XI_WIDTH*4), opaque,
           (unsigned long long)other_range.addr);
    if (fp_frontier_case) {
        const RcRegistryWrite unknown = rc_registry_unresolved_guard(rc_registry_runtime());
        printf("focused-placed-frontier: mode=%u seed=%llu reader=%llu superseding=%llu settled_epoch=%llu "
               "settled_point=%llu settled_revision=%llu unresolved=%llu source_birth=%llu pixels=%u guards=%u\n",
               fp_frontier_case, (unsigned long long)seed_scene, (unsigned long long)reader,
               (unsigned long long)superseding, (unsigned long long)previous.epoch, (unsigned long long)previous.point,
               (unsigned long long)previous.revision, (unsigned long long)unknown.id,
               (unsigned long long)in.generation, XI_WIDTH * XI_HEIGHT, 2 * XI_GUARD + XI_HEIGHT*(XI_PITCH-XI_WIDTH*4));
    }
    fp_uncertified_seed = 0;
    fp_opaque_target = 0;
    b->pool_fini(&window);
    b->pool_fini(&device);
    b->pool_fini(&host);
    return 0;
}
