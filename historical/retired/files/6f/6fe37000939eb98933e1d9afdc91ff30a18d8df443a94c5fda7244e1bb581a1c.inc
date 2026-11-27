// One ordinary 2D BC4 UNORM texture has one physical eight-byte block at level zero.
enum { CPU_SAMPLE_BLOCK_BYTES = 8, CPU_SAMPLE_MAX_STORAGE = 4096 };
typedef enum {
    CPU_SAMPLE_RAW_IMPORT, CPU_SAMPLE_INELIGIBLE_REGISTRATION, CPU_SAMPLE_ADDRESS_ALIAS, CPU_SAMPLE_GUEST_REGION,
    CPU_SAMPLE_REMAP, CPU_SAMPLE_PROTECTION, CPU_SAMPLE_POOL_MISSING, CPU_SAMPLE_SHADOW,
    CPU_SAMPLE_POOL_NOT_RAW, CPU_SAMPLE_SAME_OPERATION_WRITER, CPU_SAMPLE_REGISTRY_LEASE,
    CPU_SAMPLE_EARLIER_PRODUCER, CPU_SAMPLE_SOURCE_UNCERTAIN, CPU_SAMPLE_UNTRACKED, CPU_SAMPLE_CAPTURE_REFUSED,
    CPU_SAMPLE_READ_STALE, CPU_SAMPLE_UNAVAILABLE, CPU_SAMPLE_REASON_COUNT
} CpuSampleReason;

static void cpu_sample_reason(const VkCpuSampleRead *read, CpuSampleReason reason, RcRegistryResult registry) {
    static uint8_t reports[CPU_SAMPLE_REASON_COUNT]; // Texture lock held.
    static const char *const reasons[] = {
        "raw-import", "registration", "address-alias", "guest-region", "remap", "protection", "pool-missing",
        "shadow-import", "pool-not-raw", "same-operation-writer", "registry-lease", "earlier-producer",
        "source-uncertain", "untracked", "capture-refused", "read-stale", "native-unavailable"
    };
    if (reports[reason] >= 4) return;
    reports[reason]++;
    rt_log("resource-core cpu-sample qualification frame=%llu scene=%llu ordinal=%llu slot=%d serial=%llu "
           "address=%#llx storage=%llu mapping=%llu backing=%#llx coverage=%d result=%s",
           (unsigned long long)frames_now(), (unsigned long long)read->position.scene,
           (unsigned long long)read->position.ordinal, read->slot, (unsigned long long)read->serial,
           (unsigned long long)read->address, (unsigned long long)read->size, (unsigned long long)read->mapping,
           (unsigned long long)(uintptr_t)read->backing_buffer, (int)registry, reasons[reason]);
}

