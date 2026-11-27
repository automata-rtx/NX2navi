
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

static int physical_origin_begin_image(PoolRec *provider, uint64_t offset, uint64_t bytes) {
    plat_mutex_lock(&pool_lock);
    const int allowed = !provider->unpublished && bytes && offset <= provider->size &&
        bytes <= provider->size - offset && physical_origin_image_allowed(provider, offset, offset + bytes);
    if (allowed) physical_origin_poison(provider, offset, offset + bytes);
    plat_mutex_unlock(&pool_lock);
    return allowed;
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
        if (part.address > guest || part.range.backing != pool->backing.id || !part.mapping ||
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

