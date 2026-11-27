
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
                reason = result != RC_REGISTRY_OK ? "coverage-refused" : used ? "initialized" : "no-raw-slice";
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

