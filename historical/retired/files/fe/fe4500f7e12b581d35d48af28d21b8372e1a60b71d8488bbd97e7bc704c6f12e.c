VkSyncProgressResult vk_exec_copy_native_input(VkExec *ex, const VkMemSpan *span, VkMemSpanCapture *capture,
    const RcInterval *ranges, uint32_t count, RcRegistryPosition read, const VkExecNativeInputCopy *output) {
    if (vk_sync_stopping() || vk_device_is_lost()) return VK_SYNC_PROGRESS_STOPPED;
    if (!ex || x_cur != ex || rw_chunk || !span || !capture || !ranges || !count || !output ||
        !output->snapshot || !output->readback || !output->bytes || output->bytes > span->avail ||
        ((span->offset | output->bytes) & 3) || !output->words || !output->word_count || !output->record ||
        !rc_registry_provisional_read_current(rc_registry_runtime(), read)) return VK_SYNC_PROGRESS_UNAVAILABLE;
    for (uint32_t i = 0; i < output->word_count; i++) {
        const VkBufferCopy *word = &output->words[i];
        if ((word->srcOffset & 3) || word->size != 4 || word->dstOffset != (VkDeviceSize)i * 4 ||
            word->srcOffset > output->bytes - 4) return VK_SYNC_PROGRESS_UNAVAILABLE;
    }
    group_drain(ex, PW_OP);
    if (vk_exec_recording_failed()) return VK_SYNC_PROGRESS_STOPPED;
    if (!device_pointer_current(span, capture, ranges, count, read)) return VK_SYNC_PROGRESS_UNAVAILABLE;
    vk_exec_pass_end(ex);
    if (vk_exec_recording_failed()) return VK_SYNC_PROGRESS_STOPPED;
    if (!device_pointer_current(span, capture, ranges, count, read) || !vk_mem_span_record_input(capture, span))
        return VK_SYNC_PROGRESS_UNAVAILABLE;
    VkMemSpanCapture *native = vk_mem_span_capture_retain(capture);
    vk_exec_record_native_input_provider(ex, &native);
    output->record(ex->fence, output->context);
    vk_exec_barrier(ex);
    VkBufferCopy copy = {span->offset, 0, output->bytes};
    vkCmdCopyBuffer(ex->cb, span->buffer, output->snapshot, 1, &copy);
    VkBufferMemoryBarrier2 barrier = {.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask=VK_PIPELINE_STAGE_2_COPY_BIT, .srcAccessMask=VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask=VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
        .dstAccessMask=VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .buffer=output->snapshot, .size=output->bytes};
    VkDependencyInfo dependency = {.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .bufferMemoryBarrierCount=1, .pBufferMemoryBarriers=&barrier};
    vkCmdPipelineBarrier2(ex->cb, &dependency);
    vkCmdCopyBuffer(ex->cb, output->snapshot, output->readback, output->word_count, output->words);
    barrier.dstStageMask=VK_PIPELINE_STAGE_2_HOST_BIT;
    barrier.dstAccessMask=VK_ACCESS_2_HOST_READ_BIT;
    barrier.buffer=output->readback;
    barrier.size=(VkDeviceSize)output->word_count * 4;
    vkCmdPipelineBarrier2(ex->cb, &dependency);
    ex->recorded++;
    VkSyncProgressResult result = vk_exec_graphics_pool_progress(ex, 0);
    if (result == VK_SYNC_PROGRESS_COMPLETE && !device_pointer_current(span, capture, ranges, count, read))
        return VK_SYNC_PROGRESS_UNAVAILABLE;
    return result;
}
