// One diagnostic frame, sampled after rendering scopes and at final resolve. Read a
// handful of scanlines to identify where object coverage first disappears.
enum { MOTION_TRACE_ROWS = 20, MOTION_TRACE_SCOPES = 64 };
typedef struct {
    VkBuffer buffer;
    VmaAllocation memory;
    float *map;
    uint64_t frame, fence, order;
    uint32_t width, height, colors, writes;
    int final;
} MotionTrace;

int vk_dlaa_motion_tracing(void) {
    return D.motion_trace_frame && D.motion_trace_frame == D.presents;
}

static void motion_trace_read(void *context) {
    MotionTrace *t = context;
    const VkCtx *c = vk_ctx();
    vmaInvalidateAllocation(c->vma, t->memory, 0, VK_WHOLE_SIZE);
    unsigned positive = 0, matched = 0, cleared = 0, stamped = 0, other = 0;
    uint32_t count = t->width * MOTION_TRACE_ROWS;
    const float *depth = t->map + count * 4;
    uint32_t tags[5] = {0};
    for (uint32_t i = 0; i < count; ++i) {
        const float *p = t->map + 4 * i;
        if (isfinite(p[3]) && p[3] > 1e-6f) {
            ++positive;
            if (t->final && p[2] == depth[i]) ++matched;
        } else if (p[3] <= -1 && p[3] > -2) ++stamped;
        else if (p[2] == 0 && p[3] == 0) ++cleared;
        else ++other;
    }
    // Sample the center column through the middle and lower part of the screen.
    for (unsigned i = 0; i < 5; ++i) {
        const float *v = t->map + 4 * ((10 + i) * t->width + t->width / 2) + 3;
        memcpy(tags + i, v, sizeof *v);
    }
    rt_log("velocity layers: frame %llu fence %llu stream %llu final %d colors %u writers %u samples %u positive %u "
           "equal %u cleared %u invalidated %u other %u center w %08x %08x %08x %08x %08x",
           (unsigned long long)t->frame, (unsigned long long)t->fence, (unsigned long long)t->order,
           t->final, t->colors, t->writes, count, positive, matched, cleared, stamped, other,
           tags[0], tags[1], tags[2], tags[3], tags[4]);
    vmaDestroyBuffer(c->vma, t->buffer, t->memory);
    free(t);
}

void vk_dlaa_motion_sample(VkExec *ex, int final) {
    const struct Size *e = D.last;
    if (!e || !e->clip_view || !vk_dlaa_motion_tracing()) return;
    if (!final && __atomic_fetch_add(&D.motion_trace_count, 1, __ATOMIC_RELAXED) >= MOTION_TRACE_SCOPES) return;
    MotionTrace *t = calloc(1, sizeof *t);
    if (!t) return;
    t->frame = D.presents;
    t->order = vk_exec_stream_pos();
    t->fence = ex->fence;
    t->width = e->w;
    t->height = e->h;
    t->colors = ex->pass_ncolor;
    t->final = final;
    t->writes = __atomic_load_n(&D.motion_writes, __ATOMIC_RELAXED);
    uint32_t samples = t->width * MOTION_TRACE_ROWS;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = samples * (final ? 20ull : 16ull),
                             .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    if (vmaCreateBuffer(vk_ctx()->vma, &bi, &ai, &t->buffer, &t->memory, &info) != VK_SUCCESS) {
        free(t);
        return;
    }
    t->map = info.pMappedData;
    full_barrier(ex->cb);
    for (int depth = 0; depth <= final; ++depth) {
        VkBufferImageCopy rows[MOTION_TRACE_ROWS];
        for (unsigned r = 0; r < MOTION_TRACE_ROWS; ++r) {
            rows[r] = (VkBufferImageCopy){.bufferOffset = depth ? samples * 16ull + r * e->w * 4ull : r * e->w * 16ull,
                .imageSubresource = {depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .imageOffset = {0, (int)((2 * r + 1) * e->h / (2 * MOTION_TRACE_ROWS)), 0},
                .imageExtent = {e->w, 1, 1}};
        }
        vkCmdCopyImageToBuffer(ex->cb, depth ? D.depth.image : e->object_clip, VK_IMAGE_LAYOUT_GENERAL,
                               t->buffer, MOTION_TRACE_ROWS, rows);
    }
    full_barrier(ex->cb);
    vk_completion_add(ex->fence, motion_trace_read, t);
}