static int cpu_sample_shape(const tex_t *t, const view_t *view) {
    const nvn_texdesc *d = &t->d;
    uint64_t address = (uintptr_t)t->mem;
    if (!t->serial || address % CPU_SAMPLE_BLOCK_BYTES || !tex_mirrored(t) ||
        !(t->pool_flags & (NVN_MEMORY_POOL_FLAGS_CPU_CACHED | NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED)) ||
        (t->pool_flags & (NVN_MEMORY_POOL_FLAGS_PHYSICAL | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) ||
        d->format != NVN_FORMAT_RGTC1_UNORM || d->target != NVN_TEXTURE_TARGET_2D ||
        d->width != 1 || d->height != 1 || d->depth > 1 || d->levels > 1 || d->samples > 1 ||
        t->L.layers != 1 || t->L.bpb != CPU_SAMPLE_BLOCK_BYTES ||
        t->L.size < CPU_SAMPLE_BLOCK_BYTES || t->L.size > CPU_SAMPLE_MAX_STORAGE ||
        address >= RT_ADDRESS_LIMIT || t->L.size > RT_ADDRESS_LIMIT - address) return 0;
    return !view || ((!view->set_format || view->format == NVN_FORMAT_RGTC1_UNORM) &&
        (!view->set_target || view->target == NVN_TEXTURE_TARGET_2D) &&
        (!view->set_levels || !view->base_level) && (!view->set_layers || !view->min_layer));
}

int vk_cpu_sample_candidate_locked(int id) {
    if (id < 0 || id >= ntslots || !tslots[id].used) return 0;
    const TexSlot *slot = &tslots[id];
    if (!slot->finalized && slot->cpu_sample_mapping && cpu_sample_shape(&slot->t, slot->has_view ? &slot->v : NULL))
        return 1;
    if (slot->t.d.format == NVN_FORMAT_RGTC1_UNORM && slot->t.d.width == 1 && slot->t.d.height == 1) {
        VkCpuSampleRead probe = {.position = vk_exec_resource_position(), .address = (uintptr_t)slot->t.mem,
            .size = slot->t.L.size, .serial = slot->t.serial, .mapping = slot->cpu_sample_mapping, .slot = id};
        cpu_sample_reason(&probe, CPU_SAMPLE_INELIGIBLE_REGISTRATION, RC_REGISTRY_INVALID);
    }
    return 0;
}

static int cpu_sample_attachment_disjoint(RcSourceRange source, VkImage sampled, const VkExecTarget *target) {
    if (!target->image) return 1;
    if (target->image == sampled || !target->tex || !target->img || target->img->gone) return 0;
    RcSourceRange attachment = {1, (uintptr_t)target->tex->mem, target->tex->L.size};
    // A target can name an alternate representation. When its original backing and represented address disagree,
    // leave both its current feedback decision and any sampled aliases with the working path.
    return attachment.offset == target->img->addr && rc_range_valid(attachment) && !rc_range_overlap(source, attachment);
}

int vk_cpu_sample_feedback_disjoint_locked(int id, const VkExec *ex) {
    if (!vk_cpu_sample_candidate_locked(id)) return 0;
    const TexSlot *slot = &tslots[id];
    const uint64_t address = (uintptr_t)slot->t.mem;
    RcSourceRange source = {1, address, slot->t.L.size};
    if (!mem_mapping_range_unchanged(address, source.size, slot->cpu_sample_mapping)) return 0;
    TexKey key;
    make_key(&slot->t, &key);
    const Tex *entry = nvn_hm_get(&by_key, &key);
    const Tex *alias = nvn_hm_get(&by_addr, &address);
    if ((alias && (alias != entry || alias->next_at)) || (entry &&
        (entry->pub.gpu_owned || entry->material_writable || entry->superseded || entry->overwritten))) return 0;
    // Even a still-valid cached resolution may be an alias. The direct class only owns its original entry.
    if (slot->ce && slot->cgen == agen[sinfo[id] & 0xffff] && slot->ce != entry) return 0;
    VkImage sampled = entry ? entry->pub.image : VK_NULL_HANDLE;
    for (uint32_t i = 0; i < ex->pass_ncolor; i++)
        if (!cpu_sample_attachment_disjoint(source, sampled, &ex->color[i])) return 0;
    return cpu_sample_attachment_disjoint(source, sampled, &ex->depth);
}

static int cpu_sample_range_contains(RtRange region, uint64_t address, uint64_t size) {
    return address >= region.base && address - region.base < region.size &&
        size <= region.size - (address - region.base);
}

static CpuSampleReason cpu_sample_backing(const VkCpuSampleRead *read, VkMemSpan *span) {
    const RtGuestLayout *layout = mem_layout();
    // The original import must cover ordinary address-backed guest memory. A moved stack source is unreadable
    // under mem_read_hold. Its destination, module storage and mapped NVN aliases lie outside this class.
    if (!cpu_sample_range_contains(layout->heap, read->address, read->size) &&
        !cpu_sample_range_contains(layout->alias, read->address, read->size)) return CPU_SAMPLE_GUEST_REGION;
    if (!mem_mapping_range_unchanged(read->address, read->size, read->mapping)) return CPU_SAMPLE_REMAP;
    if (!mem_protection_range_unchanged(read->address, read->size, read->protection)) return CPU_SAMPLE_PROTECTION;
    if (!vk_mem_lookup(read->address, read->size, span)) return CPU_SAMPLE_POOL_MISSING;
    if (vk_mem_cpu_visible_span(span, read->address, read->size)) return CPU_SAMPLE_RAW_IMPORT;
    return span->pool && !span->alloc && vk_mem_shadow_storage() ? CPU_SAMPLE_SHADOW : CPU_SAMPLE_POOL_NOT_RAW;
}

static int cpu_sample_capture_block(const VkCpuSampleRead *read, uint64_t *block, uint8_t *full) {
    if (!mem_read_hold(read->address, read->size)) return 0;
    int current = mem_mapping_range_unchanged(read->address, read->size, read->mapping) &&
        mem_protection_range_unchanged(read->address, read->size, read->protection);
    if (current) {
        // The first block is at byte zero in both pitched and block-linear level zero. Capture the bytes used by
        // the sampler with one aligned load. A mapping hold permits CPU stores. Padding belongs to the saved
        // upload recipe and cannot change the sampled texel.
        *block = __atomic_load_n((const uint64_t *)(uintptr_t)read->address, __ATOMIC_RELAXED);
        if (full) {
            memcpy(full, (const void *)(uintptr_t)read->address, (size_t)read->size);
            memcpy(full, block, sizeof *block);
        }
    }
    mem_read_release();
    return current;
}

static int cpu_sample_read_permitted(const VkCpuSampleRead *read, const RcRegistryReadObservation *original) {
    RcRegistryReadObservation current;
    return vk_exec_effects_read_allowed(read->address, read->size) &&
        rc_registry_read_revalidate(rc_registry_runtime(), original, submit_epoch,
            vk_exec_resource_position(), &current) == RC_REGISTRY_OK;
}

void vk_cpu_sample_release_locked(VkCpuSampleRead *read) {
    if (read->source.id) rc_registry_source_release(rc_registry_runtime(), &read->source);
    *read = (VkCpuSampleRead){0};
}

static int cpu_sample_replace_raw(Tex *entry) {
    const ImgKey *key = &entry->ik;
    VkImageCreateInfo create = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = key->flags, .imageType = key->type, .format = key->format,
        .extent = {key->w, key->h, key->d}, .mipLevels = key->levels, .arrayLayers = key->layers,
        .samples = key->samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = key->usage,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocation allocation = NULL;
    VkImage image = suballoc_image(vk_ctx(), &create, &allocation);
    if (!image && vma_image(vk_ctx(), &create, key, &image, &allocation) != VK_SUCCESS) return 0;
    VmaAllocationInfo properties;
    vmaGetAllocationInfo(vk_ctx()->vma, allocation, &properties);
    VkImage old_image = entry->pub.image;
    VmaAllocation old_allocation = entry->alloc;
    image_owner_replaced(entry, image);
    entry->pub.image = image;
    entry->alloc = allocation;
    entry->bytes = properties.size;
    entry->uploaded = 0;
    entry->reused = entry->reusable = 0;
    init_image(entry, vk_upload_begin());
    vk_upload_end();
    vk_exec_image_gone(old_image);
    vk_defer_image(old_image, old_allocation);
    tex_gen_bump(entry->key.addr);
    return 1;
}

static int cpu_sample_upload(Tex *entry, VkCpuSampleRead *read, const TextureSourceObservation *observation,
                             const uint8_t *captured, const TextureSourceAuthority *authority) {
    if (source_capture_next == UINT64_MAX) rt_fatal("vk: source capture identity exhausted");
    uint64_t id = ++source_capture_next;
    RcPreparedInput input = {id, id, 1, id, RC_PROVIDER_CAPTURE};
    if (rc_registry_read_commit(rc_registry_runtime(), &authority->ordered, &input, &read->version) != RC_REGISTRY_OK)
        return 0;
    RcAdmissionVector cost = {{0}};
    cost.amount[RC_BUDGET_RAM] = cost.amount[RC_BUDGET_COMMIT] = read->size;
    RcBudgetTicket budget = {0};
    if (resource_core_budget_reserve(RC_BUDGET_SNAPSHOT, 1, &cost, &budget) != RC_ADMISSION_OK) return 0;
    uint8_t *bytes = malloc((size_t)read->size);
    if (!bytes) {
        resource_core_budget_cancel(&budget);
        return 0;
    }
    if (!rc_admission_accounted(resource_core_budget_materialize(&budget, &cost)))
        rt_fatal("vk: CPU sample capture admission settlement failed");
    memcpy(bytes, captured, (size_t)read->size);
    // A legacy raw image may still have readers. Install a different allocation before writing. Already-versioned
    // images detach through upload's content_write_begin, which gives their old readers the same lifetime contract.
    if (entry->uploaded && !entry->material && (!entry->alloc || !cpu_sample_replace_raw(entry))) goto discard;
    entry->source_copy = bytes;
    entry->source_copy_size = read->size;
    entry->source_copy_stamp = observation->stamp;
    entry->source_copy_authority = *authority;
    entry->source_copy_version = read->version;
    entry->source_budget = budget;
    material_snapshot_bytes += read->size;
    blake3_hasher hash;
    blake3_hasher_init(&hash);
    blake3_hasher_update(&hash, bytes, (size_t)read->size);
    blake3_hasher_finalize(&hash, entry->source_digest, sizeof entry->source_digest);
    entry->source_digest_valid = 1;
    upload(entry, NULL, 0, observation);
    return entry->uploaded && !entry->up_retry && entry->material && entry->material->ready &&
        entry->material->provider && rc_input_equal(&entry->material->input, &input);

discard:
    free(bytes);
    resource_core_budget_retire(&budget);
    resource_core_budget_destroyed(&budget);
    return 0;
}

VkTextureSampleStatus vk_cpu_sample_prepare_locked(int id, VkTextureSample *sample, VkCpuSampleRead *read) {
    *sample = (VkTextureSample){0};
    *read = (VkCpuSampleRead){0};
    RcRegistryPosition position = vk_exec_resource_position();
    if (!vk_cpu_sample_candidate_locked(id) || !vk_exec_recording_fence() || !rc_registry_position_valid(position))
        return VK_TEXTURE_SAMPLE_FALLBACK;
    TexSlot *slot = &tslots[id];
    read->slot = id;
    read->position = position;
    read->registration = sinfo[id] >> 16;
    read->serial = slot->t.serial;
    read->address = (uintptr_t)slot->t.mem;
    read->size = slot->t.L.size;
    read->mapping = slot->cpu_sample_mapping;
    read->protection = mem_protection_serial();
    CpuSampleReason reason;
    RcRegistryResult registry_result = RC_REGISTRY_INVALID;
    TexKey key;
    make_key(&slot->t, &key);
    Tex *entry = nvn_hm_get(&by_key, &key);
    Tex *alias = nvn_hm_get(&by_addr, &key.addr);
    if ((alias && (alias != entry || alias->next_at)) || (entry &&
        (entry->pub.gpu_owned || entry->gpu_dirty || entry->material_writable || entry->superseded || entry->overwritten))) {
        reason = CPU_SAMPLE_ADDRESS_ALIAS;
        goto compatibility;
    }
    VkMemSpan span = {0};
    reason = cpu_sample_backing(read, &span);
    read->backing_buffer = span.buffer;
    read->backing_offset = span.offset;
    if (reason != CPU_SAMPLE_RAW_IMPORT) goto compatibility;
    if (!vk_exec_effects_read_allowed(read->address, read->size)) {
        reason = CPU_SAMPLE_SAME_OPERATION_WRITER;
        goto compatibility;
    }
    RcRegistry *registry = rc_registry_runtime();
    RcSourceRange range = {1, read->address, read->size};
    registry_result = rc_registry_source_acquire(registry, read->serial, range, &read->source);
    if (registry_result != RC_REGISTRY_OK) {
        reason = CPU_SAMPLE_REGISTRY_LEASE;
        goto compatibility;
    }

    if (!entry || entry->released || entry->retiring || entry->t.serial != read->serial) {
        if (vk_exec_turn_due()) goto deferred;
        cpu_sample_creating = 1;
        entry = entry_of(&slot->t);
        cpu_sample_creating = 0;
    }
    if (!entry || entry->pub.format != VK_FORMAT_BC4_UNORM_BLOCK)
        goto unavailable;

    TextureSourceObservation observation;
    cpu_sample_source_result = RC_REGISTRY_INVALID;
    cpu_sample_observing = 1;
    source_observe(entry, NULL, &observation);
    cpu_sample_observing = 0;
    registry_result = cpu_sample_source_result;
    const TextureSourceAuthority authority = entry->source_authority;
    uint8_t captured[CPU_SAMPLE_MAX_STORAGE];
    if (entry->source_blocked || !content_image_eligible(entry)) {
        reason = registry_result == RC_REGISTRY_BLOCKED ? CPU_SAMPLE_EARLIER_PRODUCER : CPU_SAMPLE_SOURCE_UNCERTAIN;
        goto compatibility;
    }
    if (!texture_source_stamp_valid(&observation.stamp)) {
        reason = CPU_SAMPLE_UNTRACKED;
        goto compatibility;
    }
    if (!cpu_sample_capture_block(read, &read->block, captured)) {
        reason = CPU_SAMPLE_CAPTURE_REFUSED;
        goto compatibility;
    }
    if (!cpu_sample_read_permitted(read, &authority.ordered)) {
        reason = CPU_SAMPLE_READ_STALE;
        goto compatibility;
    }

    TextureMaterial *material = entry->material;
    const MaterialSource *provider = material ? material->provider : NULL;
    if (!material || !provider || !material->ready || provider->size != read->size ||
        !rc_input_exact(&material->input) ||
        !mem_mapping_range_unchanged(read->address, read->size, provider->stamp.mapping) ||
        memcmp(provider->bytes, &read->block, sizeof read->block)) {
        if (vk_exec_turn_due()) goto deferred;
        content_source_discard(entry);
        if (!cpu_sample_upload(entry, read, &observation, captured, &authority)) goto unavailable;
        material = entry->material;
        read->material_path = 1;
    } else {
        registry_result = rc_registry_read_commit(registry, &authority.ordered, &material->input, &read->version);
        if (registry_result != RC_REGISTRY_OK) {
            reason = CPU_SAMPLE_READ_STALE;
            goto compatibility;
        }
        if (!material->resident.image) {
            if (vk_exec_turn_due()) goto deferred;
            // Reconstruct the already acquired version from its owned upload recipe.
            if (!content_restore(entry, material, NULL)) goto unavailable;
            read->material_path = 2;
        }
    }
    if (!entry->uploaded || entry->up_retry || !material->resident.instance || material->resident.image != entry->pub.image)
        goto unavailable;
    read->image = entry->pub.image;
    read->instance = material->resident.instance->value.id;
    read->upload = material->resident.instance->upload_sequence;
    if (!read->upload) goto unavailable;
    // The descriptor will be recorded before the final read check. The same batch owner retains its image across
    // replacement and rolls back on abandonment. Binding publication can reuse this exact recording ticket.
    touch(entry);
    slot->ce = entry;
    slot->cgen = agen[sinfo[id] & 0xffff];
    slot->cepoch = submit_epoch;
    slot->sample_owned = 1;
    slot->cheld = slot->cwant = 0;
    int has_view;
    slot_result_view(slot, entry, &slot->cview, &has_view);
    slot->chas_view = (uint8_t)has_view;
    sample_result(slot, sample);
    cpu_sample_reason(read, CPU_SAMPLE_RAW_IMPORT, RC_REGISTRY_OK);
    return VK_TEXTURE_SAMPLE_READY;

deferred:
    tex_deferred = 1;
    vk_cpu_sample_release_locked(read);
    return VK_TEXTURE_SAMPLE_DEFERRED;
unavailable:
    cpu_sample_reason(read, CPU_SAMPLE_UNAVAILABLE, registry_result);
    vk_cpu_sample_release_locked(read);
    return VK_TEXTURE_SAMPLE_UNAVAILABLE;
compatibility:
    cpu_sample_reason(read, reason, registry_result);
    vk_cpu_sample_release_locked(read);
    return VK_TEXTURE_SAMPLE_FALLBACK;
}

int vk_cpu_sample_recordable_locked(const VkCpuSampleRead *read) {
    uint64_t fence = vk_exec_recording_fence();
    if (!read->version.id || !read->view || read->position.scene != fence ||
        rc_registry_position_compare(read->position, vk_exec_resource_position())) return 0;
    TextureMaterialInstance *instance = content_use_image_find(read->image);
    TextureUseBatch *batch = texture_use_active(fence, 0);
    // The original source observation has already selected immutable bytes for this draw. The recording consumes
    // that exact image even if the guest later writes the address, remaps it or replaces the descriptor slot.
    return instance && instance->value.id == read->instance && instance->upload_sequence == read->upload &&
        rc_input_equal(&instance->material->input, &read->version.input) && batch && texture_use_find(batch->buckets, instance);
}
