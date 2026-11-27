static unsigned scratch_reclaim(void *context, const RcAdmissionVector *deficit) {
    (void)context;
    Chunk retired[SPARE_CHUNKS];
    unsigned n = 0;
    plat_mutex_lock(&spare_lock);
    uint64_t bytes = 0, requested = 0;
    for (unsigned i = 0; i < RC_ADMISSION_MAX_DOMAINS; i++)
        if (deficit->amount[i] > requested) requested = deficit->amount[i];
    while (nspare_chunk && (!n || bytes < requested)) {
        retired[n] = spare_chunk[--nspare_chunk];
        bytes += retired[n++].size;
    }
    plat_mutex_unlock(&spare_lock);
    for (unsigned i = 0; i < n; i++)
        resource_core_vma_destroy_buffer(vk_ctx()->vma, retired[i].buf, retired[i].alloc);
    return n;
}

static void scratch_register(void *unused) {
    (void)unused;
    uint32_t domains = ((UINT32_C(1) << RC_ADMISSION_MAX_DOMAINS) - 1) & ~(UINT32_C(1) << RC_BUDGET_STAGING);
    if (resource_core_budget_register_reclaimer(RC_BUDGET_BUFFER, domains, scratch_reclaim, NULL) != RC_ADMISSION_OK)
        rt_fatal("vk: cannot register replay scratch reclaimer");
}

static void scratch_attach(Chunk *chunk, uint64_t fence) {
    ScratchUse *use = malloc(sizeof *use);
    if (!use) rt_fatal("vk: replay scratch custody allocation failed");
    plat_mutex_lock(&spare_lock);
    *use = (ScratchUse){.next = scratch_active, .buffer = chunk->buf, .alloc = chunk->alloc, .map = chunk->map,
        .size = chunk->size, .fence = fence, .refs = 1};
    chunk->use = scratch_active = use;
    plat_mutex_unlock(&spare_lock);
}

static void scratch_release(ScratchUse *use) {
    if (!use || __atomic_sub_fetch(&use->refs, 1, __ATOMIC_ACQ_REL)) return;
    plat_mutex_lock(&spare_lock);
    ScratchUse **link = &scratch_active;
    while (*link && *link != use) link = &(*link)->next;
    if (!*link) rt_fatal("vk: replay scratch lost its original owner");
    *link = use->next;
    int keep = use->size == CHUNK_BYTES && nspare_chunk < SPARE_CHUNKS;
    if (keep) spare_chunk[nspare_chunk++] = (Chunk){.buf = use->buffer, .alloc = use->alloc,
        .map = use->map, .size = use->size};
    plat_mutex_unlock(&spare_lock);
    if (!keep) resource_core_vma_destroy_buffer(vk_ctx()->vma, use->buffer, use->alloc);
    free(use);
}

void vk_regular_buffer_storage_retain(void *owner, VkRegularBufferStorage kind) {
    if (kind == REGULAR_STORAGE_ARENA) vk_regular_snapshot_retain(owner);
    else __atomic_add_fetch(&((ScratchUse *)owner)->refs, 1, __ATOMIC_RELAXED);
}

void vk_regular_buffer_storage_release(void *owner, VkRegularBufferStorage kind) {
    if (kind == REGULAR_STORAGE_ARENA) vk_regular_snapshot_release(owner);
    else scratch_release(owner);
}
static int scratch_spare_ready(void *context) {
    const uint64_t request = *(const uint64_t *)context;
    plat_mutex_lock(&spare_lock);
    int ready = nspare_chunk && request <= CHUNK_BYTES;
    plat_mutex_unlock(&spare_lock);
    return ready;
}

static uint64_t scratch_prior(uint64_t fence, uint64_t requested, const RcVmaDependency *dependency) {
    uint64_t prior = 0, handed = vk_sync_handed_final_fence();
    plat_mutex_lock(&spare_lock);
    for (ScratchUse *use = scratch_active; use; use = use->next)
        if (use->fence < fence && use->fence <= handed &&
            ((requested <= CHUNK_BYTES && use->size == CHUNK_BYTES) ||
             resource_core_vma_dependency_candidate(dependency, use->alloc)) &&
            (!prior || use->fence < prior)) prior = use->fence;
    plat_mutex_unlock(&spare_lock);
    return prior;
}

