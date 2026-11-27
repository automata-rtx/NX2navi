// The application buffer has a concrete size. Vulkan's cache allocation and merge are opaque estimates.
typedef struct {
    RcBudgetTicket ticket;
    int refused, allocation_failed;
} PipeCacheBlob;

static void *pipe_cache_blob_allocate(size_t size, void *opaque) {
    PipeCacheBlob *blob = opaque;
    RcAdmissionVector cost = {{0}};
    cost.amount[RC_BUDGET_RAM] = cost.amount[RC_BUDGET_COMMIT] = size;
    if (resource_core_budget_reserve(RC_BUDGET_PIPELINE, 0, &cost, &blob->ticket) != RC_ADMISSION_OK) {
        blob->refused = 1;
        return NULL;
    }
    void *data = malloc(size);
    if (!data) {
        resource_core_budget_cancel(&blob->ticket);
        blob->allocation_failed = 1;
        return NULL;
    }
    if (!rc_admission_accounted(resource_core_budget_materialize(&blob->ticket, &cost)))
        rt_fatal("vk_pipeline: pipeline cache data admission settlement failed");
    return data;
}

static void pipe_cache_blob_free(void *data, void *opaque) {
    PipeCacheBlob *blob = opaque;
    if (!data) return;
    resource_core_budget_retire(&blob->ticket);
    free(data);
    resource_core_budget_destroyed(&blob->ticket);
}

static int pipe_cache_opaque_begin(size_t input_bytes, RcBudgetTicket *ticket, uint64_t *estimate) {
    // Serialization size predicts work. It cannot identify the driver's working set, heap placement or lifetime.
    const uint64_t floor = UINT64_C(64) << 20;
    uint64_t input = input_bytes;
    if (input > (UINT64_MAX - floor) / 2) return 0;
    *estimate = floor + input + input / 2;
    RcAdmissionVector cost = {{0}};
    cost.amount[RC_BUDGET_RAM] = cost.amount[RC_BUDGET_COMMIT] = *estimate;
    return resource_core_budget_reserve(RC_BUDGET_PIPELINE, 0, &cost, ticket) == RC_ADMISSION_OK;
}

static VkResult pipe_cache_opaque_end(const char *operation, size_t input_bytes, uint64_t estimate,
                                    uint64_t commit_before, RcBudgetTicket *ticket, VkResult result) {
    if (resource_core_budget_opaque_done(ticket) != RC_ADMISSION_OK)
        rt_fatal("vk_pipeline: driver cache estimate settlement failed");
    // Measured process commit and hardware budgets replace the transient estimate once observations include it.
    resource_core_budget_refresh();
    if (input_bytes) {
        RcBudgetSnapshot after;
        resource_core_budget_snapshot(&after);
        rt_log("vk_pipeline: cache admission %s file_bytes=%llu estimated_bytes=%llu "
               "process_commit_before=%llu process_commit_after=%llu result=%d",
               operation, (unsigned long long)input_bytes, (unsigned long long)estimate,
               (unsigned long long)commit_before, (unsigned long long)after.sample.process_commit, (int)result);
    }
    return result;
}

static VkResult pipe_cache_driver_create(VkDevice device, const VkPipelineCacheCreateInfo *create,
                                         VkPipelineCache *cache, int *pressure) {
    RcBudgetTicket ticket = {0};
    uint64_t estimate;
    if (!pipe_cache_opaque_begin(create->initialDataSize, &ticket, &estimate)) {
        if (pressure) *pressure = 1;
        return VK_NOT_READY;
    }
    RcBudgetSnapshot before;
    resource_core_budget_snapshot(&before);
    VkResult result = vkCreatePipelineCache(device, create, NULL, cache);
    return pipe_cache_opaque_end("create", create->initialDataSize, estimate, before.sample.process_commit, &ticket, result);
}

static VkResult pipe_cache_driver_merge(VkDevice device, VkPipelineCache to, VkPipelineCache from) {
    size_t source_bytes = 0;
    if (vkGetPipelineCacheData(device, from, &source_bytes, NULL) != VK_SUCCESS) source_bytes = 0;
    RcBudgetTicket ticket = {0};
    uint64_t estimate;
    if (!pipe_cache_opaque_begin(source_bytes, &ticket, &estimate)) return VK_NOT_READY;
    RcBudgetSnapshot before;
    resource_core_budget_snapshot(&before);
    VkResult result = vkMergePipelineCaches(device, to, 1, &from);
    return pipe_cache_opaque_end("merge", source_bytes, estimate, before.sample.process_commit, &ticket, result);
}

static void pipe_cache_driver_destroy(VkDevice device, VkPipelineCache cache) {
    if (!cache) return;
    vkDestroyPipelineCache(device, cache, NULL);
    resource_core_budget_refresh();
    if (rt_knob("RESIDUAL_BUDGET_OBS", "0")) {
        RcBudgetSnapshot now;
        resource_core_budget_snapshot(&now);
        rt_log("vk_pipeline: cache admission destroyed process_commit=%llu",
               (unsigned long long)now.sample.process_commit);
    }
}
