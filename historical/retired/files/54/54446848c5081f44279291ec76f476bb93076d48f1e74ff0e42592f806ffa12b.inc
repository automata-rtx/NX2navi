// Immutable descriptor banks keep the translator's table layout. Refresh a free bank by copying
// changed host-table pages; retained recordings keep both the earlier buffer and every reachable BDA owner.
enum { GPA_BINDING_BANKS = 4 };

struct VkGpaBinding {
    VkBuffer buffer;
    VmaAllocation allocation;
    uint32_t *mapped;
    uint64_t topology;
    uint32_t users, provider_count;
    VkGpaSourceOwner *providers;
};

static VkGpaBinding gpa_binding_banks[GPA_BINDING_BANKS];

static int gpa_provider_compare(const void *left, const void *right) {
    const VkGpaSourceOwner *a = left, *b = right;
    if (a->owner != b->owner) return (uintptr_t)a->owner < (uintptr_t)b->owner ? -1 : 1;
    return (a->kind > b->kind) - (a->kind < b->kind);
}

static int gpa_collect_providers(VkGpaBinding *bank) {
    uint32_t count = 0;
    uint64_t covered_pages = 0;
    for (uint32_t rec = G.authority_head; rec; rec = G.authority[rec].next) {
        if (!G.pages_by_record[rec]) continue;
        if (!G.authority[rec].source.owner) return 0;
        covered_pages += G.pages_by_record[rec];
        count++;
    }
    if (covered_pages != G.mapped_pages) return 0;
    VkGpaSourceOwner *providers = count ? malloc((size_t)count * sizeof *providers) : NULL;
    if (count && !providers) return 0;
    uint32_t used = 0;
    for (uint32_t rec = G.authority_head; rec; rec = G.authority[rec].next)
        if (G.pages_by_record[rec]) providers[used++] = G.authority[rec].source;
    if (count) qsort(providers, count, sizeof *providers, gpa_provider_compare);
    used = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (used && !gpa_provider_compare(&providers[used - 1], &providers[i])) continue;
        providers[used++] = providers[i];
    }
    bank->providers = providers;
    bank->provider_count = used;
    return 1;
}

