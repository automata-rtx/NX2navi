static int regular_device_select(uint64_t address, uint64_t bytes, const VkMemSpan *selected,
                                 RcRegistryPosition at, int inspect_origin, VkRegularDeviceRead *out) {
    *out = (VkRegularDeviceRead){0};
    if (!address || !bytes || address > UINT64_MAX - bytes || !selected || !selected->buffer ||
        bytes > selected->avail || !rc_registry_position_valid(at) || at.ordinal & 1 ||
        !vk_exec_recording_fence()) return 0;
    plat_mutex_lock_shared(&pool_lock);
    const pidx_ent *entry = pidx_find(&pool_index, address, bytes);
    PoolRec *window = entry ? entry->buf : NULL;
    PoolRec *owner = NULL;
    RcInterval interval = {0};
    VkRegularBufferStorage kind = REGULAR_STORAGE_NATIVE_POOL;
    if (window && window->kind == POOL_IMPORT) {
        // The imported host carrier remains mutable to the CPU. Only select the exact, already synchronized GPU
        // mirror here. CPU contents continue to use the existing immutable submit/raw capture path.
        if (window == selected->pool && !window->smap && !selected->alloc &&
            window->mstate == MS_ON && window->acc_sub == msub && window->mbuf == selected->buffer &&
            window->mirror_incarnation && address >= window->import_lo &&
            selected->offset == address - window->import_lo &&
            address < window->import_hi && bytes <= window->import_hi - address) {
            owner = window;
            kind = REGULAR_STORAGE_NATIVE_MIRROR;
        } else if (window == selected->pool && !window->smap && !selected->alloc && window->mem &&
                   window->buf == selected->buffer && address >= window->import_lo &&
                   selected->offset == address - window->import_lo && address < window->import_hi &&
                   bytes <= window->import_hi - address) {
            owner = window;
            kind = REGULAR_STORAGE_NATIVE_IMPORT;
        }
    } else if (window && selected->alloc) {
        PoolRec *physical = device_read_provider(window, address, bytes, selected, &interval);
        if (physical && physical->buf == selected->buffer && physical->alloc == selected->alloc &&
            selected->offset == interval.range.offset && interval.range.offset < physical->size &&
            bytes <= physical->size - interval.range.offset)
            owner = physical;
    }
    if (owner) {
        vk_regular_device_owner_retain(owner, kind);
        *out = (VkRegularDeviceRead){.owner = owner, .storage_kind = kind, .at = at, .interval = interval,
            .descriptor = {selected->buffer, selected->offset, bytes}, .address = address, .allocation = owner->native_publication,
            .incarnation = kind == REGULAR_STORAGE_NATIVE_MIRROR ? owner->mirror_incarnation : 0};
    }
    plat_mutex_unlock_shared(&pool_lock);
    if (inspect_origin && owner && kind == REGULAR_STORAGE_NATIVE_MIRROR)
        regular_device_mirror_source(owner, out);
    return owner != NULL;
}

int vk_regular_device_read(uint64_t address, uint64_t bytes, const VkMemSpan *selected,
                           RcRegistryPosition at, VkRegularDeviceRead *out) {
    return regular_device_select(address, bytes, selected, at, 1, out);
}

// These readers already selected the carrier and synchronize the original GPU access. Retain the
// exact allocation without deriving CPU-authoritative bytes or a separate logical producer receipt.
int vk_regular_device_bind_input(uint64_t address, uint64_t bytes, const VkMemSpan *selected,
                                 RcRegistryPosition at, VkRegularDeviceRead *out) {
    return regular_device_select(address, bytes, selected, at, 0, out);
}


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

static int regular_device_prepare_binding(uint64_t address, uint64_t bytes, const VkMemSpan *selected,
    RcRegistryPosition at, int trace_resolved, VkRegularDeviceRead *read) {
    static int mirror_trace;
    int mode = __atomic_load_n(&mirror_trace, __ATOMIC_RELAXED);
    if (!mode) {
        mode = 1 + (rt_knob("MIRROR_ORIGIN_TRACE", "0") == 1);
        __atomic_store_n(&mirror_trace, mode, __ATOMIC_RELAXED);
    }
    if (trace_resolved || mode == 2 || vk_regular_buffer_trace() || regular_device_world_trace())
        return regular_device_prepare_input(address, bytes, selected, at, read);
    return vk_regular_device_bind_input(address, bytes, selected, at, read);
}


static int mesh_argument_can_prefetch(const VkRegularDeviceRead *input) {
    return input->ordered_result && input->interval.mapping && input->storage_kind != REGULAR_STORAGE_NATIVE_IMPORT;
}


