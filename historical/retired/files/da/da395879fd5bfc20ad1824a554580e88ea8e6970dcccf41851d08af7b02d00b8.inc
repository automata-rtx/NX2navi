typedef struct {
    RcBudgetTicket budget;
    uint64_t count, projected;
    Range rows[];
} ImageRowsWrite;

static void image_rows_release(ImageRowsWrite *write) {
    RcBudgetTicket budget = write->budget;
    regular_payload_free(write, &budget);
}

static void image_rows_completed(void *arg) {
    ImageRowsWrite *write = arg;
    for (uint64_t i = 0; i < write->count; ++i) guest_written_apply(&write->rows[i]);
    image_rows_release(write);
}

static void image_rows_canceled(void *arg, int may_have_executed) {
    ImageRowsWrite *write = arg;
    for (uint64_t i = 0; i < write->count; ++i) guest_written_abandon(&write->rows[i], may_have_executed);
    image_rows_release(write);
}

static ImageRowsWrite *image_rows_begin(uint64_t address, const BufferImagePitch *pitch, const VkMemSpan *span,
                                       int public_projection) {
    const uint64_t count = buffer_image_runs(pitch);
    if (count < 2 || count > COPY_PUBLIC_ROW_LIMIT || count > (SIZE_MAX - sizeof(ImageRowsWrite)) / sizeof(Range)) return NULL;
    const uint64_t allocation = sizeof(ImageRowsWrite) + count * sizeof(Range);
    RcAdmissionVector cost = {{0}};
    cost.amount[RC_BUDGET_RAM] = cost.amount[RC_BUDGET_COMMIT] = allocation;
    RcBudgetTicket budget = {0};
    if (resource_core_budget_reserve(RC_BUDGET_BUFFER, 1, &cost, &budget) != RC_ADMISSION_OK) return NULL;
    ImageRowsWrite *write = malloc((size_t)allocation);
    if (!write) {
        resource_core_budget_cancel(&budget);
        return NULL;
    }
    if (resource_core_budget_materialize(&budget, &cost) != RC_ADMISSION_OK)
        rt_fatal("vk: texture-to-buffer row metadata reservation changed");
    *write = (ImageRowsWrite){.budget=budget, .count=count};
    VkMemSpan row = *span;
    for (uint64_t i = 0; i < count; ++i) {
        const uint64_t offset = i * pitch->stride;
        row.offset = span->offset + offset;
        row.avail = span->avail - offset;
        ResourceRawReadback readback = {0};
        const int bound = public_projection && vk_regular_raw_readback(address + offset, pitch->row_bytes, &row, &readback);
        readback.image_transfer = 1;
        write->projected += prepare_gpu_write(&write->rows[i], address + offset, pitch->row_bytes, &row,
                                             bound ? &readback : NULL, 1);
    }
    return write;
}

static void image_rows_writeback(const BufferImagePitch *pitch, const VkMemSpan *span) {
    const uint64_t count = buffer_image_runs(pitch), bytes = buffer_image_run_bytes(pitch);
    VkMemSpan row = *span;
    for (uint64_t i = 0; i < count; ++i) {
        const uint64_t offset = i * pitch->stride;
        row.offset = span->offset + offset;
        row.avail = span->avail - offset;
        vk_mem_gpu_wrote(&row, bytes);
    }
}

static void image_rows_host_barrier(VkExec *ex, const VkMemSpan *span, uint64_t envelope) {
    const VkBufferMemoryBarrier2 barrier = {.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask=VK_PIPELINE_STAGE_2_COPY_BIT,.srcAccessMask=VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask=VK_PIPELINE_STAGE_2_HOST_BIT,.dstAccessMask=VK_ACCESS_2_HOST_READ_BIT,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .buffer=span->buffer,.offset=span->offset,.size=envelope};
    const VkDependencyInfo dependency = {.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .bufferMemoryBarrierCount=1,.pBufferMemoryBarriers=&barrier};
    vkCmdPipelineBarrier2(ex->cb, &dependency);
    ex->recorded++;
}

static void image_copy_destination_trace(uint64_t address, const Sub *source, const BufferImagePitch *pitch,
                                          const VkMemSpan *span, const VkTransferImageRead *read, uint64_t projected) {
    if (!rt_knob("BUFFER_IMAGE_TRACE", "0")) return;
    static unsigned reports[2][2];
    const unsigned world = frame_step_world_us() >= 0;
    if (__atomic_fetch_add(&reports[world][projected != 0], 1, __ATOMIC_RELAXED) >= 12) return;
    const RcRegistryPosition at = vk_exec_resource_position();
    rt_log("resource-core buffer-image emitted copy=t2b result=%s world=%u scene=%llu ordinal=%llu part=%llu "
           "origin=%s source_reason=%s source_owner=%llu source_serial=%llu source_writer_fence=%llu "
           "image=%p format=%u aspect=%u width=%u height=%u depth=%u address=%#llx buffer=%p offset=%llu "
           "stride=%llu rows=%llu runs=%llu projected_runs=%llu copied_bytes=%llu envelope=%llu",
           projected ? "public-readback" : read->part ? "destination-unproved" : "source-unproved", world,
           (unsigned long long)at.scene, (unsigned long long)at.ordinal, (unsigned long long)read->part,
           read->origin, read->reason, (unsigned long long)read->owner, (unsigned long long)read->serial,
           (unsigned long long)read->writer_fence, (void *)(read->part ? read->image : source->img->image), (unsigned)source->img->format, (unsigned)source->aspect,
           source->w, source->h, source->nz, (unsigned long long)address, (void *)span->buffer,
           (unsigned long long)span->offset, (unsigned long long)pitch->stride, (unsigned long long)pitch->rows,
           (unsigned long long)buffer_image_runs(pitch), (unsigned long long)projected,
           (unsigned long long)(pitch->row_bytes * pitch->rows), (unsigned long long)pitch->size);
}

static void image_rows_end(VkExec *ex, ImageRowsWrite *write, const BufferImagePitch *pitch,
                           const VkMemSpan *span) {
    resource_effects_buffers_commit();
    image_rows_writeback(pitch, span);
    for (uint64_t i = 0; i < write->count; ++i) {
        Range *range = &write->rows[i];
        vk_usnap_drop(range->addr, range->size);
        if (!range->gpu_only) vk_mem_gpu_pending(range->addr, range->size);
        range->fence = ex->fence;
    }
    vk_completion_add_owned(ex->fence, image_rows_completed, image_rows_canceled, write);
}
