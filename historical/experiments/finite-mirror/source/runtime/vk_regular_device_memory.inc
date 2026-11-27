// The same PoolRec owns the allocation for established compatibility bindings. These references
// outlive logical mapping changes and keep the exact mirror in that record until its last use.
void vk_regular_device_owner_retain(void *owner, VkRegularBufferStorage kind) {
    PoolRec *pool = owner;
    const uint32_t refs = __atomic_fetch_add(&pool->native_refs, 1, __ATOMIC_RELAXED);
    if (!refs || refs == UINT32_MAX) rt_fatal("vk: invalid native buffer owner reference");
    if (kind == REGULAR_STORAGE_NATIVE_MIRROR &&
        __atomic_add_fetch(&pool->mirror_use_refs, 1, __ATOMIC_RELAXED) == 0)
        rt_fatal("vk: invalid native mirror use reference");
}

void vk_regular_device_owner_release(void *owner, VkRegularBufferStorage kind) {
    PoolRec *pool = owner;
    if (kind == REGULAR_STORAGE_NATIVE_MIRROR &&
        !__atomic_fetch_sub(&pool->mirror_use_refs, 1, __ATOMIC_ACQ_REL))
        rt_fatal("vk: releasing an unheld native mirror");
    destroy_rec(vk_ctx(), pool);
}

static PoolRec *device_read_provider(const PoolRec *window, uint64_t address, uint64_t bytes,
                                    const VkMemSpan *selected, RcInterval *interval) {
    if (window->kind == POOL_PHYS && window->placement_backing.id) {
        *interval = (RcInterval){address, window->placement_backing.id,
            {window->placement_backing.id, address - window->lo, bytes}};
        return (PoolRec *)window;
    }
    if (window->kind != POOL_VIRT || !window->placement_window.id) return NULL;
    uint32_t count = 0;
    if (rc_backing_map_intervals(placement_topology, window->placement_window, address, bytes, interval, 1,
            &count) != RC_BACKING_OK || count != 1 || !interval->mapping || interval->range.size != bytes)
        return NULL;
    const uint64_t page = (address - window->lo) / NVN_VPOOL_PAGE;
    if (page >= window->npages) return NULL;
    PoolRec *physical = window->pt[page].phys;
    if (!physical || physical->placement_backing.id != interval->range.backing ||
        selected->offset != interval->range.offset) return NULL;
    return physical;
}

static int regular_device_mirror_interval(PoolRec *pool, VkRegularDeviceRead *read) {
    const uint64_t address = read->address, bytes = read->descriptor.range;
    read->mirror_origin = REGULAR_MIRROR_UNMAPPED;
    if (!mem_backing_current_range(pool->host_backing, address, bytes)) return 0;
    read->mirror_origin = REGULAR_MIRROR_NONAFFINE;
    uint32_t count;
    const RcInterval *parts = mem_backing_intervals(pool->host_backing, &count);
    for (uint32_t i = 0; i < count; ++i) {
        const RcInterval part = parts[i];
        if (address < part.address || address - part.address > part.range.size) continue;
        const uint64_t offset = address - part.address;
        if (bytes > part.range.size - offset) continue;
        read->interval = (RcInterval){address, part.mapping, {part.range.backing, part.range.offset + offset, bytes}};
        return 1;
    }
    return 0;
}

static void regular_device_mirror_source(PoolRec *pool, VkRegularDeviceRead *read) {
    if (!regular_device_mirror_interval(pool, read)) return;
    read->mirror_origin = mirror_origin_status(pool, read);
    read->initialized = read->mirror_origin == REGULAR_MIRROR_READY;
}

