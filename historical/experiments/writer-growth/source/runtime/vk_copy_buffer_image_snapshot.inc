static int image_copy_source_readable(uint64_t address, const BufferImagePitch *pitch, RcRegistryPosition at) {
    const uint64_t count = buffer_image_runs(pitch), bytes = buffer_image_run_bytes(pitch);
    for (uint64_t i = 0; i < count; ++i) {
        const uint64_t row = address + i * pitch->stride;
        if (!vk_exec_effects_read_allowed(row, bytes) || rc_registry_read_range_at(rc_registry_runtime(),
                (RcSourceRange){RC_GUEST_COMPATIBILITY_BACKING, row, bytes}, at) != RC_REGISTRY_OK)
            return 0;
    }
    return 1;
}

static int image_copy_source_snapshot(VkExec *ex, uint64_t address, const BufferImagePitch *pitch,
    const VkMemSpan *selected, const Sub *destination, VkBufferImageCopy *region, VkBuffer *buffer,
    uint64_t *part, const char **decline) {
    const RcRegistryPosition at = vk_exec_resource_position();
    const uint64_t bytes = pitch->rows * pitch->row_bytes;
    *decline = "original-cut";
    if (!rc_registry_position_valid(at) || (at.ordinal & 1) || at.scene != ex->fence ||
        vk_exec_recording_fence() != ex->fence || vk_exec_turn_due()) return 0;
    *decline = "unsupported-range";
    // This staging path captures useful bytes. Oversized or heavily fragmented requests keep the direct path.
    if (bytes > 4*1024*1024 || buffer_image_runs(pitch) > 4096 || 256 % destination->bpb) return 0;
    *decline = "not-direct-import";
    if (!vk_regular_cpu_origin(address, pitch->size, selected)) return 0;
    const uint64_t mapping = mem_mapping_serial(), topology = vk_mem_gen();
    const uint64_t authority = rc_registry_authority_epoch(rc_registry_runtime());
    *decline = "overlapping-authority";
    if (!mapping || !topology || !authority || !image_copy_source_readable(address, pitch, at)) return 0;

    VkBuffer staged;
    VkDeviceSize offset;
    void *storage;
    *decline = "staging-capacity";
    uint8_t *data = vk_regular_transfer_scratch(ex, bytes, &staged, &offset, &storage);
    if (!data) return 0;
    *decline = "host-mapping";
    if (!mem_regular_read_hold(address, pitch->size)) return 0;
    const int current = mapping && mem_mapping_range_unchanged(address, pitch->size, mapping) &&
        topology == vk_mem_gen() && authority == rc_registry_authority_epoch(rc_registry_runtime());
    if (current) {
        const unsigned char *source = (const void *)(uintptr_t)address;
        if (pitch->stride == pitch->row_bytes) memcpy(data, source, (size_t)bytes);
        else for (uint64_t i = 0; i < pitch->rows; ++i)
            memcpy(data + pitch->row_bytes*i, source + pitch->stride*i, (size_t)pitch->row_bytes);
    }
    const int stable = current && authority == rc_registry_authority_epoch(rc_registry_runtime());
    mem_regular_read_release();
    if (!stable) return 0;

    // Preserve the selected texture geometry. Repack only the buffer rows into a tight immutable source.
    region->bufferOffset = offset;
    region->bufferRowLength = (uint32_t)(pitch->row_bytes / destination->bpb) * (uint32_t)destination->bw;
    *buffer = staged;
    *part = vk_regular_buffer_execute_use(storage, REGULAR_STORAGE_SCRATCH, staged);
    *decline = NULL;
    return 1;
}

static void image_copy_source_trace(uint64_t address, const Sub *destination, const BufferImagePitch *pitch,
    const VkBufferImageCopy *region, VkBuffer original, VkBuffer actual, uint64_t part, const char *decline) {
    if (!rt_knob("BUFFER_IMAGE_TRACE", "0")) return;
    static unsigned reports[2][2];
    const unsigned world = frame_step_world_us() >= 0;
    const unsigned captured = part != 0;
    if (__atomic_fetch_add(&reports[world][captured], 1, __ATOMIC_RELAXED) >= 12) return;
    const RcRegistryPosition at = vk_exec_resource_position();
    rt_log("resource-core buffer-image emitted copy=b2t result=%s world=%u scene=%llu ordinal=%llu part=%llu "
           "image=%p format=%u aspect=%u mip=%u layer=%u x=%d y=%d z=%d width=%u height=%u depth=%u "
           "address=%#llx selected_buffer=%p actual_buffer=%p actual_offset=%llu original_stride=%llu "
           "rows=%llu copied_bytes=%llu original_envelope=%llu",
           captured ? "immutable-rows" : decline, world, (unsigned long long)at.scene,
           (unsigned long long)at.ordinal, (unsigned long long)part, (void *)destination->img->image,
           (unsigned)destination->img->format, (unsigned)region->imageSubresource.aspectMask,
           region->imageSubresource.mipLevel, region->imageSubresource.baseArrayLayer,
           region->imageOffset.x, region->imageOffset.y, region->imageOffset.z,
           region->imageExtent.width, region->imageExtent.height,
           destination->img->type == VK_IMAGE_TYPE_3D ? region->imageExtent.depth : region->imageSubresource.layerCount,
           (unsigned long long)address, (void *)original, (void *)actual,
           (unsigned long long)region->bufferOffset, (unsigned long long)pitch->stride,
           (unsigned long long)pitch->rows, (unsigned long long)(pitch->row_bytes * pitch->rows),
           (unsigned long long)pitch->size);
}
