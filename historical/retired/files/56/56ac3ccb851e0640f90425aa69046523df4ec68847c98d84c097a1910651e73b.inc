static VkPipelineCache cache_make(VkCtx *c, void *data, size_t size, size_t *kept,
                                      PipeCacheBlob *blob, int *deferred) {
    VkPipelineCache cache = VK_NULL_HANDLE;
    VkPipelineCacheCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = size,
                                    .pInitialData = size ? data : NULL};
    int pressure = 0;
    VkResult result = pipe_cache_driver_create(c->device, &ci, &cache, &pressure);
    pipe_cache_blob_free(data, blob);
    if (result != VK_SUCCESS) cache = VK_NULL_HANDLE;
    if (result != VK_SUCCESS && size) {
        if (deferred) *deferred = 1;
        if (pressure)
            rt_log("vk_pipeline: driver cache import of %llu bytes deferred for shared capacity", (unsigned long long)size);
        else rt_log("vk_pipeline: driver cache import failed (%d); using an empty cache for this run", (int)result);
        ci.initialDataSize = 0, ci.pInitialData = NULL;
        if (pipe_cache_driver_create(c->device, &ci, &cache, NULL) != VK_SUCCESS) cache = VK_NULL_HANDLE;
    }
    *kept = 0;
    if (cache && vkGetPipelineCacheData(c->device, cache, kept, NULL) != VK_SUCCESS) *kept = 0;
    return cache;
}

