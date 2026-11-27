typedef struct {
    uint32_t refs;
    VkPreparedStaging stage;
} PoolIndexReadback;

typedef struct {
    PoolIndexReadback *readback;
    PoolIndexSnapshot *snapshots[VK_EXEC_NATIVE_INPUT_COPY_LIMIT];
    uint32_t count;
} PoolIndexBatchOwner;

static void pool_index_readback_release(void *arg) {
    PoolIndexReadback *owner = arg;
    if (!__atomic_sub_fetch(&owner->refs, 1, __ATOMIC_ACQ_REL)) {
        vk_staging_prepare_cancel(&owner->stage);
        free(owner);
    }
}

static void pool_index_readback_cancel(void *arg, int may_have_executed) {
    (void)may_have_executed;
    pool_index_readback_release(arg);
}

static void pool_index_batch_record(uint64_t fence, void *context) {
    PoolIndexBatchOwner *owner = context;
    for (uint32_t i = 0; i < owner->count; i++) pool_index_snapshot_record(fence, owner->snapshots[i]);
    __atomic_add_fetch(&owner->readback->refs, 1, __ATOMIC_RELAXED);
    vk_completion_add_owned(fence, pool_index_readback_release, pool_index_readback_cancel, owner->readback);
}

typedef struct {
    PoolIndexInput *input;
    VkBufferCreateInfo info;
    VmaAllocationCreateInfo placement;
    VkBufferCopy words[VK_EXEC_NATIVE_INPUT_WORD_LIMIT];
} PoolIndexCopyPreparation;

int vk_exec_pool_index_inputs_resolve(VkExec *ex, VkExecGraphicsDraw *draw) {
    PoolIndexInputs *inputs = draw->pool_index_inputs;
    if (!inputs) return 0;
    PoolIndexCopyPreparation plan[VK_EXEC_NATIVE_INPUT_COPY_LIMIT];
    uint32_t count = 0;
    VkDeviceSize readback_bytes = 0;
    VkResult result = VK_SUCCESS;
    RcAdmissionVector peak = {{0}};
    RcVmaRequest request = {.producer = RC_BUDGET_BUFFER};
    const VmaAllocationCreateInfo device = {.usage=VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    for (uint32_t i = 0; i < inputs->count; i++) {
        PoolIndexInput *input = &inputs->values[i];
        if (!input->word_count || input->gpu_words_ready) continue;
        if (count == VK_EXEC_NATIVE_INPUT_COPY_LIMIT || input->word_count > VK_EXEC_NATIVE_INPUT_WORD_LIMIT ||
            !pool_index_input_current(ex, draw->read_position, input)) return 0;
        PoolIndexCopyPreparation *item = &plan[count++];
        item->input = input;
        item->info = (VkBufferCreateInfo){.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size=input->descriptor.range,
            .usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        RcAdmissionVector component;
        result = resource_core_vma_buffer_peak(&request, &item->info, &device, &item->placement, &component);
        if (result != VK_SUCCESS || !fixed_peak_add(&peak, &component)) return 0;
        for (uint32_t j = 0; j < input->word_count; j++, readback_bytes += 4)
            item->words[j] = (VkBufferCopy){input->offsets[j], readback_bytes, 4};
    }
    if (!count) return 0;
    PoolIndexReadback *readback = calloc(1, sizeof *readback);
    if (!readback) return 0;
    readback->refs = 1;
    PoolIndexBatchOwner owner = {.readback=readback,.count=count};
    VkExecNativeInputCopy copies[VK_EXEC_NATIVE_INPUT_COPY_LIMIT];
    RcBudgetTicket joint = {0};
    RcAdmissionVector staging_peak;
    result = vk_staging_prepare_plan(readback_bytes, &readback->stage, &staging_peak);
    if (result == VK_SUCCESS && (!fixed_peak_add(&peak, &staging_peak) ||
        resource_core_budget_reserve(request.producer, 0, &peak, &joint) != RC_ADMISSION_OK)) result = VK_NOT_READY;
    if (result != VK_SUCCESS) goto fail;
    request.peak_ticket = &joint;
    for (uint32_t i = 0; i < count && result == VK_SUCCESS; i++) {
        PoolIndexCopyPreparation *item = &plan[i];
        PoolIndexInput *input = item->input;
        PoolIndexSnapshot *snapshot = calloc(1, sizeof *snapshot);
        if (!snapshot) {
            result = VK_ERROR_OUT_OF_HOST_MEMORY;
            break;
        }
        snapshot->refs = 1;
        result = resource_core_vma_create_buffer(&request, vk_ctx()->vma, &item->info, &item->placement,
                                                  &snapshot->buffer, &snapshot->allocation, NULL, NULL);
        if (result != VK_SUCCESS) {
            free(snapshot);
            break;
        }
        owner.snapshots[i] = snapshot;
        copies[i] = (VkExecNativeInputCopy){&input->span,input->native,input->ranges,input->range_count,
            snapshot->buffer,input->descriptor.range,item->words,input->word_count};
    }
    if (result == VK_SUCCESS) result = vk_staging_prepare_allocate(&readback->stage, &joint, 0);
    if (resource_core_budget_cancel(&joint) != RC_ADMISSION_OK)
        rt_fatal("vk: finite bindless copy batch lost its capacity reservation");
    if (result != VK_SUCCESS) goto fail;

    VkSyncProgressResult progress = vk_exec_copy_native_inputs(ex, draw->read_position, copies, count,
        readback->stage.buffer, pool_index_batch_record, &owner);
    for (uint32_t i = 0; i < count; i++)
        pool_index_trace(draw->read_position, "native-copy-batch", progress, plan[i].input, count);
    if (progress != VK_SYNC_PROGRESS_COMPLETE) goto fail;
    result = vmaInvalidateAllocation(vk_ctx()->vma, readback->stage.allocation, 0, readback_bytes);
    if (result != VK_SUCCESS) goto fail;
    for (uint32_t i = 0; i < count; i++) {
        PoolIndexInput *input = plan[i].input;
        const uint8_t *words = readback->stage.map;
        memcpy(input->words, words + plan[i].words[0].dstOffset, (size_t)input->word_count * 4);
        input->snapshot = owner.snapshots[i];
        input->descriptor.buffer = input->snapshot->buffer;
        input->recorded_copy = input->gpu_words_ready = 1;
    }
    vk_staging_prepare_cancel(&readback->stage);
    pool_index_readback_release(readback);
    return 1;

fail:
    if (result == VK_ERROR_DEVICE_LOST) vk_device_lost_check(result, "capturing finite bindless input words");
    for (uint32_t i = 0; i < count; i++) pool_index_snapshot_release(owner.snapshots[i]);
    pool_index_readback_release(readback);
    return 0;
}
