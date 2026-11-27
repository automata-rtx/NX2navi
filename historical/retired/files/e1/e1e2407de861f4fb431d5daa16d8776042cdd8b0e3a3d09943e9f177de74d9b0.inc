static int regular_index_decline(uint64_t address, uint64_t bytes, const char *reason, const VkMemSpan *span) {
    static int trace;
    int state = __atomic_load_n(&trace, __ATOMIC_RELAXED);
    if (!state) {
        state = 1 + (rt_knob("REGULAR_BUFFER_DECLINE_TRACE", "0") == 1);
        __atomic_store_n(&trace, state, __ATOMIC_RELAXED);
    }
    if (state == 2) {
        static uint64_t windows[4];
        uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), window = frame / 120 + 1;
        if (__atomic_exchange_n(&windows[frame & 3], window, __ATOMIC_RELAXED) != window) {
            RcRegistryPosition at = vk_exec_resource_position();
            rt_log("resource-core regular-buffer declined role=index scene=%llu ordinal=%llu frame=%llu "
                   "address=%#llx bytes=%llu span_class=%d device_alloc=%u reason=%s",
                   (unsigned long long)at.scene, (unsigned long long)at.ordinal, (unsigned long long)frame,
                   (unsigned long long)address, (unsigned long long)bytes, span->cls, (unsigned)(span->alloc != NULL), reason);
        }
    }
    return 0;
}

static int regular_index_input(VkExec *ex, uint64_t address, uint64_t bytes, int restart,
                               const VkMemSpan *span, VkRegularBufferRead *out) {
    if (!regular_scope_ready(ex)) return regular_index_decline(address, bytes, "recording-scope", span);
    if (!address || !bytes || bytes > REGULAR_RAW_LIMIT || bytes > UINT64_MAX - address ||
        !regular_raw_extent(address, bytes))
        return regular_index_decline(address, bytes, "input-extent", span);
    VkRegularBufferRead *old = regular_lookup(ex, REGULAR_BUFFER_INDEX, NVN_INDEX_TYPE_UNSIGNED_BYTE, address, bytes);
    if (old) { *out = *old; return 1; }
    if (!regular_room(ex->dc)) return regular_index_decline(address, bytes, "read-list-capacity", span);

    RcRegistry *registry = rc_registry_runtime();
    VkRegularBufferRead read = {.position = vk_exec_resource_position(), .address = address, .bytes = bytes,
        .role = REGULAR_BUFFER_INDEX, .provider = REGULAR_BUFFER_RAW_CAPTURE, .index_type = VK_INDEX_TYPE_UINT16,
        .slot = NVN_INDEX_TYPE_UNSIGNED_BYTE, .restart = (uint32_t)restart, .topology = vk_mem_gen()};
    read.mapping = mem_mapping_serial();
    read.protection = mem_protection_serial();
    read.authority = rc_registry_authority_epoch(registry);
    if (!read.topology || !vk_regular_raw_origin(address, bytes, span))
        return regular_index_decline(address, bytes, "source-provider", span);
    if (!read.mapping || !read.authority)
        return regular_index_decline(address, bytes, "original-mapping-or-cut-changed", span);
    if (!regular_permissions(address, bytes, read.position, 1))
        return regular_index_decline(address, bytes, "earlier-or-overlapping-authority", span);

    uint16_t inline_payload[REGULAR_INLINE_RAW / sizeof(uint16_t)];
    uint16_t *payload = inline_payload;
    uint64_t expanded = bytes * sizeof *payload;
    RcBudgetTicket payload_charge = {0};
    if (expanded > sizeof inline_payload) {
        RcAdmissionVector cost = {{0}};
        cost.amount[RC_BUDGET_RAM] = cost.amount[RC_BUDGET_COMMIT] = expanded;
        if (resource_core_budget_reserve(RC_BUDGET_BUFFER, 1, &cost, &payload_charge) != RC_ADMISSION_OK)
            return regular_index_decline(address, bytes, "payload-capacity", span);
        payload = malloc((size_t)expanded);
        if (!payload) {
            resource_core_budget_cancel(&payload_charge);
            return regular_index_decline(address, bytes, "payload-capacity", span);
        }
        if (resource_core_budget_materialize(&payload_charge, &cost) != RC_ADMISSION_OK)
            rt_fatal("vk: cannot settle original widened index payload");
    }

    // Preserve the existing semantics of the single widening read. The memory hold keeps the mapping
    // alive while we read it. The owned output records the values observed without an atomic CPU snapshot.
    int captured = 0;
    if (mem_read_hold(address, bytes)) {
        captured = mem_mapping_range_unchanged(address, bytes, read.mapping) && read.topology == vk_mem_gen() &&
            read.authority == rc_registry_authority_epoch(registry);
        if (captured) regular_index_widen(payload, (const uint8_t *)(uintptr_t)address, bytes, restart);
        mem_read_release();
    }
    if (captured) {
        read.descriptor.range = expanded;
        void *mapped = regular_scratch(ex, expanded, &read.descriptor.buffer, &read.descriptor.offset);
        memcpy(mapped, payload, (size_t)expanded);
        CbRes *owner = cb_res(ex);
        read.native_owner = regular_owner(owner);
        read.storage = owner->chunks[owner->nchunks - 1].use;
        read.storage_kind = REGULAR_STORAGE_SCRATCH;
        ex->dc->regular_reads[ex->dc->regular_count++] = read;
        *out = read;
    }
    if (payload != inline_payload) regular_payload_free(payload, &payload_charge);
    return captured || regular_index_decline(address, bytes, "original-mapping-or-cut-changed", span);
}
