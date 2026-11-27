static void physical_origin_initialize(PoolRec *r) {
    const uint64_t bytes = r->size & ~UINT64_C(3);
    if (!bytes || !vk_fix_zero()) return;
    VkCommandBuffer cb = vk_upload_begin();
    vkCmdFillBuffer(cb, r->buf, 0, bytes, 0);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
    r->physical_origin_upload = vk_upload_recording_sequence(cb);
    if (r->physical_origin_upload) r->physical_origin_bytes = bytes;
    vk_upload_end();
}
static int pool_device_span(PoolRec *r, uint64_t addr, uint64_t size, VkMemSpan *out, PoolRec **provider) {
    RcBackingRun run;
    uint32_t count;
    if (r->kind == POOL_PHYS && !size && addr == r->lo + r->size) {
        // The address index accepts the end of a physical range for zero-width queries.
        run = (RcBackingRun){addr, {r->backing.id, r->size, 0}, (uintptr_t)r};
    } else if (rc_backing_map_runs(pool_backings, r->map, addr, &run, 1, &count) != RC_BACKING_OK || !count) {
        return 0;
    }
    if (!run.provider || run.range.size < size) return 0;
    PoolRec *ph = (PoolRec *)run.provider;
    if (provider) *provider = ph;
    out->buffer = ph->buf;
    out->offset = out->alloc_offset = run.range.offset;
    out->avail = run.range.size;
    out->alloc = ph->alloc;
    out->cls = VK_MCLS_DEVICE;
    if (!ph->used) plat_xchg32(&ph->used, 1);
    return 1;
}
#define IMAGE_ALIAS_BASELINE_LIMIT 128

struct VkMemImageAliasBaseline {
    VkMemImageAliasBaseline *next;
    PoolRec *window, *provider;
    VkMemSpan native;
    RcBudgetTicket budget;
    RcRegistryPosition read;
    uint64_t address, bytes;
    uint32_t count;
    RcRegistryBufferSpan spans[];
};

// pool_lock held. Track exact raw ranges so unrelated bound images can still use the physical pool.
static int physical_origin_image_allowed(const PoolRec *pool, uint64_t lo, uint64_t hi) {
    for (const VkMemImageAliasBaseline *borrow = pool->physical_origin_borrows; borrow; borrow = borrow->next)
        for (uint32_t i = 0; i < borrow->count; ++i) {
            const RcRegistryBufferSpan *part = &borrow->spans[i];
            if (part->native.offset < hi && lo < part->native.offset + part->interval.range.size) return 0;
        }
    return 1;
}

// pool_lock held. The exact span stays poisoned after image discard; destroying an image does not restore raw bytes.
static void physical_origin_poison(PoolRec *pool, uint64_t lo, uint64_t hi) {
    if (!pool->physical_origin_upload || pool->physical_origin_unknown || lo >= hi) return;
    FlushRange *poison = pool->physical_origin_poison;
    const uint32_t count = pool->physical_origin_poison_count;
    uint32_t first = 0;
    while (first < count && poison[first].hi < lo) first++;
    uint32_t last = first;
    while (last < count && poison[last].lo <= hi) {
        if (poison[last].lo < lo) lo = poison[last].lo;
        if (poison[last].hi > hi) hi = poison[last].hi;
        last++;
    }
    if (first == last && count == PHYSICAL_ORIGIN_POISON_LIMIT) {
        pool->physical_origin_unknown = 1;
        return;
    }
    memmove(poison + first + 1, poison + last, (count - last) * sizeof *poison);
    poison[first] = (FlushRange){lo, hi};
    pool->physical_origin_poison_count = count - (last - first) + 1;
}

static int physical_origin_begin_image(PoolRec *provider, uint64_t offset, uint64_t bytes, PhysicalOriginBinding *binding) {
    plat_mutex_lock(&pool_lock);
    const int allowed = !provider->unpublished && bytes && offset <= provider->size &&
        bytes <= provider->size - offset && physical_origin_image_allowed(provider, offset, offset + bytes);
    if (allowed) {
        *binding = (PhysicalOriginBinding){provider->physical_origin_pending, offset, offset + bytes};
        provider->physical_origin_pending = binding;
    }
    plat_mutex_unlock(&pool_lock);
    return allowed;
}

static void physical_origin_end_image(PoolRec *provider, PhysicalOriginBinding *binding, int bound) {
    plat_mutex_lock(&pool_lock);
    PhysicalOriginBinding **link = &provider->physical_origin_pending;
    while (*link && *link != binding) link = &(*link)->next;
    if (!*link) rt_fatal("vk: lost a provisional physical image placement");
    *link = binding->next;
    if (bound) physical_origin_poison(provider, binding->lo, binding->hi);
    plat_mutex_unlock(&pool_lock);
}