VkMirrorWordTrace vk_mem_mirror_word_trace(const VkRegularDeviceRead *read, VkDescriptorBufferInfo selected,
                                          uint64_t byte_offset) {
    const VkMirrorWordTrace unknown = {.status = VK_MIRROR_WORD_UNKNOWN};
    if (!read || !read->owner || read->storage_kind != REGULAR_STORAGE_NATIVE_MIRROR ||
        !selected.buffer || selected.buffer != read->descriptor.buffer || selected.offset != read->descriptor.offset ||
        selected.range != read->descriptor.range || selected.range == VK_WHOLE_SIZE || (byte_offset & 3) ||
        byte_offset > selected.range || selected.range - byte_offset < 4 || selected.offset > UINT64_MAX - byte_offset - 4 ||
        read->address > UINT64_MAX - byte_offset - 4 || !rc_registry_position_valid(read->at) || (read->at.ordinal & 1) ||
        rc_registry_position_compare(read->at, vk_exec_resource_position())) return unknown;

    PoolRec *pool = read->owner;
    VkRegularDeviceRead word = *read;
    word.address += byte_offset;
    word.descriptor.offset += byte_offset;
    word.descriptor.range = 4;
    plat_mutex_lock_shared(&pool_lock);
    const pidx_ent *entry = pidx_find(&pool_index, word.address, 4);
    const int exact = entry && entry->buf == pool && pool->kind == POOL_IMPORT && pool->mstate == MS_ON &&
        pool->mbuf == selected.buffer && pool->native_publication == read->allocation &&
        pool->mirror_incarnation == read->incarnation && pool->acc_sub == msub &&
        word.address >= pool->import_lo && word.address <= pool->import_hi && pool->import_hi - word.address >= 4 &&
        word.descriptor.offset == word.address - pool->import_lo && regular_device_mirror_interval(pool, &word);
    const VkMirrorWordTrace result = exact ? mirror_origin_trace_word(pool, &word) : unknown;
    plat_mutex_unlock_shared(&pool_lock);
    return result;
}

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

int vk_regular_inline_uniform_read(const VkRegularInlineUpdate *write, uint64_t address, uint64_t bytes,
                                   uint64_t alignment, RcRegistryPosition at, VkRegularDeviceRead *out) {
    const VkRegularDeviceRead *prior = &write->carrier;
    *out = (VkRegularDeviceRead){0};
    if (!address || !bytes || !alignment || address > UINT64_MAX - bytes || !write->mapping_cutoff ||
        !rc_registry_position_valid(at) || (at.ordinal & 1) || write->output.scene != at.scene ||
        rc_registry_position_compare(write->output, at) >= 0 || !prior->owner ||
        prior->storage_kind != REGULAR_STORAGE_NATIVE_MIRROR || !prior->descriptor.range ||
        prior->address < address || prior->address - address >= bytes ||
        prior->descriptor.range > bytes - (prior->address - address) ||
        !mem_mapping_range_unchanged(address, bytes, write->mapping_cutoff))
        return 0;
    plat_mutex_lock_shared(&pool_lock);
    const pidx_ent *entry = pidx_find(&pool_index, address, bytes);
    PoolRec *pool = entry ? entry->buf : NULL;
    if (pool && pool == prior->owner && pool->kind == POOL_IMPORT && !pool->smap && pool->mstate == MS_ON &&
        pool->acc_sub == msub && pool->native_publication == prior->allocation &&
        pool->mirror_incarnation == prior->incarnation && pool->mbuf == prior->descriptor.buffer &&
        address >= pool->import_lo && address < pool->import_hi && bytes <= pool->import_hi - address &&
        (address - pool->import_lo) % alignment == 0 &&
        prior->descriptor.offset == prior->address - pool->import_lo) {
        vk_regular_device_owner_retain(pool, REGULAR_STORAGE_NATIVE_MIRROR);
        *out = (VkRegularDeviceRead){.owner = pool, .storage_kind = REGULAR_STORAGE_NATIVE_MIRROR,
            .descriptor = {pool->mbuf, address - pool->import_lo, bytes}, .at = at, .address = address,
            .allocation = pool->native_publication, .incarnation = pool->mirror_incarnation};
    }
    plat_mutex_unlock_shared(&pool_lock);
    if (out->owner && !mem_mapping_range_unchanged(address, bytes, write->mapping_cutoff)) {
        vk_regular_device_owner_release(out->owner, out->storage_kind);
        *out = (VkRegularDeviceRead){0};
    }
    if (out->owner) regular_device_mirror_source(out->owner, out);
    return out->owner != NULL;
}
