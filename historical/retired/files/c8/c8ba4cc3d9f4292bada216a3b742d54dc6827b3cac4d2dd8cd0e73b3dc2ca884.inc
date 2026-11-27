typedef struct {
    RcBudgetTicket budget;
    uint64_t count;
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

static ImageRowsWrite *image_rows_begin(uint64_t address, const BufferImagePitch *pitch, const VkMemSpan *span) {
    const uint64_t count = buffer_image_runs(pitch);
    if (count < 2 || count > (SIZE_MAX - sizeof(ImageRowsWrite)) / sizeof(Range)) return NULL;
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
    *write = (ImageRowsWrite){budget, count};
    VkMemSpan row = *span;
    for (uint64_t i = 0; i < count; ++i) {
        const uint64_t offset = i * pitch->stride;
        row.offset = span->offset + offset;
        row.avail = span->avail - offset;
        prepare_gpu_write(&write->rows[i], address + offset, pitch->row_bytes, &row, NULL);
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
