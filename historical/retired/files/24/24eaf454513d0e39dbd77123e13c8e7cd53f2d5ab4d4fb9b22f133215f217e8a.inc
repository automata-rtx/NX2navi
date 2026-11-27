enum { REGULAR_RAW_LIMIT = 64 << 10, REGULAR_INLINE_RAW = 128 };
static uint64_t regular_owner_next;
static uint64_t regular_issue_windows[3][4], regular_pair_windows[4];

static void regular_begin(VkExec *ex) {
    DrawCtx *cx = ex->dc;
    RcRegistryPosition position = vk_exec_resource_position();
    if (cx->regular_scope == ex && !rc_registry_position_compare(cx->regular_position, position)) return;
    cx->regular_scope = ex;
    cx->regular_position = position;
    cx->regular_count = 0;
}

static uint64_t regular_owner(CbRes *owner) {
    uint64_t id = __atomic_load_n(&owner->regular_owner, __ATOMIC_ACQUIRE);
    if (id) return id;
    uint64_t fresh = __atomic_add_fetch(&regular_owner_next, 1, __ATOMIC_RELAXED);
    if (!fresh) rt_fatal("vk: regular buffer owner identity exhausted");
    return __atomic_compare_exchange_n(&owner->regular_owner, &id, fresh, 0,
                                       __ATOMIC_RELEASE, __ATOMIC_ACQUIRE) ? fresh : id;
}
static int regular_scope_ready(const VkExec *ex) {
    const DrawCtx *cx = ex->dc;
    RcRegistryPosition at = vk_exec_resource_position();
    return cx->regular_graphics && cx->regular_scope == ex && rc_registry_position_valid(at) &&
        !rc_registry_position_compare(cx->regular_position, at) &&
        !cx->mo_ovr_on && !cx->sf_mvprev && !cx->mfb_stage && !ex->tonemap_extent.width;
}

static VkRegularBufferRead *regular_lookup(VkExec *ex, VkRegularBufferRole role, uint32_t slot,
                                           uint64_t address, uint64_t size) {
    DrawCtx *cx = ex->dc;
    regular_begin(ex);
    for (unsigned i = 0; i < cx->regular_count; i++) {
        VkRegularBufferRead *read = &cx->regular_reads[i];
        if (read->role == role && read->slot == slot && read->address == address && read->bytes == size) return read;
    }
    return NULL;
}

static int regular_room(const DrawCtx *cx) {
    return cx->regular_count < sizeof cx->regular_reads / sizeof cx->regular_reads[0];
}

static int regular_permissions(uint64_t address, uint64_t bytes, RcRegistryPosition at,
                               int check_operation) {
    return (!check_operation || vk_exec_effects_read_allowed(address, bytes)) &&
        rc_registry_read_range_at(rc_registry_runtime(), (RcSourceRange){1, address, bytes}, at) == RC_REGISTRY_OK;
}

static void regular_submit_snapshot(VkExec *ex, int stage, int slot, const VkUsnapLease *lease,
                                    VkDescriptorBufferInfo descriptor) {
    if (!regular_scope_ready(ex)) return;
    uint32_t member = (uint32_t)(stage * 32 + slot);
    if (regular_lookup(ex, REGULAR_BUFFER_UBO, member, lease->addr, lease->size) ||
        !regular_room(ex->dc)) return;
    RcRegistryPosition at = vk_exec_resource_position();
    if (!regular_permissions(lease->addr, lease->size, at, 1)) return;
    CbRes *owner = cb_res(ex);
    if (owner->regular_arena && owner->regular_capture != lease->capture) return;
    if (!owner->regular_arena) {
        owner->regular_arena = vk_regular_snapshot_hold(lease, descriptor);
        if (!owner->regular_arena) return;
        owner->regular_capture = lease->capture;
    } else if (!vk_usnap_lease_valid(lease)) return;
    DrawCtx *cx = ex->dc;
    cx->regular_reads[cx->regular_count++] = (VkRegularBufferRead){
        .position = at, .address = lease->addr, .bytes = lease->size, .snapshot = lease->capture,
        .native_owner = regular_owner(owner), .descriptor = descriptor, .role = REGULAR_BUFFER_UBO,
        .provider = REGULAR_BUFFER_SUBMIT_SNAPSHOT, .slot = member,
        .storage = owner->regular_arena, .storage_kind = REGULAR_STORAGE_ARENA};
}

