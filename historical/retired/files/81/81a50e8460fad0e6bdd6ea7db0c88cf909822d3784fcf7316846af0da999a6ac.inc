static int regular_cpu_read_select(VkRegularBufferRead *read, const VkMemSpan *span, const char **reason) {
    RcRegistry *registry = rc_registry_runtime();
    const uint64_t address = read->address, bytes = read->bytes;
    read->topology = vk_mem_gen();
    read->mapping = mem_mapping_serial();
    read->protection = mem_protection_serial();
    read->authority = rc_registry_authority_epoch(registry);
    *reason = "source-provider";
    if (!read->topology || !regular_raw_extent(address, bytes)) return 0;
    read->origin = vk_regular_cpu_origin(address, bytes, span);
    if (!read->origin) return 0;
    *reason = "earlier-or-overlapping-authority";
    if (!regular_permissions(address, bytes, read->position, 1)) return 0;
    *reason = "original-mapping-or-cut-changed";
    return read->mapping && read->authority;
}

static const uint8_t *regular_cpu_read_hold(const VkRegularBufferRead *read, const char **reason) {
    const uint64_t address = read->address, bytes = read->bytes;
    *reason = "cpu-exposure-unavailable";
    if (!mem_regular_read_hold(address, bytes)) return NULL;
    *reason = "original-mapping-or-cut-changed";
    if (read->topology != vk_mem_gen() || read->authority != rc_registry_authority_epoch(rc_registry_runtime()) ||
        !mem_mapping_range_unchanged(address, bytes, read->mapping)) {
        mem_regular_read_release();
        return NULL;
    }
    *reason = NULL;
    return (const uint8_t *)(uintptr_t)address;
}