static int gpa_prepare_bank(VkGpaBinding *bank) {
    VkCtx *c = vk_ctx();
    if (!bank->buffer) {
        const VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = (VkDeviceSize)WORDS * sizeof *G.cpu, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        const VmaAllocationCreateInfo alloc = {
            .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
            .preferredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
        VmaAllocationInfo info;
        if (resource_core_vma_create_buffer(&(RcVmaRequest){.producer = RC_BUDGET_BUFFER}, c->vma,
                &buffer, &alloc, &bank->buffer, &bank->allocation, &info, NULL) != VK_SUCCESS)
            return 0;
        if (!info.pMappedData) {
            resource_core_vma_destroy_buffer(c->vma, bank->buffer, bank->allocation);
            *bank = (VkGpaBinding){0};
            return 0;
        }
        bank->mapped = info.pMappedData;
        vk_concrete_budget_native(BUDGET_GPA_TABLE, bank->allocation);
    }
    if (bank->topology == G.topology) return 1;
    uint32_t first = WORDS, last = 0;
    for (uint32_t i = 0; i < GPA_TABLE_PAGES; ++i) {
        if (bank->topology && G.page_changed[i] <= bank->topology) continue;
        const uint32_t start = i * GPA_TABLE_PAGE_WORDS;
        const uint32_t n = WORDS - start < GPA_TABLE_PAGE_WORDS ? WORDS - start : GPA_TABLE_PAGE_WORDS;
        memcpy(bank->mapped + start, G.cpu + start, n * sizeof *G.cpu);
        if (start < first) first = start;
        last = start + n;
    }
    if (last > first && vmaFlushAllocation(c->vma, bank->allocation, (VkDeviceSize)first * sizeof *G.cpu,
            (VkDeviceSize)(last - first) * sizeof *G.cpu) != VK_SUCCESS)
        return 0;
    bank->topology = G.topology;
    return 1;
}

static int gpa_footprint_insert(VkGpaNativeFootprint *out, const VkGpaSourceOwner *source,
                                uint64_t view_base, uint64_t begin, uint64_t end) {
    if (!source->owner || !source->memory || begin < view_base) return 0;
    const uint64_t relative = begin - view_base, bytes = end - begin;
    if (relative > source->size || bytes > source->size - relative ||
        source->offset > UINT64_MAX - relative || bytes > UINT64_MAX - source->offset - relative)
        return 0;
    VkGpaNativeRange wanted = {source->memory, source->offset + relative, bytes, source->external};
    for (uint32_t i = 0; i < out->count; ) {
        const VkGpaNativeRange old = out->ranges[i];
        const uint64_t old_end = old.offset + old.size, wanted_end = wanted.offset + wanted.size;
        if (old.memory != wanted.memory || old.external != wanted.external ||
            old_end < wanted.offset || wanted_end < old.offset) {
            i++;
            continue;
        }
        if (old.offset < wanted.offset) wanted.offset = old.offset;
        wanted.size = (old_end > wanted_end ? old_end : wanted_end) - wanted.offset;
        out->ranges[i] = out->ranges[--out->count];
        i = 0;
    }
    if (out->count == VK_GPA_NATIVE_RANGES) return 0;
    out->ranges[out->count++] = wanted;
    return 1;
}

// gpa_lock held at bank selection. Empty pages reach the table's private dummy or scratch,
// and host imports stay explicitly marked for callers testing physical alias exclusion.
static void gpa_footprint(const VkGpaWriteScope *scope, VkGpaNativeFootprint *out) {
    *out = (VkGpaNativeFootprint){0};
    for (uint32_t i = 0; i < scope->effect_count; ++i) {
        const uint64_t start = scope->effects[i].addr, end = start + scope->effects[i].size;
        if ((end - 1) >> 24 >= L1_N || end - start > UINT64_C(16) * 1024 * 1024) return;
        for (uint64_t begin = start; begin < end; ) {
            const uint64_t remaining = 4096 - (begin & 4095);
            const uint64_t stop = end - begin < remaining ? end : begin + remaining;
            const uint32_t word = page_word(begin >> PAGE_SHIFT, 0), record = word ? G.cpu[word] : 0;
            if (record) {
                const typeof(G.authority[0]) *source = &G.authority[record];
                if (begin < source->lo || stop > source->hi ||
                    !gpa_footprint_insert(out, &source->source, source->buffer_base, begin, stop) ||
                    (source->twin.owner && !gpa_footprint_insert(out, &source->twin, source->twin_base, begin, stop)))
                    return;
            }
            begin = stop;
        }
    }
    out->complete = 1;
}

VkGpaBinding *vk_gpa_bind_locked(VkGpaWriteScope *scope, RcRegistryPosition read,
                                VkDescriptorBufferInfo *descriptor, uint64_t *generation, VkGpaNativeFootprint *footprint) {
    if (footprint) *footprint = (VkGpaNativeFootprint){0};
    if (!scope || scope->whole_domain || !scope->count || scope->manifest || read.scene != scope->position.scene ||
        !rc_registry_position_valid(read) || (read.ordinal & 1) || read.ordinal + 1 != scope->position.ordinal)
        return NULL;
    plat_mutex_lock(&gpa_lock);
    VkGpaBinding *bank = NULL;
    if (G.state > 0 && G.topology) {
        for (unsigned i = 0; i < GPA_BINDING_BANKS; ++i) {
            VkGpaBinding *candidate = &gpa_binding_banks[i];
            if (candidate->topology == G.topology) {
                bank = candidate;
                break;
            }
            if (!bank && !__atomic_load_n(&candidate->users, __ATOMIC_ACQUIRE)) bank = candidate;
        }
    }
    if (bank && !__atomic_load_n(&bank->users, __ATOMIC_ACQUIRE)) {
        if (bank->providers) rt_fatal("vk_gpa: idle immutable table still has providers");
        if (!gpa_prepare_bank(bank) || !gpa_collect_providers(bank)) bank = NULL;
        else for (uint32_t i = 0; i < bank->provider_count; ++i)
            vk_regular_device_owner_retain(bank->providers[i].owner, bank->providers[i].kind);
    }
    if (bank) {
        const uint32_t users = __atomic_add_fetch(&bank->users, 1, __ATOMIC_RELAXED);
        if (!users) rt_fatal("vk_gpa: immutable table reference exhausted");
        *descriptor = (VkDescriptorBufferInfo){bank->buffer, 0, (VkDeviceSize)WORDS * sizeof *G.cpu};
        *generation = bank->topology;
        if (footprint) gpa_footprint(scope, footprint);
    }
    plat_mutex_unlock(&gpa_lock);
    return bank;
}

void vk_gpa_binding_retain(VkGpaBinding *bank) {
    const uint32_t users = __atomic_fetch_add(&bank->users, 1, __ATOMIC_RELAXED);
    if (!users || users == UINT32_MAX) rt_fatal("vk_gpa: invalid immutable table retain");
}

void vk_gpa_binding_release(VkGpaBinding *bank) {
    if (!bank) return;
    VkGpaSourceOwner *providers = NULL;
    uint32_t count = 0;
    plat_mutex_lock(&gpa_lock);
    const uint32_t users = __atomic_fetch_sub(&bank->users, 1, __ATOMIC_ACQ_REL);
    if (!users) rt_fatal("vk_gpa: releasing an unheld immutable table");
    if (users == 1) {
        providers = bank->providers;
        count = bank->provider_count;
        bank->providers = NULL;
        bank->provider_count = 0;
    }
    plat_mutex_unlock(&gpa_lock);
    // A provider's final release can unpublish its pool. It must never run under the GPA lock.
    for (uint32_t i = 0; i < count; ++i) vk_regular_device_owner_release(providers[i].owner, providers[i].kind);
    free(providers);
}

void vk_gpa_binding_confirm(VkGpaWriteScope *scope, VkGpaBinding *bank) {
    if (!scope || !bank) return;
    plat_mutex_lock(&gpa_lock);
    if (!__atomic_load_n(&bank->users, __ATOMIC_ACQUIRE) || scope->immutable_topology || !bank->topology)
        rt_fatal("vk_gpa: emitted descriptor lost its immutable table");
    // The shader now owns this mapping version. Later live table changes cannot expand its actual reach.
    scope->immutable_topology = bank->topology;
    plat_mutex_unlock(&gpa_lock);
}

static void gpa_bindings_shutdown(VkCtx *c) {
    for (unsigned i = 0; i < GPA_BINDING_BANKS; ++i) {
        VkGpaBinding *bank = &gpa_binding_banks[i];
        if (__atomic_load_n(&bank->users, __ATOMIC_ACQUIRE) || bank->providers)
            rt_fatal("vk_gpa: device shutdown before immutable table recordings retired");
        if (bank->buffer)
            vk_concrete_budget_buffer_destroy(BUDGET_GPA_TABLE, c->vma, bank->buffer, bank->allocation);
        *bank = (VkGpaBinding){0};
    }
}

