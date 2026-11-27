// These owners describe selected images. The range registry still decides which source may be read.
static Tex *volume_image_entry(const VkTexImage *image) {
    Tex *entry = nvn_hm_get(&by_addr, &image->addr);
    while (entry && (entry->pub.image != image->image || entry->pub.gone)) entry = entry->next_at;
    return entry;
}

static uint64_t volume_retain_source_locked(Tex *entry, TextureUseBatch *batch) {
    if (entry->material && entry->material->ready && entry->material->resident.instance) {
        TextureMaterialInstance *instance = entry->material->resident.instance;
        texture_batch_insert(batch, instance, NULL);
        return instance->value.id;
    }
    VkNativeImageHold *hold = vk_native_image_acquire(entry->pub.image);
    if (!hold && entry->alloc && !entry->bound_to && !entry->pub.bound)
        hold = vk_native_image_acquire_owned(entry->pub.image);
    if (!hold) return 0;
    VkNativeImageFact fact;
    if (!vk_native_image_fact(hold, &fact, NULL)) rt_fatal("vk: missing selected volume image owner");
    texture_batch_adopt_native(batch, hold);
    return fact.generation;
}

// A later CPU refresh must replace a still-pending copy's original image. Adopting the prepared image
// gives subsequent uploads the ordinary material copy-on-write rule without recapturing its guest bytes.
static int flat3d_freeze_cpu_source(Tex *source) {
    if (source->material || !from_storage(source) || source->pub.gpu_owned) return 1;
    if (!source->uploaded || source->up_retry || !source->alloc || source->bound_to || source->pub.bound) return -1;
    TextureMaterial *material = malloc(sizeof *material);
    if (!material || !texture_material_init(material, &material_ledger, source->pub.image, source->alloc,
                                             &source->ik, source->bytes, !source->released)) {
        free(material);
        return 0;
    }
    if (source->released) rel_bytes -= source->bytes;
    texture_material_set_upload(material, vk_upload_dependency());
    texture_material_require(rc_lifetime_recovery_set(&material->lifetime, material->lifetime.id,
                                                      RC_LIFETIME_RECOVERY_NONE));
    material->ready = 1;
    content_associate(source, material);
    source->alloc = NULL;
    source->bytes = 0;
    content_use_image_add(material->resident.instance);
    return 1;
}

static TextureFlat3D *flat3d_resident_head, *flat3d_resident_cursor;
static uint64_t flat3d_resident_count;

static int flat3d_usable(const TextureFlat3D *copy, RcRegistryPosition position) {
    RcRegistryGraphicsStamp handed;
    int status = vk_texture_effect_part_status(copy->part, &handed);
    if (status > 0) return rc_registry_position_compare(copy->position, position) <= 0;
    if (status < 0) return 0;
    return __atomic_load_n(&copy->part->handover, __ATOMIC_ACQUIRE) == TEXTURE_BATCH_RECORDING &&
        copy->command == vk_exec_recording_command() && copy->position.scene == position.scene &&
        rc_registry_position_compare(copy->position, position) <= 0;
}

static int flat3d_adopt(Tex *source, TextureFlat3D *copy, const VkImageCreateInfo *ci) {
    uint64_t fence = vk_exec_recording_fence(), command = vk_exec_recording_command();
    if (!fence || !command) return 0;
    int frozen_source = flat3d_freeze_cpu_source(source);
    if (!frozen_source) return 0;
    TextureUseBatch *batch = texture_use_active(fence, 1);
    copy->part = effect_part_ref_locked(batch);
    if (!copy->part) return 0;
    copy->command = command;
    copy->source_owner = frozen_source > 0 ? volume_retain_source_locked(source, batch) : 0;
    copy->source_serial = source->t.serial;
    // A source lacking a common owner still has the old compatibility command lifetime. Its child must not
    // be given shared provenance, but actual command disposition still governs whether it can be reused.
    if (!copy->source_owner) return 1;
    VmaAllocationInfo allocation;
    vmaGetAllocationInfo(vk_ctx()->vma, copy->allocation, &allocation);
    ImgKey key = {.flags = ci->flags, .type = ci->imageType, .format = ci->format,
        .w = ci->extent.width, .h = ci->extent.height, .d = ci->extent.depth, .levels = ci->mipLevels,
        .layers = ci->arrayLayers, .samples = ci->samples, .usage = ci->usage};
    TextureMaterial *material = malloc(sizeof *material);
    if (!material || !texture_material_init(material, &material_ledger, copy->image.image, copy->allocation,
                                             &key, allocation.size, 1)) {
        free(material);
        effect_part_unref(copy->part);
        copy->part = NULL;
        return 0;
    }
    texture_material_require(rc_lifetime_recovery_set(&material->lifetime, material->lifetime.id,
                                                      RC_LIFETIME_RECOVERY_NONE));
    material->ready = 1;
    copy->material = material;
    copy->allocation = NULL;
    copy->entry = source;
    copy->resident_next = flat3d_resident_head;
    if (flat3d_resident_head) flat3d_resident_head->resident_prev = copy;
    flat3d_resident_head = copy;
    flat3d_resident_count++;
    texture_material_note_use(material, fence, submit_epoch);
    TextureMaterialInstance *instance = material->resident.instance;
    content_use_image_add(instance);
    texture_batch_insert(batch, instance, NULL);
    return 1;
}

