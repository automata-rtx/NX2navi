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
