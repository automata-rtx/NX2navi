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

static int flat3d_usable(const TextureFlat3D *copy, RcRegistryPosition position) {
    RcRegistryGraphicsStamp handed;
    int status = vk_texture_effect_part_status(copy->part, &handed);
    if (status > 0) return !rc_registry_position_compare(copy->position, position) ||
        rc_registry_position_compare(copy->position, position) < 0;
    if (status < 0) return 0;
    return __atomic_load_n(&copy->part->handover, __ATOMIC_ACQUIRE) == TEXTURE_BATCH_RECORDING &&
        copy->command == vk_exec_recording_command() && copy->position.scene == position.scene &&
        rc_registry_position_compare(copy->position, position) <= 0;
}

static int flat3d_adopt(Tex *source, TextureFlat3D *copy, const VkImageCreateInfo *ci) {
    uint64_t fence = vk_exec_recording_fence(), command = vk_exec_recording_command();
    if (!fence || !command) return 0;
    TextureUseBatch *batch = texture_use_active(fence, 1);
    copy->part = effect_part_ref_locked(batch);
    if (!copy->part) return 0;
    copy->command = command;
    copy->source_owner = volume_retain_source_locked(source, batch);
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
    TextureMaterialInstance *instance = material->resident.instance;
    content_use_image_add(instance);
    texture_batch_insert(batch, instance, NULL);
    return 1;
}

static int flat3d_release_owner(TextureFlat3D *copy) {
    effect_part_unref(copy->part);
    if (!copy->material) return 0;
    if (texture_material_release(copy->material, 1)) content_retire(copy->material);
    return 1;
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