static VkResult scratch_try(VkExec *ex, uint64_t size, VkBuffer *buf, VkDeviceSize *off, uint8_t **out,
                            RcVmaDependency *dependency) {
    static PlatOnce once = PLAT_ONCE_INIT;
    plat_once(&once, scratch_register, NULL);
    if (!size || size > UINT64_MAX - 255) return VK_ERROR_OUT_OF_HOST_MEMORY;
    size = (size + 255) & ~255ull;
    CbRes *r = cb_res(ex);
    Chunk *c = r->nchunks ? &r->chunks[r->nchunks - 1] : NULL;
    if (!c || size > c->size - c->used) {
        uint64_t n = size > CHUNK_BYTES ? size : CHUNK_BYTES;
        if (r->nchunks == r->cchunks) r->chunks = grow(r->chunks, &r->cchunks, sizeof *r->chunks);
        c = &r->chunks[r->nchunks];
        int reused = 0;
        if (n == CHUNK_BYTES) {
            plat_mutex_lock(&spare_lock);
            if (nspare_chunk) { *c = spare_chunk[--nspare_chunk]; reused = 1; }
            plat_mutex_unlock(&spare_lock);
        }
        if (!reused) {
            VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n,
                .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                .requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
            VmaAllocationInfo info;
            *c = (Chunk){0};
            RcVmaRequest request = {.producer = RC_BUDGET_BUFFER, .required = 1, .dependency = dependency};
            VkResult result = resource_core_vma_create_buffer(&request, vk_ctx()->vma, &bi, &ai, &c->buf,
                                                             &c->alloc, &info, NULL);
            if (result != VK_SUCCESS) return result;
            c->map = info.pMappedData;
            if (!c->map) rt_fatal("vk: admitted replay scratch has no mapping");
            c->size = n;
        }
        c->used = 0;
        scratch_attach(c, ex->fence);
        r->nchunks++;
    }
    *buf = c->buf;
    *off = c->used;
    *out = c->map + c->used;
    c->used += size;
    return VK_SUCCESS;
}

static uint8_t *scratch(VkExec *ex, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    uint8_t *result = NULL;
    VkResult status = scratch_try(ex, size, buf, off, &result, NULL);
    // Some older callers hold a guest read window. Preserve that call contract and its single pressure retry.
    if (status == VK_NOT_READY || status == VK_ERROR_OUT_OF_HOST_MEMORY || status == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        vk_mem_give_back();
        status = scratch_try(ex, size, buf, off, &result, NULL);
    }
    if (status != VK_SUCCESS) rt_fatal("vk: transient buffer of %llu bytes failed (%d)", (unsigned long long)size, status);
    return result;
}

static uint8_t *regular_scratch(VkExec *ex, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    RcVmaDependency dependency = {0};
    uint8_t *result = NULL;
    VkResult status = scratch_try(ex, size, buf, off, &result, &dependency);
    if (status == VK_NOT_READY || status == VK_ERROR_OUT_OF_HOST_MEMORY || status == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        // Source acquisition is finished. The caller holds private bytes and owns no guest/source locks while waiting.
        uint64_t prior = scratch_prior(ex->fence, size, &dependency);
        if (vk_regular_buffer_progress(&dependency, ex->fence, prior, scratch_spare_ready, &size))
            status = scratch_try(ex, size, buf, off, &result, NULL);
        RcRegistryPosition at = vk_exec_resource_position();
        rt_log("resource-core regular-buffer scratch-recovery scene=%llu ordinal=%llu earlier=%llu bytes=%llu result=%d",
               (unsigned long long)at.scene, (unsigned long long)at.ordinal,
               (unsigned long long)prior, (unsigned long long)size, (int)status);
    }
    if (status == VK_ERROR_DEVICE_LOST) vk_device_lost_check(status, "recording a captured regular buffer input");
    if (status != VK_SUCCESS)
        rt_fatal("vk: original buffer scratch admission of %llu bytes failed (%d)", (unsigned long long)size, status);
    return result;
}

