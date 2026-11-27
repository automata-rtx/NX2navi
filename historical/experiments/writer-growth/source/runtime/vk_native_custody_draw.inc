static int native_dispatch_binding(const VkPipeBinding *binding, uint32_t opcode) {
    const GfxShaderRes *resource = binding->res;
    if (!resource || binding->stage != GFX_STAGE_CS || resource->type != 3 ||
        resource->pool || (binding->count && binding->count != 1)) return 0;
    if (opcode == OP_DISPATCH_IND)
        return binding->kind == GFX_RES_IMG && binding->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE &&
            (resource->flags & 4) && resource->slot >= 0 && resource->slot < 32;
    return binding->kind == GFX_RES_TEX && resource->exact &&
        (binding->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
         binding->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) && resource->slot >= 0 && resource->slot < 128;
}

static void native_content_refused(const VkExec *ex, uint32_t opcode, VkNativeEffectResult status) {
    if (!rt_knob("NATIVE_CUSTODY_LOG", "0")) return;
    static const char *const reasons[] = {"ready", "unsealed-prefix", "topology-changed", "unbounded-output",
                                         "canonical-overlap", "no-exact-writer"};
    static uint64_t seen[2][sizeof reasons / sizeof reasons[0]];
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), window = frame / 600 + 1;
    uint64_t *bucket = &seen[opcode == OP_DISPATCH_IND][status];
    uint64_t old = __atomic_load_n(bucket, __ATOMIC_RELAXED);
    do {
        if ((old >> 2) > window || ((old >> 2) == window && (old & 3) >= 2)) return;
    } while (!__atomic_compare_exchange_n(bucket, &old, (old >> 2) == window ? old + 1 : (window << 2) | 1, 1,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    const RcRegistryPosition read = vk_exec_resource_position();
    rt_log("resource-core native-content qualification result=%s frame=%llu program=%llu opcode=%u scene=%llu ordinal=%llu",
           reasons[status], (unsigned long long)frame, (unsigned long long)ex->prog->serial, opcode,
           (unsigned long long)read.scene, (unsigned long long)read.ordinal);
}

static int native_content_bind(VkExec *ex, const VkPipeBinding *binding, uint64_t handle, uint32_t descriptor,
                               VkDescriptorImageInfo *packed) {
    VkNativeImageFact source;
    view_t view;
    int has_view;
    VkNativeEffectResult status;
    if (!vk_texture_native_content_select_locked(NVN_HANDLE_TEX(handle), vk_exec_resource_position(), ex->fence,
                                                 &source, &view, &has_view, &status)) {
        native_content_refused(ex, OP_DISPATCH, status);
        return 0;
    }
    const GfxShaderRes *resource = binding->res;
    VkImageView native = get_view(ex, &source.content_image, &view, has_view, resource->type, 0);
    if (!native) return 0;
    VkSampler sampler = resource->separate ? VK_NULL_HANDLE : vk_sampler_by_id_locked((int)(handle >> 20 & 0xfff));
    if (!resource->separate && !sampler) sampler = Z.samp;
    *packed = (VkDescriptorImageInfo){sampler, native, VK_IMAGE_LAYOUT_GENERAL};
    ex->dc->bind_images[descriptor] = source.content_image.image;
    ex->dc->native_selected[descriptor] = source.generation;
    return 1;
}

static void native_dispatch_qualification(const VkExec *ex, RcRegistryPosition at, uint32_t opcode,
                                          const NativeDispatchImage *use, const VkNativeMappingQualification *qualification) {
    if (!qualification->owner || qualification->result == VK_NATIVE_MAP_OK || !rt_knob("NATIVE_CUSTODY_LOG", "0")) return;
    static const char *const names[VK_NATIVE_MAP_RESULTS] = {
        [VK_NATIVE_MAP_FLAGS] = "original-pool-flags", [VK_NATIVE_MAP_TEXTURE] = "original-texture",
        [VK_NATIVE_MAP_WINDOW] = "pool-window-or-handle", [VK_NATIVE_MAP_SERIAL] = "original-serial-before-window",
        [VK_NATIVE_MAP_OFFSET] = "virtual-offset", [VK_NATIVE_MAP_HOLE] = "unmapped-or-untracked-provider",
        [VK_NATIVE_MAP_SPAN] = "spans-mapping-incarnations", [VK_NATIVE_MAP_PHYSICAL] = "physical-provider",
        [VK_NATIVE_MAP_PRIVATE] = "native-placement-unqualified", [VK_NATIVE_MAP_CHANGED] = "native-placement-mapping-changed",
    };
    static uint64_t seen[2][VK_NATIVE_MAP_RESULTS];
    const int write = opcode == OP_DISPATCH_IND;
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), window = frame / 600 + 1;
    uint64_t *bucket = &seen[write][qualification->result];
    uint64_t old = __atomic_load_n(bucket, __ATOMIC_RELAXED);
    do {
        if ((old >> 2) > window || ((old >> 2) == window && (old & 3) >= 2)) return;
    } while (!__atomic_compare_exchange_n(bucket, &old, (old >> 2) == window ? old + 1 : (window << 2) | 1, 1,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    rt_log("resource-core native-placement qualification result=%s role=%s frame=%llu program=%llu opcode=%u "
           "scene=%llu ordinal=%llu fence=%llu slot=%u native_owner=%llu image=%#llx view=%#llx "
           "original_pool=%#llx original_flags=%#x serial=%llu guest=%#llx virtual_offset=%#llx guest_bytes=%#llx",
           names[qualification->result], write ? "storage-write" : "sample-read", (unsigned long long)frame,
           (unsigned long long)ex->prog->serial, opcode, (unsigned long long)at.scene, (unsigned long long)at.ordinal,
           (unsigned long long)ex->fence, use->slot, (unsigned long long)qualification->owner,
           (unsigned long long)(uintptr_t)use->image, (unsigned long long)(uintptr_t)use->view,
           (unsigned long long)(uintptr_t)qualification->pool, qualification->flags, (unsigned long long)qualification->serial,
           (unsigned long long)qualification->address, (unsigned long long)qualification->offset,
           (unsigned long long)qualification->size);
}

static void native_dispatch_capture(VkExec *ex, const VkPipeInfo *info, const VkDescSlot *slots, uint32_t opcode) {
    RcRegistryPosition position = vk_exec_resource_position();
    if (!rc_registry_position_valid(position) || info->bind_point != VK_PIPELINE_BIND_POINT_COMPUTE) return;
    DrawCtx *cx = ex->dc;
    int write = opcode == OP_DISPATCH_IND;
    VkFormat format = write ? VK_FORMAT_R32_UINT : VK_FORMAT_R8G8B8A8_UNORM;
    int locked = 0;
    for (uint32_t i = 0, at = 0; i < info->n_bindings; ++i) {
        const VkPipeBinding *binding = &info->bindings[i];
        uint32_t descriptor = at;
        at += binding->count ? binding->count : 1;
        if (!native_dispatch_binding(binding, opcode)) continue;
        VkImage image = cx->bind_images[descriptor];
        const VkDescriptorImageInfo *actual = &slots[descriptor].image;
        if (!image || !actual->imageView || actual->imageLayout != VK_IMAGE_LAYOUT_GENERAL) continue;
        if (write) {
            unsigned j = 0;
            while (j < cx->n_storage_writes && cx->storage_writes[j].image != image) ++j;
            if (j == cx->n_storage_writes) continue;
        }
        if (!locked) {
            vk_texture_lock();
            locked = 1;
        }
        // Match the actual packet's view and image. This observes no source state and does not resolve the slot again.
        const ViewNode *view = views_by_image.klen ? nvn_hm_get(&views_by_image, &image) : NULL;
        while (view && view->view != actual->imageView) view = view->next;
        if (!view || view->k.format != format || view->k.type != VK_IMAGE_VIEW_TYPE_2D ||
            view->k.aspect != VK_IMAGE_ASPECT_COLOR_BIT || view->k.level0 || view->k.levels != 1 ||
            view->k.layer0 || view->k.layers != 1) continue;
        uint32_t slot = binding->res->slot;
        uint64_t handle = write ? ex->img[NVN_STAGE_CS][slot] : ex->tex[NVN_STAGE_CS][slot];
        if (!handle) continue;
        NativeDispatchImage use = {.image = image, .view = view->view, .slot = slot,
                                   .binding = binding->binding, .set = binding->set, .format = format,
                                   .selected_content = write ? 0 : cx->native_selected[descriptor]};
        if (write) {
            const EffectImageCapture *declared = effect_image_capture(binding->res, handle);
            if (declared && declared->written && declared->image.image == image && declared->descriptor.imageView == actual->imageView)
                use.content_recipe = &declared->image;
        }
        VkNativeMappingQualification qualification = {0};
        use.owner = vk_texture_native_use_locked(NVN_HANDLE_TEX(handle), image, &use.registration,
                                                 &use.serial, &use.batch, &qualification);
        native_dispatch_qualification(ex, position, opcode, &use, &qualification);
        if (!use.owner) continue;
        // The recording hold survives even when diagnostic capacity cannot retain every issue receipt.
        if (cx->n_custody < sizeof cx->custody / sizeof cx->custody[0]) cx->custody[cx->n_custody++] = use;
    }
    if (locked) vk_texture_unlock();
}

static int native_content_publish(VkExec *ex, const NativeDispatchImage *use, const VkNativeImageFact *fact,
                                  const VkNativeImageIssue *issue) {
    if (!fact->placement.original.interval.mapping) return 0;
    VkNativeEffectResult status = VK_NATIVE_EFFECT_NO_EXACT_WRITER;
    if (use->content_recipe && fact->producer_clear.batch == issue->batch) {
        RcSourceRange target = fact->placement.original.interval.range;
        RcRegistryPosition seed = fact->producer_clear.position, output = issue->position;
        seed.ordinal |= 1;
        output.ordinal |= 1;
        VkNativeEffectSet argument = {.topology = vk_native_effect_topology()};
        vk_native_effect_note(&argument, ex->dc->native_indirect, sizeof(VkDispatchIndirectCommand), VK_NULL_HANDLE, 0);
        status = argument.unknown ? VK_NATIVE_EFFECT_UNKNOWN : VK_NATIVE_EFFECT_READY;
        for (uint32_t i = 0; status == VK_NATIVE_EFFECT_READY && i < argument.count; ++i)
            if (rc_range_overlap(target, argument.extents[i].range)) status = VK_NATIVE_EFFECT_CONFLICT;
        if (status == VK_NATIVE_EFFECT_READY)
            status = vk_native_effect_check(target, seed, output, output, use->image, use->slot + 1);
    }
    if (status != VK_NATIVE_EFFECT_READY) {
        native_content_refused(ex, OP_DISPATCH_IND, status);
        return 0;
    }
    return vk_native_image_publish_content(use->owner, issue, use->content_recipe, use->serial, use->slot + 1);
}

static const char *native_init_name(VkNativeImageInit init) {
    switch (init) {
    case VK_NATIVE_INIT_ZERO_CLEAR: return "zero-clear";
    case VK_NATIVE_INIT_BUFFER_COPY: return "buffer-copy-recorded";
    case VK_NATIVE_INIT_IMAGE_COPY: return "image-copy-destination-only";
    default: return "unknown";
    }
}

static int native_dispatch_report(unsigned role, uint64_t frame) {
    static uint64_t reported[2];
    uint64_t window = frame / 120 + 1;
    uint64_t count = __atomic_load_n(&reported[role], __ATOMIC_RELAXED);
    for (;;) {
        if ((count >> 8) > window || ((count >> 8) == window && (count & 255) >= 16)) return 0;
        uint64_t next = (count >> 8) == window ? count + 1 : (window << 8) | 1;
        if (__atomic_compare_exchange_n(&reported[role], &count, next, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return 1;
    }
}

static void native_dispatch_issued(VkExec *ex, uint32_t opcode) {
    DrawCtx *cx = ex->dc;
    int write = opcode == OP_DISPATCH_IND;
    RcRegistryPosition at = vk_exec_resource_position();
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < cx->n_custody; ++i) {
        const NativeDispatchImage *use = &cx->custody[i];
        VkNativeImageIssue issue = {.position = at, .fence = ex->fence, .batch = use->batch,
                                    .program = ex->prog->serial, .view = use->view, .binding = use->binding};
        VkNativeImageFact fact;
        if (!vk_native_image_fact(use->owner, &fact, write ? &issue : NULL))
            rt_fatal("vk: recording lost its native descriptor owner");
        // A recording can be abandoned and its timeline value reused. Only this exact active batch permits
        // an intra-recording producer deduction. Generic intervening effects remain compatibility decisions.
        VkNativeImageIssue producer = fact.producer;
        if (producer.batch != use->batch || producer.fence != ex->fence ||
            rc_registry_position_compare(producer.position, at) >= 0 ||
            rc_registry_position_compare(producer.position, fact.last_effect) != 0)
            producer = (VkNativeImageIssue){0};
        int new_content = write ? native_content_publish(ex, use, &fact, &issue) :
            use->selected_content && use->selected_content == fact.generation && producer.batch;
        if (!rt_knob("NATIVE_CUSTODY_LOG", "0") || !native_dispatch_report(write, frame)) continue;
        if (new_content) {
            const VkNativeImageIssue source = write ? issue : producer;
            rt_log("resource-core native-content issued strategy=retained-native role=%s frame=%llu program=%llu opcode=%u "
                   "scene=%llu ordinal=%llu batch=%llu native_owner=%llu image=%#llx view=%#llx mapping=%llu backing=%llu "
                   "seed_scene=%llu seed_ordinal=%llu writer_scene=%llu writer_ordinal=%llu",
                   write ? "storage-write" : "sample-read", (unsigned long long)frame, (unsigned long long)issue.program, opcode,
                   (unsigned long long)at.scene, (unsigned long long)at.ordinal, (unsigned long long)use->batch,
                   (unsigned long long)fact.generation, (unsigned long long)(uintptr_t)use->image,
                   (unsigned long long)(uintptr_t)use->view, (unsigned long long)fact.placement.original.interval.mapping,
                   (unsigned long long)fact.placement.original.interval.range.backing,
                   (unsigned long long)fact.producer_clear.position.scene, (unsigned long long)fact.producer_clear.position.ordinal,
                   (unsigned long long)source.position.scene, (unsigned long long)source.position.ordinal);
        }
        rt_log("resource-core native-custody issued role=%s frame=%llu program=%llu opcode=%u scene=%llu ordinal=%llu "
               "fence=%llu batch=%llu set=%u binding=%u slot=%u registration=%llu serial=%llu native_owner=%llu "
               "image=%#llx view=%#llx format=%u init=%s init_scene=%llu init_ordinal=%llu init_fence=%llu init_upload=%llu "
               "prior_effect_scene=%llu prior_effect_ordinal=%llu producer_program=%llu producer_scene=%llu "
               "producer_ordinal=%llu producer_fence=%llu producer_view=%#llx",
               write ? "storage-write" : "sample-read", (unsigned long long)frame,
               (unsigned long long)issue.program, opcode, (unsigned long long)at.scene, (unsigned long long)at.ordinal,
               (unsigned long long)ex->fence, (unsigned long long)use->batch, use->set, use->binding, use->slot,
               (unsigned long long)use->registration, (unsigned long long)use->serial,
               (unsigned long long)fact.generation, (unsigned long long)(uintptr_t)use->image,
               (unsigned long long)(uintptr_t)use->view, use->format, native_init_name(fact.init),
               (unsigned long long)fact.init_position.scene, (unsigned long long)fact.init_position.ordinal,
               (unsigned long long)fact.init_fence, (unsigned long long)fact.init_upload,
               (unsigned long long)fact.last_effect.scene, (unsigned long long)fact.last_effect.ordinal,
               (unsigned long long)producer.program, (unsigned long long)producer.position.scene,
               (unsigned long long)producer.position.ordinal, (unsigned long long)producer.fence,
               (unsigned long long)(uintptr_t)producer.view);
        const VkNativePlacement *placement = &fact.placement;
        const VkNativeMapping *mapping = &placement->original;
        if (!mapping->interval.mapping) continue;
        VkNativeImageIssue clear = write || producer.batch ? fact.producer_clear : (VkNativeImageIssue){0};
        rt_log("resource-core native-placement issued role=%s frame=%llu program=%llu scene=%llu ordinal=%llu "
               "fence=%llu batch=%llu native_owner=%llu image=%#llx view=%#llx format=%u serial=%llu serial_cut=%llu "
               "window=%llu mapping=%llu backing=%llu virtual_pool=%#llx physical_pool=%#llx virtual_flags=%#x "
               "physical_flags=%#x guest=%#llx virtual_offset=%#llx backing_offset=%#llx guest_bytes=%#llx "
               "backing_memory=%#llx backing_base=%#llx backing_size=%#llx native_memory=%#llx native_offset=%#llx "
               "native_bytes=%#llx native_alignment=%#llx clear_opcode=%u clear_scene=%llu clear_ordinal=%llu clear_batch=%llu",
               write ? "storage-write" : "sample-read", (unsigned long long)frame,
               (unsigned long long)issue.program, (unsigned long long)at.scene, (unsigned long long)at.ordinal,
               (unsigned long long)ex->fence, (unsigned long long)use->batch, (unsigned long long)fact.generation,
               (unsigned long long)(uintptr_t)use->image, (unsigned long long)(uintptr_t)use->view, use->format,
               (unsigned long long)use->serial, (unsigned long long)mapping->texture_serial_cut,
               (unsigned long long)mapping->window, (unsigned long long)mapping->interval.mapping,
               (unsigned long long)mapping->interval.range.backing, (unsigned long long)(uintptr_t)mapping->virtual_pool,
               (unsigned long long)(uintptr_t)mapping->physical_pool, mapping->virtual_flags, mapping->physical_flags,
               (unsigned long long)mapping->interval.address, (unsigned long long)mapping->virtual_offset,
               (unsigned long long)mapping->interval.range.offset, (unsigned long long)mapping->interval.range.size,
               (unsigned long long)(uintptr_t)mapping->pool_memory, (unsigned long long)mapping->pool_offset,
               (unsigned long long)mapping->pool_size, (unsigned long long)(uintptr_t)placement->memory,
               (unsigned long long)placement->offset, (unsigned long long)placement->size,
               (unsigned long long)placement->alignment, clear.batch ? OP_CLEAR_TEX : 0,
               (unsigned long long)clear.position.scene, (unsigned long long)clear.position.ordinal,
               (unsigned long long)clear.batch);
    }
    cx->n_custody = 0;
}