static void regular_retain_packed(VkExec *ex, VkRegularBufferRole role, uint32_t slot, uint64_t address,
                                  uint64_t bytes, VkDescriptorBufferInfo descriptor, VkIndexType index_type,
                                  int restart, CbRes *owner, ScratchUse *storage) {
    if (!regular_scope_ready(ex) || !owner || !storage || owner->fence != ex->fence || !descriptor.buffer ||
        regular_lookup(ex, role, slot, address, bytes) || !regular_room(ex->dc)) return;
    DrawCtx *cx = ex->dc;
    cx->regular_reads[cx->regular_count++] = (VkRegularBufferRead){
        .position = vk_exec_resource_position(), .address = address, .bytes = bytes,
        .descriptor = descriptor, .native_owner = regular_owner(owner), .role = role,
        .provider = REGULAR_BUFFER_PACKED_CAPTURE, .index_type = index_type, .slot = slot, .restart = (uint32_t)restart,
        .storage = storage, .storage_kind = REGULAR_STORAGE_SCRATCH};
}

static int regular_frozen(uint64_t address, uint64_t size) {
    for (uint64_t page = address & ~((UINT64_C(1) << 21) - 1);
         page < address + size; page += UINT64_C(1) << 21)
        if (!mem_frozen_stable(page)) return 0;
    return 1;
}

static int regular_raw_extent(uint64_t address, uint64_t bytes) {
    const RtGuestLayout *layout = mem_layout();
    const RtRange ranges[] = {layout->heap, layout->alias};
    for (unsigned i = 0; i < sizeof ranges / sizeof ranges[0]; i++)
        if (address >= ranges[i].base && address - ranges[i].base < ranges[i].size &&
            bytes <= ranges[i].size - (address - ranges[i].base)) return 1;
    return 0;
}

static int regular_raw_capture(VkRegularBufferRead *read, const VkMemSpan *span, void *bytes) {
    RcRegistry *registry = rc_registry_runtime();
    if (!regular_raw_extent(read->address, read->bytes) || !read->topology || read->topology != vk_mem_gen() ||
        !vk_regular_raw_origin(read->address, read->bytes, span) ||
        !regular_permissions(read->address, read->bytes, read->position, 1)) return 0;
    for (uint64_t page = read->address & ~((UINT64_C(1) << 21) - 1);
         page < read->address + read->bytes; page += UINT64_C(1) << 21)
        if (!mem_freeze(page) || !mem_frozen_stable(page)) return 0;

    read->mapping = mem_mapping_serial();
    read->protection = mem_protection_serial();
    read->authority = rc_registry_authority_epoch(registry);
    if (!read->mapping || !read->protection || !read->authority ||
        !mem_read_hold(read->address, read->bytes)) return 0;
    int valid = regular_frozen(read->address, read->bytes) &&
        mem_mapping_range_unchanged(read->address, read->bytes, read->mapping) &&
        mem_protection_range_unchanged(read->address, read->bytes, read->protection);
    if (valid) {
        memcpy(bytes, (const void *)(uintptr_t)read->address, (size_t)read->bytes);
        valid = regular_frozen(read->address, read->bytes);
    }
    mem_read_release();
    return valid && mem_mapping_range_unchanged(read->address, read->bytes, read->mapping) &&
        mem_protection_range_unchanged(read->address, read->bytes, read->protection) &&
        read->authority == rc_registry_authority_epoch(registry) && read->topology == vk_mem_gen() &&
        vk_regular_raw_origin(read->address, read->bytes, span) &&
        regular_permissions(read->address, read->bytes, read->position, 1);
}

