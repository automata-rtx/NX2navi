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

static int cpu_sample_conversion_wait(const VkCpuSampleRead *read, uint32_t *wait_ms) {
    if (vk_device_is_lost()) return 0;
    cpu_sample_conversion_event(read, "conversion-retry");
    assert(tex_lock.depth == 1);
    unlock();
    extern void focused_conversion_retry_unlocked(const VkCpuSampleRead *);
    focused_conversion_retry_unlocked(read);
    // Collect work already handed to the queue. The open upload and scene command buffers belong to their recorders.
    vk_mem_collect();
    vk_mem_give_back();
    resource_core_budget_refresh();
    resource_core_budget_wait(*wait_ms);
    lock();
    if (*wait_ms < 64) *wait_ms *= 2;
    return !vk_device_is_lost();
}

static int cpu_sample_retry_upload(Tex **selected, Tex *frozen, VkCpuSampleRead *read,
                                   const TextureSourceObservation *observation) {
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
    uint32_t wait_ms = 1;
    while (cpu_sample_conversion_wait(read, &wait_ms)) {
        if (!frozen->pub.image && !cpu_sample_replace_raw(frozen, 1)) continue;
        frozen->source_digest_valid = 1;
        upload_mode(frozen, NULL, 0, observation, 1);
        if (cpu_sample_uploaded(frozen, read)) return 1;
        if (!frozen->source_copy) break;
    }
    return 0;
}

static int cpu_sample_retry_restore(Tex **selected, Tex *frozen, TextureMaterial *material,
                                    const VkCpuSampleRead *read) {
    MaterialSource *provider = material->provider;
    if (!provider) return 0;
    if (provider->restore_readers == UINT32_MAX) rt_fatal("vk: converted restore reader limit");
    provider->restore_readers++;
    cpu_sample_detached_recipe(frozen, *selected);
    texture_material_acquire(material, 1);
    content_associate(frozen, material);
    *selected = frozen;
    uint32_t wait_ms = 1;
    int ready = 0;
    while (cpu_sample_conversion_wait(read, &wait_ms)) {
        if (content_restore_mode(frozen, material, NULL, 1)) {
            ready = 1;
            break;
        }
    }
    provider->restore_readers--;
    return ready;
}