// A provisional bind excludes its raw bytes even while its result is unknown.
static int physical_origin_pending_overlap(const PoolRec *provider, const RcRegistryBufferSpan *spans, uint32_t count) {
    for (const PhysicalOriginBinding *binding = provider->physical_origin_pending; binding; binding = binding->next)
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t start = spans[i].native.offset;
            if (binding->lo < start + spans[i].interval.range.size && start < binding->hi) return 1;
        }
    return 0;
}

static int image_alias_baseline_read_current(RcRegistryPosition read) {
    return rc_registry_position_valid(read) && !(read.ordinal & 1) &&
        !rc_registry_position_compare(read, vk_exec_resource_position()) &&
        rc_registry_position_open(rc_registry_runtime(), read);
}

static void image_alias_baseline_trace(RcRegistryPosition read, uint64_t address, uint64_t bytes,
    const RcInterval *mapping, const PoolRec *pool, const VkMemSpan *native, uint64_t submitted, uint64_t completed,
    uint32_t count, RcRegistryResult result, const char *reason) {
    if (!cfg_bool("NX2NAVI_IMAGE_BASELINE_TRACE")) return;
    static uint32_t entries;
    if (__atomic_fetch_add(&entries, 1, __ATOMIC_RELAXED) >= 128) return;
    rt_log("vk: image baseline read %llu/%llu guest %#llx+%#llx backing %llu mapping %llu "
           "publication %llu buffer %#llx+%#llx init %#llx seq %llu submitted %llu completed %llu "
           "poison %u unknown %d spans %u status %d %s",
        (unsigned long long)read.scene, (unsigned long long)read.ordinal, (unsigned long long)address,
        (unsigned long long)bytes, (unsigned long long)mapping->range.backing, (unsigned long long)mapping->mapping,
        (unsigned long long)(pool ? pool->publication : 0), (unsigned long long)(uintptr_t)native->buffer,
        (unsigned long long)native->offset, (unsigned long long)(pool ? pool->physical_origin_bytes : 0),
        (unsigned long long)(pool ? pool->physical_origin_upload : 0),
        (unsigned long long)submitted, (unsigned long long)completed,
        pool ? pool->physical_origin_poison_count : 0, pool ? pool->physical_origin_unknown : 0,
        count, (int)result, reason);
}

// pool_lock held. Native offsets are affine for this one captured physical run.
static RcRegistryResult image_alias_baseline_partition(const PoolRec *pool, const VkMemSpan *native,
    uint64_t address, uint64_t bytes, const RcInterval *mapping, uint32_t count,
    RcRegistryBufferSpan *out, uint32_t *written) {
    const uint64_t limit = address + bytes;
    uint64_t guest = address;
    uint32_t used = 0;
    for (uint32_t i = 0; i < count && guest < limit; ++i) {
        const RcInterval part = mapping[i];
        const uint64_t end = part.address + part.range.size < limit ? part.address + part.range.size : limit;
        if (end <= guest) continue;
        if (!rc_range_valid(part.range) || part.address > guest || part.range.backing != pool->backing.id || !part.mapping ||
            part.range.offset + (guest - part.address) != native->offset + (guest - address))
            return RC_REGISTRY_STALE;
        uint64_t lo = native->offset + (guest - address);
        uint64_t hi = native->offset + (end - address);
        if (hi > pool->physical_origin_bytes) hi = pool->physical_origin_bytes;
        for (uint32_t j = 0; lo < hi && j <= pool->physical_origin_poison_count; ++j) {
            const FlushRange gap = j < pool->physical_origin_poison_count ?
                pool->physical_origin_poison[j] : (FlushRange){hi, hi};
            if (gap.hi <= lo) continue;
            const uint64_t until = gap.lo < hi ? gap.lo : hi;
            if (lo < until) {
                if (used == IMAGE_ALIAS_BASELINE_LIMIT) return RC_REGISTRY_CAPACITY;
                out[used++] = (RcRegistryBufferSpan){
                    {address + (lo - native->offset), part.mapping, {part.range.backing, lo, until - lo}},
                    {pool->publication, 0, lo}};
            }
            lo = gap.hi;
        }
        guest = end;
    }
    if (guest != limit) return RC_REGISTRY_STALE;
    *written = used;
    return RC_REGISTRY_OK;
}
// Neither a new address winner nor a recreated physical buffer may stand in for this receipt.
static int image_alias_baseline_current_locked(const VkMemImageAliasBaseline *owner) {
    const pidx_ent *entry = pidx_find(&pool_index, owner->address, owner->bytes);
    VkMemSpan now = {0};
    PoolRec *provider = NULL;
    if (!entry || entry->buf != owner->window || owner->window->unpublished ||
        !pool_device_span(owner->window, owner->address, owner->bytes, &now, &provider) ||
        provider != owner->provider || provider->unpublished || provider->physical_origin_unknown ||
        now.buffer != owner->native.buffer || now.alloc != owner->native.alloc ||
        now.offset != owner->native.offset || owner->spans[0].native.allocation != provider->publication)
        return 0;
    if (physical_origin_pending_overlap(provider, owner->spans, owner->count)) return 0;
    for (uint32_t i = 0; i < owner->count; ++i) {
        const RcInterval *part = &owner->spans[i].interval;
        if (!rc_backing_map_intervals_current(pool_backings, owner->window->map, part, 1, part->address, part->range.size))
            return 0;
        const uint64_t begin = owner->spans[i].native.offset;
        const uint64_t end = begin + part->range.size;
        if (end > provider->physical_origin_bytes) return 0;
        for (uint32_t j = 0; j < provider->physical_origin_poison_count; ++j) {
            const FlushRange poison = provider->physical_origin_poison[j];
            if (poison.lo < end && begin < poison.hi) return 0;
        }
    }
    return 1;
}