static int regular_raw_input(VkExec *ex, VkRegularBufferRole role, uint32_t slot, uint64_t address,
                             uint64_t bytes, uint64_t native_align, const VkMemSpan *span, VkRegularBufferRead *out) {
    if (!regular_scope_ready(ex) || !address || !bytes || bytes > REGULAR_RAW_LIMIT ||
        bytes > UINT64_MAX - address || !native_align || 256 % native_align) return 0;
    VkRegularBufferRead *old = regular_lookup(ex, role, slot, address, bytes);
    if (old) { *out = *old; return 1; }
    DrawCtx *cx = ex->dc;
    if (!regular_room(cx)) return 0;
    uint64_t topology = vk_mem_gen();
    VkRegularBufferRead read = {.position = vk_exec_resource_position(), .address = address, .bytes = bytes,
        .role = role, .provider = REGULAR_BUFFER_RAW_CAPTURE, .topology = topology,
        .index_type = VK_INDEX_TYPE_MAX_ENUM, .slot = slot};

    // Keep these bytes across an allocation retry. The mapped source is no longer a dependency after this copy.
    uint8_t inline_payload[REGULAR_INLINE_RAW];
    void *payload = inline_payload;
    RcBudgetTicket payload_charge = {0};
    if (bytes > sizeof inline_payload) {
        RcAdmissionVector cost = {{0}};
        cost.amount[RC_BUDGET_RAM] = cost.amount[RC_BUDGET_COMMIT] = bytes;
        if (resource_core_budget_reserve(RC_BUDGET_BUFFER, 1, &cost, &payload_charge) != RC_ADMISSION_OK) return 0;
        payload = malloc((size_t)bytes);
        if (!payload) {
            resource_core_budget_cancel(&payload_charge);
            return 0;
        }
        if (resource_core_budget_materialize(&payload_charge, &cost) != RC_ADMISSION_OK)
            rt_fatal("vk: cannot settle original buffer capture payload");
    }
    int captured = regular_raw_capture(&read, span, payload);
    if (captured) {
        read.descriptor.range = bytes;
        void *mapped = regular_scratch(ex, read.descriptor.range, &read.descriptor.buffer, &read.descriptor.offset);
        memcpy(mapped, payload, (size_t)bytes);
        CbRes *owner = cb_res(ex);
        read.native_owner = regular_owner(owner);
        read.storage = owner->chunks[owner->nchunks - 1].use;
        read.storage_kind = REGULAR_STORAGE_SCRATCH;
        cx->regular_reads[cx->regular_count++] = read;
        *out = read;
    }
    if (payload != inline_payload) regular_payload_free(payload, &payload_charge);
    return captured;
}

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
    extern void focused_regular_after_capture(const VkRegularBufferRead *, const uint16_t *, int);
    focused_regular_after_capture(&read, payload, captured);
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

static int regular_descriptor_raw(VkExec *ex, VkRegularBufferRole role, uint32_t member, uint64_t address,
                                  uint64_t size, uint64_t align, const VkMemSpan *span, VkDescriptorBufferInfo *out) {
    VkRegularBufferRead read;
    if (!regular_raw_input(ex, role, member, address, size, align, span, &read)) return 0;
    *out = read.descriptor;
    ex->dc->RS.volatile_ = 1;
    ex->dc->pb_spoiled = 1;
    count_use(ex->dc, VK_MCLS_SCRATCH, role == REGULAR_BUFFER_UBO ? VK_MUSE_UBO : VK_MUSE_SSBO, size);
    return 1;
}

int vk_regular_buffer_trace(void) {
    static int mode;
    int known = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (!known) {
        known = 1 + (rt_knob("REGULAR_BUFFER_TRACE", "0") == 1);
        __atomic_store_n(&mode, known, __ATOMIC_RELAXED);
    }
    return known == 2;
}

