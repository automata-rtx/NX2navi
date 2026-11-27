// Included by vk_cpu_sample_source.inc. A suspended direct read owns its private preparation, so completion,
// reclamation and guest registration replacement can proceed while its texture lock is released.
static void cpu_sample_detached_recipe(Tex *frozen, const Tex *entry) {
    *frozen = (Tex){.key = entry->key, .t = entry->t, .f = entry->f, .pub = entry->pub,
                    .ik = entry->ik, .material_intent = entry->material_intent,
                    .bc1_try = entry->bc1_try, .n_up = entry->n_up, .detached_read = 1};
    frozen->pub.image = VK_NULL_HANDLE;
}

static void cpu_sample_detached_dispose(Tex *frozen) {
    if (!frozen->detached_read) return;
    content_source_discard(frozen);
    if (frozen->material) content_release(frozen, 0);
    else if (frozen->pub.image) {
        vk_exec_image_gone(frozen->pub.image);
        vk_defer_image(frozen->pub.image, frozen->alloc);
    }
    *frozen = (Tex){0};
}

typedef struct { unsigned route; uint64_t deadline; } ConversionRecovery;

static void cpu_sample_conversion_failed(const VkCpuSampleRead *read, VkResult result, const char *cause) {
    cpu_sample_conversion_event(read, "conversion-failed");
    rt_fatal("vk: required converted texture preparation at scene %llu ordinal %llu: %s (result %d)",
             (unsigned long long)read->position.scene, (unsigned long long)read->position.ordinal, cause, (int)result);
}

static int cpu_sample_conversion_ready(const VkConversionRefusal *refusal) {
    RcBudgetReadiness now;
    resource_core_budget_readiness(refusal->required, &now);
    return resource_core_vma_dependency_ready(&refusal->dependency, &now);
}

static int cpu_sample_conversion_wait(const VkCpuSampleRead *read, VkConversionRefusal *refusal,
                                      ConversionRecovery *recovery) {
    VkResult result = refusal->result;
    if (result == VK_ERROR_DEVICE_LOST) vk_device_lost_check(result, "converted texture preparation");
    if (vk_device_is_lost()) return 0;
    if (result != VK_NOT_READY && result != VK_ERROR_OUT_OF_DEVICE_MEMORY && result != VK_ERROR_OUT_OF_HOST_MEMORY)
        cpu_sample_conversion_failed(read, result, "unsupported preparation");

    // Exact private preparation has one initial attempt and one required allocator give-back retry.
    // Exclude the disposable staging destroyed by our own failed attempt from observed external progress.
    unsigned route = recovery->route;
    if (route < 2) recovery->route++;
    else if (refusal->dependency.selected)
        resource_core_vma_dependency_rebase(&refusal->dependency, refusal->required);
    uint64_t original_fence = vk_exec_recording_fence();
    assert(tex_lock.depth == 1);
    unlock();
    extern void focused_conversion_retry_unlocked(const VkCpuSampleRead *);
    focused_conversion_retry_unlocked(read);
    // Collect handed work only. The current draw and open upload prefix belong to their recorders.
    vk_mem_collect();
    if (route == 1) {
        vk_mem_give_back();
        if (refusal->dependency.selected) {
            RcBudgetProgress progress;
            resource_core_budget_service(refusal->required, &refusal->dependency.peak, &progress);
        }
    }
    int ready = route < 2;
    if (!ready && refusal->dependency.selected) {
        // A bounded wait can observe earlier compatible retirement. A timer or unrelated fence is not readiness.
        if (!recovery->deadline) recovery->deadline = kern_now_ns() + 2000000000ull;
        while (!vk_device_is_lost()) {
            resource_core_budget_refresh();
            if (kern_now_ns() >= recovery->deadline) break;
            if ((ready = cpu_sample_conversion_ready(refusal))) break;
            VkConversionPrior prior = vk_conversion_prior(&refusal->dependency, original_fence);
            if (!prior.fence && !prior.upload) {
                // Retirement may have completed between the preceding collection and the ownership check.
                vk_mem_collect();
                resource_core_budget_refresh();
                ready = cpu_sample_conversion_ready(refusal);
                break;
            }
            resource_core_budget_wait(5);
            vk_mem_collect();
        }
    }
    lock();
    if (vk_device_is_lost()) return 0;
    if (!ready) cpu_sample_conversion_failed(read, result, "no compatible earlier capacity");
    cpu_sample_conversion_event(read, "conversion-retry");
    return 1;
}

static int cpu_sample_retry_upload(Tex **selected, Tex *frozen, VkCpuSampleRead *read,
                                   const TextureSourceObservation *observation, VkConversionRefusal *refusal) {
    Tex *entry = *selected;
    cpu_sample_detached_recipe(frozen, entry);
    frozen->source_copy = entry->source_copy;
    frozen->source_copy_size = entry->source_copy_size;
    frozen->source_copy_stamp = entry->source_copy_stamp;
    frozen->source_copy_authority = entry->source_copy_authority;
    frozen->source_copy_version = entry->source_copy_version;
    frozen->source_budget = entry->source_budget;
    memcpy(frozen->source_digest, entry->source_digest, sizeof frozen->source_digest);
    frozen->source_digest_valid = 1;
    entry->source_copy = NULL;
    entry->source_copy_size = 0;
    entry->source_budget = (RcBudgetTicket){0};
    content_source_discard(entry);
    *selected = frozen;
    ConversionRecovery recovery = {0};
    while (cpu_sample_conversion_wait(read, refusal, &recovery)) {
        if (!frozen->pub.image && !cpu_sample_replace_raw(frozen, refusal)) continue;
        frozen->source_digest_valid = 1;
        upload_mode(frozen, NULL, 0, observation, refusal);
        if (cpu_sample_uploaded(frozen, read)) return 1;
        if (!frozen->source_copy || refusal->result == VK_SUCCESS)
            cpu_sample_conversion_failed(read, VK_ERROR_OUT_OF_HOST_MEMORY, "exact material publication failed");
    }
    return 0;
}

static int cpu_sample_retry_restore(Tex **selected, Tex *frozen, TextureMaterial *material,
                                    const VkCpuSampleRead *read, VkConversionRefusal *refusal) {
    MaterialSource *provider = material->provider;
    if (!provider) cpu_sample_conversion_failed(read, VK_ERROR_FORMAT_NOT_SUPPORTED, "missing exact restore provider");
    if (provider->restore_readers == UINT32_MAX) rt_fatal("vk: converted restore reader limit");
    provider->restore_readers++;
    cpu_sample_detached_recipe(frozen, *selected);
    texture_material_acquire(material, 1);
    content_associate(frozen, material);
    *selected = frozen;
    ConversionRecovery recovery = {0};
    int ready = 0;
    while (cpu_sample_conversion_wait(read, refusal, &recovery)) {
        if (content_restore_mode(frozen, material, NULL, refusal)) {
            ready = 1;
            break;
        }
        if (refusal->result == VK_SUCCESS)
            cpu_sample_conversion_failed(read, VK_ERROR_OUT_OF_HOST_MEMORY, "exact material restore failed");
    }
    provider->restore_readers--;
    return ready;
}
