static void arena_destroy(Arena *arena) {
    resource_core_vma_destroy_buffer(vk_ctx()->vma, arena->buf, arena->alloc);
    regular_payload_free(arena->cpu, &arena->cpu_budget);
    free(arena);
}

static unsigned arena_reclaim(void *context, const RcAdmissionVector *deficit) {
    (void)context;
    uint64_t bytes = 0, requested = 0;
    for (unsigned i = 0; i < RC_ADMISSION_MAX_DOMAINS; i++)
        if (deficit->amount[i] > requested) requested = deficit->amount[i];
    unsigned count = 0;
    for (;;) {
        plat_mutex_lock(&free_lock);
        Arena *arena = free_arenas;
        if (arena) free_arenas = arena->next;
        plat_mutex_unlock(&free_lock);
        if (!arena) break;
        bytes += arena->size;
        arena_destroy(arena);
        if (++count >= 4 || bytes >= requested) break;
    }
    return count;
}

static void arena_register(void *unused) {
    (void)unused;
    uint32_t domains = ((UINT32_C(1) << RC_ADMISSION_MAX_DOMAINS) - 1) & ~(UINT32_C(1) << RC_BUDGET_STAGING);
    if (resource_core_budget_register_reclaimer(RC_BUDGET_SNAPSHOT, domains, arena_reclaim, NULL) != RC_ADMISSION_OK)
        rt_fatal("vk_usnap: cannot register snapshot reclaimer");
}

static Arena *arena_reuse(uint64_t need) {
    plat_mutex_lock(&free_lock);
    Arena **p = &free_arenas;
    while (*p && (*p)->size < need) p = &(*p)->next;
    Arena *arena = *p;
    if (arena) *p = arena->next;
    plat_mutex_unlock(&free_lock);
    return arena;
}

static int arena_spare_ready(void *context) {
    const uint64_t need = *(const uint64_t *)context;
    plat_mutex_lock(&free_lock);
    const Arena *arena = free_arenas;
    while (arena && arena->size < need) arena = arena->next;
    plat_mutex_unlock(&free_lock);
    return arena != NULL;
}

static uint64_t arena_prior(uint64_t fence, uint64_t need, const RcVmaDependency *dependency) {
    uint64_t handed = vk_sync_handed_final_fence(), prior = 0;
    plat_mutex_lock(&free_lock);
    for (const Arena *a = active_arenas; a; a = a->active_next)
        if (a->fence && a->fence < fence && a->fence <= handed &&
            (a->size >= need || resource_core_vma_dependency_candidate(dependency, a->alloc)) &&
            (!prior || a->fence < prior)) prior = a->fence;
    plat_mutex_unlock(&free_lock);
    return prior;
}

typedef struct {
    uint8_t *bytes;
    RcBudgetTicket charge;
} SnapshotSeed;

static void snapshot_seed_destroy(SnapshotSeed *seed) {
    if (!seed->bytes) return;
    regular_payload_free(seed->bytes, &seed->charge);
    *seed = (SnapshotSeed){0};
}

static int snapshot_seed_capture(SnapshotSeed *seed, const Reg *regions, int count, uint64_t extent) {
    RcAdmissionVector cost = {{0}};
    cost.amount[RC_BUDGET_RAM] = cost.amount[RC_BUDGET_COMMIT] = extent;
    if (extent > SIZE_MAX || resource_core_budget_reserve(RC_BUDGET_SNAPSHOT, 1, &cost, &seed->charge) != RC_ADMISSION_OK)
        return 0;
    seed->bytes = calloc(1, (size_t)extent);
    if (!seed->bytes) {
        resource_core_budget_cancel(&seed->charge);
        return 0;
    }
    if (resource_core_budget_materialize(&seed->charge, &cost) != RC_ADMISSION_OK)
        rt_fatal("vk_usnap: cannot settle a private snapshot seed");
    uint64_t mapping = mem_mapping_serial(), protection = mem_protection_serial();
    for (int i = 0; i < count; i++) {
        const Reg *r = &regions[i];
        uint64_t n = r->hi - r->lo;
        if (!mapping || !protection || !n || r->off > extent || n > extent - r->off || !mem_read_hold(r->lo, n)) {
            snapshot_seed_destroy(seed);
            return 0;
        }
        int current = mem_mapping_range_unchanged(r->lo, n, mapping) &&
            mem_protection_range_unchanged(r->lo, n, protection);
        if (current) memcpy(seed->bytes + r->off, (const void *)(uintptr_t)r->lo, (size_t)n);
        mem_read_release();
        if (!current || !mem_mapping_range_unchanged(r->lo, n, mapping) ||
            !mem_protection_range_unchanged(r->lo, n, protection)) {
            snapshot_seed_destroy(seed);
            return 0;
        }
    }
    return 1;
}