static void image_alias_baseline_drop_pools(PoolRec *window, PoolRec *provider) {
    VkCtx *c = vk_ctx();
    if (window != provider) destroy_rec(c, window);
    destroy_rec(c, provider);
}

static void image_alias_baseline_destroy(VkMemImageAliasBaseline *owner) {
    RcBudgetTicket budget = owner->budget;
    image_alias_baseline_drop_pools(owner->window, owner->provider);
    if (resource_core_budget_retire(&budget) != RC_ADMISSION_OK)
        rt_fatal("vk: native image baseline lost its capacity charge");
    free(owner);
    if (resource_core_budget_destroyed(&budget) != RC_ADMISSION_OK)
        rt_fatal("vk: native image baseline lost its retired capacity charge");
}

RcRegistryResult vk_mem_image_alias_baseline_capture(uint64_t address, uint64_t bytes, const RcInterval *mapping,
    uint32_t count, RcRegistryPosition read, VkMemImageAliasBaseline **out) {
    if (!out || *out || !address || !bytes || bytes > UINT64_MAX - address || !mapping || !count ||
        !rc_registry_position_valid(read) || (read.ordinal & 1)) return RC_REGISTRY_INVALID;
    if (!image_alias_baseline_read_current(read) || vk_device_is_lost()) return RC_REGISTRY_STALE;

    // This is a read-only watermark query. It never submits or waits for an initialization.
    uint64_t submitted, completed;
    vk_upload_progress(&submitted, &completed);
    RcRegistryBufferSpan spans[IMAGE_ALIAS_BASELINE_LIMIT];
    uint32_t used = 0;
    RcRegistryResult result = RC_REGISTRY_OK;
    VkMemSpan native = {0};
    PoolRec *window = NULL, *provider = NULL;
    const char *reason = "no-physical-run";
    plat_mutex_lock_shared(&pool_lock);
    const pidx_ent *entry = pidx_find(&pool_index, address, bytes);
    window = entry ? entry->buf : NULL;
    if (!window || window->unpublished) {
        result = RC_REGISTRY_STALE;
        reason = "no-current-window";
    } else if (window->kind == POOL_PHYS || window->kind == POOL_VIRT) {
        if (!rc_backing_map_intervals_current(pool_backings, window->map, mapping, count, address, bytes)) {
            result = RC_REGISTRY_STALE;
            reason = "mapping-changed";
        } else if (pool_device_span(window, address, bytes, &native, &provider) && provider &&
                   provider->kind == POOL_PHYS && !provider->unpublished && native.buffer && native.alloc) {
            if (!provider->physical_origin_upload || !provider->physical_origin_bytes)
                reason = "no-recorded-fill";
            else if (provider->physical_origin_upload > submitted || provider->physical_origin_upload > completed)
                reason = "fill-incomplete";
            else if (provider->physical_origin_unknown)
                reason = "raw-layout-history-lost";
            else {
                result = image_alias_baseline_partition(provider, &native, address, bytes, mapping, count, spans, &used);
                if (result == RC_REGISTRY_OK && physical_origin_pending_overlap(provider, spans, used)) {
                    used = 0;
                    reason = "image-bind-pending";
                } else reason = result != RC_REGISTRY_OK ? "coverage-refused" : used ? "initialized" : "no-raw-slice";
            }
        }
    }
    image_alias_baseline_trace(read, address, bytes, mapping, provider, &native, submitted, completed, used, result, reason);
    if (result == RC_REGISTRY_OK && used) {
        pool_native_acquire(window);
        if (window != provider) pool_native_acquire(provider);
    }
    plat_mutex_unlock_shared(&pool_lock);
    if (result != RC_REGISTRY_OK || !used) return result;

    const size_t host_bytes = sizeof(VkMemImageAliasBaseline) + (size_t)used * sizeof *spans;
    const RcAdmissionVector cost = {.amount = {[RC_BUDGET_RAM] = host_bytes, [RC_BUDGET_COMMIT] = host_bytes}};
    RcBudgetTicket budget = {0};
    VkMemImageAliasBaseline *owner = NULL;
    if (resource_core_budget_reserve(RC_BUDGET_SNAPSHOT, 1, &cost, &budget) == RC_ADMISSION_OK)
        owner = malloc(host_bytes);
    if (!owner || !rc_admission_accounted(resource_core_budget_materialize(&budget, &cost))) {
        if (budget.token.ledger && resource_core_budget_cancel(&budget) != RC_ADMISSION_OK)
            rt_fatal("vk: native image baseline lost its pending capacity charge");
        free(owner);
        image_alias_baseline_drop_pools(window, provider);
        return RC_REGISTRY_CAPACITY;
    }
    *owner = (VkMemImageAliasBaseline){.window = window, .provider = provider, .native = native, .budget = budget,
        .read = read, .address = address, .bytes = bytes, .count = used};
    memcpy(owner->spans, spans, (size_t)used * sizeof *spans);
    const int read_current = image_alias_baseline_read_current(read);
    plat_mutex_lock(&pool_lock);
    int current = read_current && image_alias_baseline_current_locked(owner);
    if (current) {
        owner->next = provider->physical_origin_borrows;
        provider->physical_origin_borrows = owner;
    }
    plat_mutex_unlock(&pool_lock);
    if (!current) {
        image_alias_baseline_destroy(owner);
        return RC_REGISTRY_STALE;
    }
    *out = owner;
    return RC_REGISTRY_OK;
}

