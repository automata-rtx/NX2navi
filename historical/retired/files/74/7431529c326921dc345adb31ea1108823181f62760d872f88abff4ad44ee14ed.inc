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

static int focused_raw_denial(const char *reason, const VkRegularBufferRead *read) {
    if (getenv("NX2NAVI_PROBE_FOCUSED_REGULAR"))
        printf("focused-regular: raw-denial reason=%s role=%u scene=%llu ordinal=%llu address=%#llx bytes=%llu mapping=%llu prot=%llu auth=%llu topology=%llu\n",
               reason, (unsigned)read->role, (unsigned long long)read->position.scene, (unsigned long long)read->position.ordinal,
               (unsigned long long)read->address, (unsigned long long)read->bytes, (unsigned long long)read->mapping,
               (unsigned long long)read->protection, (unsigned long long)read->authority, (unsigned long long)read->topology);
    return 0;
}
static int regular_raw_capture(VkRegularBufferRead *read, const VkMemSpan *span, void *bytes) {
    RcRegistry *registry = rc_registry_runtime();
    const RtGuestLayout *layout = mem_layout();
    const RtRange ranges[] = {layout->heap, layout->alias};
    int confined = 0;
    for (unsigned i = 0; i < sizeof ranges / sizeof ranges[0]; i++) {
        if (read->address >= ranges[i].base && read->address - ranges[i].base < ranges[i].size &&
            read->bytes <= ranges[i].size - (read->address - ranges[i].base)) confined = 1;
    }
    if (!confined) return focused_raw_denial("guest-layout", read);
    if (!read->topology || read->topology != vk_mem_gen()) return focused_raw_denial("topology", read);
    if (!vk_regular_raw_origin(read->address, read->bytes, span)) return focused_raw_denial("raw-origin", read);
    if (!regular_permissions(read->address, read->bytes, read->position, 1)) return focused_raw_denial("read-permissions", read);
    for (uint64_t page = read->address & ~((UINT64_C(1) << 21) - 1);
         page < read->address + read->bytes; page += UINT64_C(1) << 21)
        if (!mem_freeze(page)) return focused_raw_denial("freeze-request", read);
        else if (!mem_frozen_stable(page)) return focused_raw_denial("freeze-unstable", read);

    read->mapping = mem_mapping_serial();
    read->protection = mem_protection_serial();
    read->authority = rc_registry_authority_epoch(registry);
    if (!read->mapping || !read->protection || !read->authority)
        return focused_raw_denial("empty-original-epoch", read);
    if (!mem_read_hold(read->address, read->bytes)) return focused_raw_denial("lease-unavailable", read);
    int valid = regular_frozen(read->address, read->bytes) &&
        mem_mapping_range_unchanged(read->address, read->bytes, read->mapping) &&
        mem_protection_range_unchanged(read->address, read->bytes, read->protection);
    if (valid) {
        memcpy(bytes, (const void *)(uintptr_t)read->address, (size_t)read->bytes);
        valid = regular_frozen(read->address, read->bytes);
    }
    mem_read_release();
    if (!valid) return focused_raw_denial("copy-cut", read);
    if (!mem_mapping_range_unchanged(read->address, read->bytes, read->mapping)) return focused_raw_denial("mapping-changed", read);
    if (!mem_protection_range_unchanged(read->address, read->bytes, read->protection)) return focused_raw_denial("protection-changed", read);
    if (read->authority != rc_registry_authority_epoch(registry)) return focused_raw_denial("authority-changed", read);
    if (read->topology != vk_mem_gen()) return focused_raw_denial("topology-changed", read);
    if (!vk_regular_raw_origin(read->address, read->bytes, span)) return focused_raw_denial("origin-changed", read);
    if (!regular_permissions(read->address, read->bytes, read->position, 1)) return focused_raw_denial("read-permissions-changed", read);
    return 1;
}

static int regular_raw_input(VkExec *ex, VkRegularBufferRole role, uint32_t slot, uint64_t address,
                             uint64_t bytes, uint64_t native_align, VkIndexType type, int widen, int restart,
                             const VkMemSpan *selected, VkRegularBufferRead *out) {
    if (!regular_scope_ready(ex) || !address || !bytes || bytes > REGULAR_RAW_LIMIT ||
        bytes > UINT64_MAX - address || !native_align || 256 % native_align) return 0;
    VkRegularBufferRead *old = regular_lookup(ex, role, slot, address, bytes);
    if (old) { *out = *old; return 1; }
    DrawCtx *cx = ex->dc;
    if (!regular_room(cx)) return 0;
    uint64_t topology = vk_mem_gen();
    VkMemSpan span;
    if (selected) span = *selected;
    else if (!vk_mem_lookup(address, bytes, &span)) return 0;
    if (role == REGULAR_BUFFER_INDEX && span.offset % native_align) return 0;
    VkRegularBufferRead read = {.position = vk_exec_resource_position(), .address = address, .bytes = bytes,
        .role = role, .provider = REGULAR_BUFFER_RAW_CAPTURE, .topology = topology,
        .index_type = type, .slot = slot, .restart = (uint32_t)restart};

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
    int captured = regular_raw_capture(&read, &span, payload);
    extern void focused_regular_after_capture(const VkRegularBufferRead *, const uint8_t *, int);
    focused_regular_after_capture(&read, payload, captured);
    if (captured) {
        read.descriptor.range = widen ? 2 * bytes : bytes;
        void *mapped = regular_scratch(ex, read.descriptor.range, &read.descriptor.buffer, &read.descriptor.offset);
        if (widen) regular_index_widen(mapped, payload, bytes, restart);
        else memcpy(mapped, payload, (size_t)bytes);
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

static int regular_descriptor_raw(VkExec *ex, VkRegularBufferRole role, uint32_t member, uint64_t address,
                                  uint64_t size, uint64_t align, const VkMemSpan *span, VkDescriptorBufferInfo *out) {
    VkRegularBufferRead read;
    if (!regular_raw_input(ex, role, member, address, size, align, VK_INDEX_TYPE_MAX_ENUM, 0, 0, span, &read)) return 0;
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