static Arena *arena_get(uint64_t need, uint64_t fence, const Reg *regions, int count) {
    static PlatOnce once = PLAT_ONCE_INIT;
    plat_once(&once, arena_register, NULL);
    SnapshotSeed seed = {0};
    Arena *a = arena_reuse(need);
    if (!a) {
        a = calloc(1, sizeof *a);
        if (!a) rt_fatal("vk_usnap: out of memory");
        a->size = need < ARENA_MIN ? ARENA_MIN : (need + (1u << 20) - 1) & ~(uint64_t)((1u << 20) - 1);
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = a->size,
            .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
            .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        RcVmaDependency dependency = {0};
        RcVmaRequest request = {.producer = RC_BUDGET_SNAPSHOT, .required = 1, .dependency = &dependency};
        if (vk_dlaa_available()) {
            // Companion host reservations use one atomic peak. The VMA ABI cannot select a single-heap
            // dependency for that admission. An adequately sized earlier arena can still supply a spare.
            request.dependency = NULL;
            request.host_bytes = a->size;
            request.host_ticket = &a->cpu_budget;
        }
        VkResult result = resource_core_vma_create_buffer(&request, vk_ctx()->vma, &bi, &ai, &a->buf, &a->alloc,
                                                         &info, NULL);
        if (result == VK_NOT_READY || result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
            // Observe the original submit bytes before parking for earlier work. Once captured, a retry can
            // fill only these bytes. Async replay may keep the legacy pre-capture fallback.
            if (fence && snapshot_seed_capture(&seed, regions, count, need)) {
                uint64_t earlier = arena_prior(fence, need, &dependency);
                if (vk_regular_buffer_progress(&dependency, fence, earlier, arena_spare_ready, &need)) {
                    Arena *spare = arena_reuse(need);
                    if (spare) { free(a); a = spare; result = VK_SUCCESS; }
                    else {
                        memset(&dependency, 0, sizeof dependency);
                        result = resource_core_vma_create_buffer(&request, vk_ctx()->vma, &bi, &ai, &a->buf,
                                                                 &a->alloc, &info, NULL);
                    }
                }
                rt_log("resource-core regular-buffer snapshot-recovery scene=%llu earlier=%llu bytes=%llu result=%d",
                    (unsigned long long)fence, (unsigned long long)earlier, (unsigned long long)need, (int)result);
                if (result != VK_SUCCESS) {
                    snapshot_seed_destroy(&seed);
                    if (result == VK_ERROR_DEVICE_LOST) vk_device_lost_check(result, "placing original uniform snapshot");
                    rt_fatal("vk_usnap: original uniform snapshot admission failed (%d)", (int)result);
                }
            }
        }
        if (result != VK_SUCCESS) {
            rt_log("vk_usnap: shared arena admission of %llu bytes failed (%d)", (unsigned long long)a->size, result);
            if (result == VK_ERROR_DEVICE_LOST) vk_device_lost_check(result, "allocating uniform snapshot arena");
            free(a);
            return NULL;
        }
        if (!a->map) {
            a->map = info.pMappedData;
            if (!a->map) rt_fatal("vk_usnap: admitted arena has no mapping");
            if (a->cpu_budget.token.ledger) {
                a->cpu = malloc(a->size);
                RcAdmissionVector actual = {{0}};
                actual.amount[RC_BUDGET_RAM] = actual.amount[RC_BUDGET_COMMIT] = a->size;
                RcAdmissionStatus accounted = a->cpu ? resource_core_budget_materialize(&a->cpu_budget, &actual) :
                                                       resource_core_budget_cancel(&a->cpu_budget);
                if (accounted != RC_ADMISSION_OK) rt_fatal("vk_usnap: cannot settle CPU snapshot storage");
            }
        }
    }
    a->prefilled = seed.bytes != NULL;
    if (seed.bytes) {
        memcpy(a->map, seed.bytes, (size_t)need);
        if (a->cpu) memcpy(a->cpu, seed.bytes, (size_t)need);
        vmaFlushAllocation(vk_ctx()->vma, a->alloc, 0, need);
        snapshot_seed_destroy(&seed);
    }
    a->refs = 1;
    a->fence = fence;
    plat_mutex_lock(&free_lock);
    a->active_next = active_arenas;
    active_arenas = a;
    plat_mutex_unlock(&free_lock);
    return a;
}

void vk_regular_snapshot_retain(void *owner) {
    __atomic_add_fetch(&((Arena *)owner)->refs, 1, __ATOMIC_RELAXED);
}

void vk_regular_snapshot_release(void *owner) {
    Arena *a = owner;
    if (!a || __atomic_sub_fetch(&a->refs, 1, __ATOMIC_ACQ_REL)) return;
    plat_mutex_lock(&free_lock);
    Arena **p = &active_arenas;
    while (*p && *p != a) p = &(*p)->active_next;
    if (!*p) rt_fatal("vk_usnap: released arena is missing its allocation owner");
    *p = a->active_next;
    a->fence = 0;
    a->next = free_arenas;
    free_arenas = a;
    plat_mutex_unlock(&free_lock);
}

static void arena_done(void *owner) { vk_regular_snapshot_release(owner); }
static void arena_cancel(void *owner, int may_have_executed) {
    // The existing owned callback runs only after handoff settles or for work known unhanded.
    (void)may_have_executed;
    vk_regular_snapshot_release(owner);
}

