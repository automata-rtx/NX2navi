VkSyncProgressResult vk_exec_copy_native_inputs(VkExec *ex, RcRegistryPosition read, const VkExecNativeInputCopy *copies,
    uint32_t count, VkBuffer readback, VkExecNativeInputCopyRecord on_record, void *context) {
    if (vk_sync_stopping() || vk_device_is_lost()) return VK_SYNC_PROGRESS_STOPPED;
    if (!ex || x_cur != ex || rw_chunk || !copies || !count || count > VK_EXEC_NATIVE_INPUT_COPY_LIMIT ||
        !readback || !on_record || !rc_registry_provisional_read_current(rc_registry_runtime(), read))
        return VK_SYNC_PROGRESS_UNAVAILABLE;
    VkDeviceSize readback_size = 0;
    for (uint32_t i = 0; i < count; i++) {
        const VkExecNativeInputCopy *input = &copies[i];
        if (!input->span || !input->capture || !input->ranges || !input->range_count ||
            input->bytes < 4 || input->bytes > input->span->avail || ((input->span->offset | input->bytes) & 3) ||
            !input->words || !input->word_count || input->word_count > VK_EXEC_NATIVE_INPUT_WORD_LIMIT)
            return VK_SYNC_PROGRESS_UNAVAILABLE;
        for (uint32_t j = 0; j < input->word_count; j++) {
            const VkBufferCopy *word = &input->words[j];
            if ((word->srcOffset & 3) || word->size != 4 || word->dstOffset != readback_size ||
                word->srcOffset > input->bytes - 4) return VK_SYNC_PROGRESS_UNAVAILABLE;
            readback_size += 4;
        }
    }
    group_drain(ex, PW_OP);
    if (vk_exec_recording_failed()) return VK_SYNC_PROGRESS_STOPPED;
    for (uint32_t i = 0; i < count; i++) {
        const VkExecNativeInputCopy *input = &copies[i];
        if (!pool_native_read_current(input->span, input->capture, input->ranges, input->range_count, read))
            return VK_SYNC_PROGRESS_UNAVAILABLE;
    }
    vk_exec_pass_end(ex);
    if (vk_exec_recording_failed()) return VK_SYNC_PROGRESS_STOPPED;
    for (uint32_t i = 0; i < count; i++) {
        const VkExecNativeInputCopy *input = &copies[i];
        if (!pool_native_read_current(input->span, input->capture, input->ranges, input->range_count, read) ||
            !vk_mem_span_record_input(input->capture, input->span)) return VK_SYNC_PROGRESS_UNAVAILABLE;
    }
    for (uint32_t i = 0; i < count; i++) {
        VkMemSpanCapture *native = vk_mem_span_capture_retain(copies[i].capture);
        vk_exec_record_native_input_provider(ex, &native);
    }
    on_record(ex->fence, context);
    vk_exec_barrier(ex);
    VkBufferMemoryBarrier2 barriers[VK_EXEC_NATIVE_INPUT_COPY_LIMIT];
    uint32_t snapshots = 0;
    for (uint32_t i = 0; i < count; i++) {
        const VkExecNativeInputCopy *input = &copies[i];
        if (!input->snapshot) continue;
        VkBufferCopy copy = {input->span->offset, 0, input->bytes};
        vkCmdCopyBuffer(ex->cb, input->span->buffer, input->snapshot, 1, &copy);
        barriers[snapshots++] = (VkBufferMemoryBarrier2){.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
            .srcStageMask=VK_PIPELINE_STAGE_2_COPY_BIT, .srcAccessMask=VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .dstStageMask=VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
            .dstAccessMask=VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
            .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
            .buffer=input->snapshot, .size=input->bytes};
    }
    VkDependencyInfo dependency = {.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .bufferMemoryBarrierCount=snapshots, .pBufferMemoryBarriers=barriers};
    if (snapshots) vkCmdPipelineBarrier2(ex->cb, &dependency);
    for (uint32_t i = 0; i < count; i++) {
        const VkExecNativeInputCopy *input = &copies[i];
        if (input->snapshot) {
            vkCmdCopyBuffer(ex->cb, input->snapshot, readback, input->word_count, input->words);
        } else {
            VkBufferCopy direct[VK_EXEC_NATIVE_INPUT_WORD_LIMIT];
            for (uint32_t j = 0; j < input->word_count; j++) {
                direct[j] = input->words[j];
                direct[j].srcOffset += input->span->offset;
            }
            vkCmdCopyBuffer(ex->cb, input->span->buffer, readback, input->word_count, direct);
        }
    }
    VkBufferMemoryBarrier2 host = {.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask=VK_PIPELINE_STAGE_2_COPY_BIT, .srcAccessMask=VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask=VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask=VK_ACCESS_2_HOST_READ_BIT,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .buffer=readback, .size=readback_size};
    dependency.bufferMemoryBarrierCount = 1;
    dependency.pBufferMemoryBarriers = &host;
    vkCmdPipelineBarrier2(ex->cb, &dependency);
    ex->recorded++;
    VkSyncProgressResult result = vk_exec_graphics_pool_progress(ex, 0);
    for (uint32_t i = 0; i < count && result == VK_SYNC_PROGRESS_COMPLETE; i++) {
        const VkExecNativeInputCopy *input = &copies[i];
        if (!pool_native_read_current(input->span, input->capture, input->ranges, input->range_count, read))
            result = VK_SYNC_PROGRESS_UNAVAILABLE;
    }
    return result;
}
