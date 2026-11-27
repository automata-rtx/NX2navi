// One ordinary 2D BC4 UNORM texture has one physical eight-byte block at level zero.
enum { CPU_SAMPLE_BLOCK_BYTES = 8 };

static int cpu_sample_shape(const tex_t *t, const view_t *view) {
    const nvn_texdesc *d = &t->d;
    uint64_t address = (uintptr_t)t->mem;
    if (!t->serial || address % CPU_SAMPLE_BLOCK_BYTES || !tex_mirrored(t) ||
        !(t->pool_flags & (NVN_MEMORY_POOL_FLAGS_CPU_CACHED | NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED)) ||
        (t->pool_flags & (NVN_MEMORY_POOL_FLAGS_PHYSICAL | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) ||
        d->format != NVN_FORMAT_RGTC1_UNORM || d->target != NVN_TEXTURE_TARGET_2D ||
        d->width != 1 || d->height != 1 || d->depth > 1 || d->levels > 1 || d->samples > 1 ||
        t->L.layers != 1 || t->L.bpb != CPU_SAMPLE_BLOCK_BYTES ||
        t->L.size < CPU_SAMPLE_BLOCK_BYTES || t->L.size > 65536 ||
        address >= RT_ADDRESS_LIMIT || t->L.size > RT_ADDRESS_LIMIT - address) return 0;
    return !view || ((!view->set_format || view->format == NVN_FORMAT_RGTC1_UNORM) &&
        (!view->set_target || view->target == NVN_TEXTURE_TARGET_2D) &&
        (!view->set_levels || !view->base_level) && (!view->set_layers || !view->min_layer));
}

int vk_cpu_sample_candidate_locked(int id) {
    if (id < 0 || id >= ntslots || !tslots[id].used || tslots[id].finalized) return 0;
    const TexSlot *slot = &tslots[id];
    return slot->cpu_sample_mapping && cpu_sample_shape(&slot->t, slot->has_view ? &slot->v : NULL);
}

static int cpu_sample_backing(const VkCpuSampleRead *read, VkMemSpan *span) {
    if (!mem_mapping_range_unchanged(read->address, read->size, read->mapping) ||
        !mem_protection_range_unchanged(read->address, read->size, read->protection) ||
        !vk_mem_lookup(read->address, read->size, span) ||
        !vk_mem_cpu_visible_span(span, read->address, read->size)) return 0;
    // The raw import must still cover ordinary guest memory. Moved stacks, modules and pools requiring rebasing
    // or copying remain on the existing path. The mapping cutoff also covers changes during this query.
    RtMemoryInfo memory;
    return mem_query(read->address, &memory) == 0 && memory.state == 5 && (memory.perm & 1) &&
        read->address >= memory.base && read->address - memory.base < memory.size &&
        read->size <= memory.size - (read->address - memory.base) &&
        mem_mapping_range_unchanged(read->address, read->size, read->mapping);
}

static int cpu_sample_capture_block(const VkCpuSampleRead *read, uint64_t *block, uint8_t *full) {
    if (!mem_read_hold(read->address, read->size)) return 0;
    int current = mem_mapping_range_unchanged(read->address, read->size, read->mapping) &&
        mem_protection_range_unchanged(read->address, read->size, read->protection);
    if (current) {
        // The first block is at byte zero in both pitched and block-linear level zero. Capture the bytes used by
        // the sampler with one aligned load. A mapping hold permits CPU stores, so later readers recheck the block.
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

static int cpu_sample_upload(Tex *entry, VkCpuSampleRead *read, const TextureSourceObservation *observation) {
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
    TextureSourceAuthority authority = entry->source_authority;
    if (!cpu_sample_capture_block(read, &read->block, bytes) || !cpu_sample_read_permitted(read, &authority.ordered) ||
        (entry->uploaded && !entry->material && !entry->alloc)) goto discard;
    if (source_capture_next == UINT64_MAX) rt_fatal("vk: source capture identity exhausted");
    uint64_t id = ++source_capture_next;
    RcPreparedInput input = {id, id, 1, id, RC_PROVIDER_CAPTURE};
    RcRegistryReadVersion version;
    if (rc_registry_read_commit(rc_registry_runtime(), &authority.ordered, &input, &version) != RC_REGISTRY_OK)
        goto discard;
    // A legacy raw image may still have readers. Install a different allocation before writing. Already-versioned
    // images detach through upload's content_write_begin, which gives their old readers the same lifetime contract.
    if (entry->uploaded && !entry->material && !cpu_sample_replace_raw(entry)) goto discard;
    entry->source_copy = bytes;
    entry->source_copy_size = read->size;
    entry->source_copy_stamp = observation->stamp;
    entry->source_copy_authority = authority;
    entry->source_copy_version = version;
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
    TexKey key;
    make_key(&slot->t, &key);
    Tex *entry = nvn_hm_get(&by_key, &key);
    Tex *alias = nvn_hm_get(&by_addr, &key.addr);
    if ((alias && (alias != entry || alias->next_at)) || (entry &&
        (!content_image_eligible(entry) || entry->superseded || entry->overwritten)))
        return VK_TEXTURE_SAMPLE_FALLBACK;

    read->slot = id;
    read->registration = sinfo[id] >> 16;
    read->serial = slot->t.serial;
    read->address = key.addr;
    read->size = slot->t.L.size;
    read->mapping = slot->cpu_sample_mapping;
    read->protection = mem_protection_serial();
    VkMemSpan span;
    if (!cpu_sample_backing(read, &span) || !vk_exec_effects_read_allowed(read->address, read->size))
        goto compatibility;
    read->backing_buffer = span.buffer;
    read->backing_offset = span.offset;
    RcRegistry *registry = rc_registry_runtime();
    RcSourceRange range = {1, read->address, read->size};
    RcRegistryReadObservation permission;
    if (rc_registry_source_acquire(registry, read->serial, range, &read->source) != RC_REGISTRY_OK ||
        rc_registry_observe_at(registry, read->source.handle, submit_epoch, position, &permission) != RC_REGISTRY_OK ||
        !cpu_sample_capture_block(read, &read->block, NULL) || !cpu_sample_read_permitted(read, &permission))
        goto compatibility;

    if (!entry || entry->released || !entry->pub.image || entry->t.serial != read->serial) {
        if (vk_exec_turn_due()) goto deferred;
        cpu_sample_creating = 1;
        entry = entry_of(&slot->t);
        cpu_sample_creating = 0;
    }
    if (!entry || !content_image_eligible(entry) || !entry->pub.image || entry->pub.format != VK_FORMAT_BC4_UNORM_BLOCK)
        goto unavailable;

    TextureMaterial *material = entry->material;
    const MaterialSource *provider = material ? material->provider : NULL;
    if (!entry->uploaded || entry->up_retry || !material || !provider || !material->ready ||
        material->resident.image != entry->pub.image || !rc_input_exact(&material->input) ||
        !mem_mapping_range_unchanged(read->address, read->size, provider->stamp.mapping) ||
        memcmp(provider->bytes, &read->block, sizeof read->block)) {
        if (vk_exec_turn_due()) goto deferred;
        TextureSourceObservation observation;
        source_observe(entry, NULL, &observation);
        if (entry->source_blocked || !texture_source_stamp_valid(&observation.stamp)) goto compatibility;
        content_source_discard(entry);
        if (!cpu_sample_upload(entry, read, &observation)) goto unavailable;
        material = entry->material;
    }
    if (!cpu_sample_read_permitted(read, &permission) ||
        rc_registry_read_commit(registry, &permission, &material->input, &read->version) != RC_REGISTRY_OK)
        goto unavailable;
    read->image = entry->pub.image;
    read->instance = material->resident.instance->value.id;
    read->upload = material->resident.instance->upload_sequence;
    if (!read->upload) goto unavailable;
    // The descriptor will be recorded before the final read check. The same batch owner retains its image across
    // replacement and rolls back on abandonment. Binding publication can reuse this exact recording ticket.
    touch(entry);
    content_use(entry);
    slot->ce = entry;
    slot->cgen = agen[sinfo[id] & 0xffff];
    slot->cepoch = submit_epoch;
    slot->sample_owned = 1;
    slot->cheld = slot->cwant = 0;
    int has_view;
    slot_result_view(slot, entry, &slot->cview, &has_view);
    slot->chas_view = (uint8_t)has_view;
    sample_result(slot, sample);
    return VK_TEXTURE_SAMPLE_READY;

deferred:
    tex_deferred = 1;
    vk_cpu_sample_release_locked(read);
    return VK_TEXTURE_SAMPLE_DEFERRED;
unavailable:
    vk_cpu_sample_release_locked(read);
    return VK_TEXTURE_SAMPLE_UNAVAILABLE;
compatibility:
    vk_cpu_sample_release_locked(read);
    return VK_TEXTURE_SAMPLE_FALLBACK;
}

int vk_cpu_sample_current_locked(const VkCpuSampleRead *read) {
    uint64_t fence = vk_exec_recording_fence();
    if (!read->version.id || !read->view || !fence || !vk_cpu_sample_candidate_locked(read->slot)) return 0;
    const TexSlot *slot = &tslots[read->slot];
    if (sinfo[read->slot] >> 16 != read->registration || slot->t.serial != read->serial ||
        slot->cpu_sample_mapping != read->mapping) return 0;
    TextureMaterialInstance *instance = content_use_image_find(read->image);
    TextureUseBatch *batch = texture_use_active(fence, 0);
    if (!instance || instance->value.id != read->instance || instance->upload_sequence != read->upload ||
        !rc_input_equal(&instance->material->input, &read->version.input) ||
        !batch || !texture_use_find(batch->buckets, instance)) return 0;
    VkMemSpan span;
    uint64_t block;
    return cpu_sample_backing(read, &span) && span.buffer == read->backing_buffer && span.offset == read->backing_offset &&
        cpu_sample_capture_block(read, &block, NULL) && block == read->block &&
        cpu_sample_read_permitted(read, &read->version.origin);
}