static int flat3d_release_owner(TextureFlat3D *copy) {
    effect_part_unref(copy->part);
    if (!copy->material) return 0;
    if (flat3d_resident_cursor == copy) flat3d_resident_cursor = copy->resident_next;
    if (copy->resident_prev) copy->resident_prev->resident_next = copy->resident_next;
    else flat3d_resident_head = copy->resident_next;
    if (copy->resident_next) copy->resident_next->resident_prev = copy->resident_prev;
    flat3d_resident_count--;
    if (texture_material_release(copy->material, 1)) content_retire(copy->material);
    return 1;
}

static uint64_t flat3d_reclaim(uint64_t wanted) {
    uint64_t freed = 0, visits = flat3d_resident_count;
    if (visits > MATERIAL_RECLAIM_SCAN) visits = MATERIAL_RECLAIM_SCAN;
    while (visits-- && freed < wanted) {
        TextureFlat3D *copy = flat3d_resident_cursor ? flat3d_resident_cursor : flat3d_resident_head;
        if (!copy) break;
        flat3d_resident_cursor = copy->resident_next;
        TextureMaterial *material = copy->material;
        RcRegistryGraphicsStamp stamp;
        if (material->resident.last_use_epoch == submit_epoch || material->resident.instance->use_head ||
            vk_texture_effect_part_status(copy->part, &stamp) == 0) continue;
        // Exact readers already hold their instances. Future operations must resolve and copy their own source.
        Tex *source = copy->entry;
        TextureFlat3D **link = &source->flat3d;
        while (*link && *link != copy) link = &(*link)->next;
        assert(*link == copy);
        *link = copy->next;
        material->reclaim = 1;
        freed += material->resident.bytes;
        flat3d_retire(copy);
        tex_gen_bump(source->key.addr);
    }
    return freed;
}

VkTextureVolumeOrigin vk_texture_volume_bind_locked(const VkTexImage *source, const VkTexImage *selected,
                                                    uint32_t layer, int retain) {
    VkTextureVolumeOrigin origin = {.layer = layer, .mirrored = source->mirrored, .gpu_owned = source->gpu_owned,
                                    .bound = source->bound};
    Tex *entry = volume_image_entry(source);
    if (!entry) return origin;
    origin.serial = entry->t.serial;
    origin.writer = entry->wr_fence;
    origin.revision = entry->content_revision;
    origin.nvn_format = entry->t.d.format;
    origin.bytes = entry->t.L.size;
    if (selected->image != source->image) {
        for (const TextureFlat3D *copy = entry->flat3d; copy; copy = copy->next) {
            if (copy->layer != layer || copy->image.image != selected->image || !copy->material) continue;
            origin.kind = VK_VOLUME_DERIVED;
            origin.owner = copy->material->resident.instance->value.id;
            origin.input = copy->source_owner;
            origin.produced = copy->position;
            break;
        }
    } else if (entry->material && entry->material->ready && entry->material->resident.instance &&
               rc_input_exact(&entry->material->input) && entry->material->provider && !entry->pub.gpu_owned) {
        origin.kind = VK_VOLUME_CPU;
        origin.owner = entry->material->resident.instance->value.id;
        origin.input = entry->material->input.payload;
    } else if (retain && (entry->content_revision || entry->pub.gpu_owned) &&
               vk_exec_recording_fence() && vk_exec_recording_command()) {
        TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(), 1);
        origin.owner = volume_retain_source_locked(entry, batch);
        if (origin.owner) origin.kind = VK_VOLUME_NATIVE;
    }
    return origin;
}
