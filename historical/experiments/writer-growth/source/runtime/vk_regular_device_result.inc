// Exact carrier/result joins are intentionally narrower than physical custody. The common registry
// must know every byte's earlier native result before a fixed-placement indirect or transfer read.
static RcRegistryBufferLocation regular_buffer_location(const VkRegularDeviceRead *claim) {
    return (RcRegistryBufferLocation){claim->allocation, claim->incarnation, claim->descriptor.offset};
}

static int regular_device_result_at(const VkRegularDeviceRead *read) {
    return read->owner && read->interval.mapping &&
        rc_registry_buffer_preserve_input_at(rc_registry_runtime(),
            (RcRegistryBufferSpan){read->interval, regular_buffer_location(read)}, read->at,
            read->initialized) == RC_REGISTRY_OK;
}


static int regular_device_prepare_input(uint64_t address, uint64_t bytes, const VkMemSpan *selected,
                                        RcRegistryPosition at, VkRegularDeviceRead *read) {
    if (!vk_regular_device_read(address, bytes, selected, at, read)) return 0;
    read->ordered_result = regular_device_result_at(read);
    return 1;
}