const RcRegistryBufferSpan *vk_mem_image_alias_baseline_spans(const VkMemImageAliasBaseline *owner, uint32_t *count) {
    if (!count) return NULL;
    *count = owner ? owner->count : 0;
    return owner ? owner->spans : NULL;
}

int vk_mem_image_alias_baseline_current(const VkMemImageAliasBaseline *owner) {
    if (!owner || !image_alias_baseline_read_current(owner->read) || vk_device_is_lost()) return 0;
    plat_mutex_lock_shared(&pool_lock);
    const int current = image_alias_baseline_current_locked(owner);
    plat_mutex_unlock_shared(&pool_lock);
    return current;
}

int vk_mem_image_alias_baseline_source(const VkMemImageAliasBaseline *owner, uint32_t baseline,
    RcRegistryBufferLocation native, uint64_t size, VkBuffer *buffer, VkDeviceSize *offset) {
    if (!buffer || !offset) return 0;
    *buffer = VK_NULL_HANDLE;
    *offset = 0;
    if (!owner || baseline >= owner->count || !size) return 0;
    const RcRegistryBufferSpan *span = &owner->spans[baseline];
    if (native.allocation != span->native.allocation || native.incarnation != span->native.incarnation ||
        native.offset < span->native.offset || size > span->interval.range.size ||
        native.offset - span->native.offset > span->interval.range.size - size ||
        !vk_mem_image_alias_baseline_current(owner)) return 0;
    *buffer = owner->native.buffer;
    *offset = native.offset;
    return 1;
}

void vk_mem_image_alias_baseline_release(VkMemImageAliasBaseline **owned) {
    if (!owned || !*owned) return;
    VkMemImageAliasBaseline *owner = *owned;
    *owned = NULL;
    plat_mutex_lock(&pool_lock);
    VkMemImageAliasBaseline **link = &owner->provider->physical_origin_borrows;
    while (*link && *link != owner) link = &(*link)->next;
    if (!*link) rt_fatal("vk: native image baseline lost its raw lease");
    *link = owner->next;
    plat_mutex_unlock(&pool_lock);
    image_alias_baseline_destroy(owner);
}