static uint64_t regular_batch_part(const VkExec *ex, const VkRegularBufferRead *read) {
    DrawCtx *cx = ex->dc;
    if (cx->regular_batch_cb != ex->cb || cx->regular_batch_scene != ex->fence) {
        cx->regular_batch_cb = ex->cb;
        cx->regular_batch_scene = ex->fence;
        cx->regular_batch_count = 0;
    }
    for (unsigned i = 0; i < cx->regular_batch_count; i++)
        if (cx->regular_batch[i].storage == read->storage) return cx->regular_batch[i].part;
    uint64_t part = vk_regular_buffer_execute_use(read->storage, read->storage_kind, read->descriptor.buffer);
    if (cx->regular_batch_count < sizeof cx->regular_batch / sizeof cx->regular_batch[0]) {
        unsigned i = cx->regular_batch_count++;
        cx->regular_batch[i].storage = read->storage;
        cx->regular_batch[i].part = part;
    }
    return part;
}

static void regular_buffer_issued(const VkExec *ex) {
    DrawCtx *cx = ex->dc;
    if (!cx->regular_count || cx->regular_scope != ex ||
            rc_registry_position_compare(cx->regular_position, vk_exec_resource_position())) return;
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    int trace = vk_regular_buffer_trace();
    static uint32_t traced;
    unsigned roles = 0;
    for (unsigned i = 0; i < cx->regular_count; i++) roles |= 1u << cx->regular_reads[i].role;
    unsigned index = (unsigned)(frame & 3);
    uint64_t window = frame / 120 + 1;
    int paired = (roles & (1u << REGULAR_BUFFER_UBO)) && (roles & (1u << REGULAR_BUFFER_INDEX)) &&
        (__atomic_exchange_n(&regular_pair_windows[index], window, __ATOMIC_RELAXED) != window);
    unsigned emitted = 0;
    for (unsigned i = 0; i < cx->regular_count; i++) {
        const VkRegularBufferRead *read = &cx->regular_reads[i];
        uint64_t part = regular_batch_part(ex, read);
        if (trace) {
            if (__atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED) >= 512) continue;
        } else if (paired) {
            if (emitted & (1u << read->role)) continue;
            emitted |= 1u << read->role;
        } else if (__atomic_exchange_n(&regular_issue_windows[read->role][index], window, __ATOMIC_RELAXED) == window)
            continue;
        const char *role = read->role == REGULAR_BUFFER_UBO ? "ubo" : read->role == REGULAR_BUFFER_SSBO ? "ssbo" : "index";
        rt_log("resource-core regular-buffer issued role=%s provider=%s scene=%llu ordinal=%llu frame=%llu slot=%u "
               "address=%#llx bytes=%llu mapping=%llu authority=%llu topology=%llu snapshot=%llu owner=%llu part=%llu buffer=%p "
               "offset=%llu range=%llu index_type=%u restart=%u",
            role, read->provider == REGULAR_BUFFER_SUBMIT_SNAPSHOT ? "submit-snapshot" :
                  read->provider == REGULAR_BUFFER_PACKED_CAPTURE ? "prepared-immutable" : "raw-capture",
            (unsigned long long)read->position.scene, (unsigned long long)read->position.ordinal,
            (unsigned long long)frame, read->slot, (unsigned long long)read->address, (unsigned long long)read->bytes,
            (unsigned long long)read->mapping, (unsigned long long)read->authority, (unsigned long long)read->topology,
            (unsigned long long)read->snapshot,
            (unsigned long long)read->native_owner, (unsigned long long)part, (void *)read->descriptor.buffer,
            (unsigned long long)read->descriptor.offset,
            (unsigned long long)read->descriptor.range, (unsigned)read->index_type, read->restart);
    }
    cx->regular_count = 0;
}

