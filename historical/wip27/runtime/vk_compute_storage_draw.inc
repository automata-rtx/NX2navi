static int compute_storage_type(uint16_t type) {
    const VkImageViewType view = res_view_type(type);
    return !(type & 0x200) && (view == VK_IMAGE_VIEW_TYPE_2D || view == VK_IMAGE_VIEW_TYPE_3D);
}

static int compute_storage_input(const VkPipeBinding *b) {
    const GfxShaderRes *r = b->res;
    if (!r || r->pool || !compute_storage_type(r->type) ||
        b->stage != GFX_STAGE_CS || b->count > 1 || r->slot < 0) return 0;
    if (b->kind == GFX_RES_IMG)
        return b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE && !(r->flags & 4) && r->slot < 32;
    return b->kind == GFX_RES_TEX && r->slot < 128 &&
        (b->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
}

static const ViewNode *compute_storage_view(VkImage image, VkImageView selected) {
    const ViewNode *view = views_by_image.klen ? nvn_hm_get(&views_by_image, &image) : NULL;
    while (view && view->view != selected) view = view->next;
    return view && (view->k.type == VK_IMAGE_VIEW_TYPE_2D || view->k.type == VK_IMAGE_VIEW_TYPE_3D) &&
        view->k.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
        !view->k.level0 && view->k.levels == 1 && !view->k.layer0 && view->k.layers == 1 ? view : NULL;
}

// The ordinary descriptor resolver supplies the selected image and view, including for prepared descriptors.
static void compute_storage_retain_reads(VkExec *ex, const VkPipeInfo *info, const VkDescSlot *slots, uint32_t count) {
    DrawCtx *cx = ex->dc;
    if (!cx->original_direct_compute || info->pool || ex->in_pass ||
        ex->tonemap_extent.width || vk_dlaa_swap_img || !effect_current) return;
    const RcRegistryPosition read = vk_exec_resource_position();
    for (uint32_t i = 0, index = 0; i < info->n_bindings; ++i) {
        const VkPipeBinding *b = &info->bindings[i];
        const uint32_t at = index;
        index += b->count ? b->count : 1;
        const uint32_t take = cx->compute_read_count;
        if (at >= count || take == sizeof cx->compute_reads / sizeof cx->compute_reads[0] ||
            !compute_storage_input(b)) continue;
        const uint64_t handle = b->kind == GFX_RES_IMG ? ex->img[NVN_STAGE_CS][b->res->slot] :
                                                       ex->tex[NVN_STAGE_CS][b->res->slot];
        const VkImage image = cx->bind_images[at];
        const VkDescriptorImageInfo *descriptor = &slots[at].image;
        if (!handle || !image || !descriptor->imageView || descriptor->imageLayout != VK_IMAGE_LAYOUT_GENERAL) continue;
        int overlaps = 0;
        for (uint32_t j = 0; !overlaps && j < effect_current->image_count; ++j) {
            const EffectImageCapture *write = &effect_current->images[j];
            if (write->written && write->image.image)
                overlaps = write->image.image == image || vk_native_placed_overlap(write->image.image,image);
        }
        if (overlaps) continue;
        VkComputeStorageRead *held = &cx->compute_reads[take];
        vk_texture_lock();
        const ViewNode *view = compute_storage_view(image, descriptor->imageView);
        const int retained = view && vk_texture_compute_storage_read_selected_locked(NVN_HANDLE_TEX(handle), image,
            view->k.format, view->k.type, read, ex->fence, held);
        vk_texture_unlock();
        if (!retained) continue;
        cx->compute_read_view[take] = descriptor->imageView;
        cx->compute_read_set[take] = b->set;
        cx->compute_read_binding[take] = b->binding;
        cx->compute_read_kind[take] = b->type;
        cx->compute_read_count++;
    }
}

static void compute_storage_prepare_outputs(VkExec *ex, const VkPipeInfo *info, const VkDescSlot *slots) {
    DrawCtx *cx = ex->dc;
    if (!cx->original_direct_compute || info->pool || ex->tonemap_extent.width || vk_dlaa_swap_img) return;
    uint32_t count = 0;
    for (uint32_t i = 0; i < info->n_bindings; ++i)
        count += info->bindings[i].count ? info->bindings[i].count : 1;
    for (uint32_t i = 0, index = 0; i < info->n_bindings; ++i) {
        const VkPipeBinding *b = &info->bindings[i];
        const uint32_t at = index;
        index += b->count ? b->count : 1;
        const GfxShaderRes *r = b->res;
        if (!r || b->stage != GFX_STAGE_CS || r->pool || !compute_storage_type(r->type) || b->count > 1 ||
            b->kind != GFX_RES_IMG || b->type != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
            r->slot < 0 || r->slot >= 32 || !(r->flags & 4) ||
            cx->compute_write_count == sizeof cx->compute_writes / sizeof cx->compute_writes[0]) continue;
        const uint64_t handle = ex->img[NVN_STAGE_CS][r->slot];
        const VkImage image = cx->bind_images[at];
        const VkDescriptorImageInfo *descriptor = &slots[at].image;
        const EffectImageCapture *capture = effect_image_capture(r,handle);
        if (!handle || !image || !capture || capture->image.image != image ||
            !descriptor->imageView || descriptor->imageLayout != VK_IMAGE_LAYOUT_GENERAL ||
            capture->descriptor.imageView != descriptor->imageView ||
            cx->native_output.plane.plane.recipe.image == image) continue;
        int overlaps = 0;
        for (uint32_t j = 0; !overlaps && j < count; ++j)
            if (j != at && cx->bind_images[j])
                overlaps = cx->bind_images[j] == image || vk_native_placed_overlap(cx->bind_images[j],image);
        if (overlaps) continue;
        vk_texture_lock();
        const VkFormat format = capture->image.format;
        const ViewNode *view = compute_storage_view(image, descriptor->imageView);
        const int exact = view && view->k.format == format && view->k.type == res_view_type(r->type);
        const VkImageViewType view_type = exact ? view->k.type : VK_IMAGE_VIEW_TYPE_MAX_ENUM;
        vk_texture_unlock();
        const VkImageSubresourceRange base = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        VkComputeStorageWrite *out = &cx->compute_writes[cx->compute_write_count];
        if (exact && vk_texture_compute_storage_prepare(NVN_HANDLE_TEX(handle), image, format, view_type, base, ex->fence, out)) {
            cx->compute_write_view[cx->compute_write_count] = descriptor->imageView;
            cx->compute_write_set[cx->compute_write_count] = b->set;
            cx->compute_write_binding[cx->compute_write_count] = b->binding;
            cx->compute_write_count++;
        } else if (exact && out->predecessor_missing &&
                   cx->compute_decline_count < sizeof cx->compute_declines / sizeof cx->compute_declines[0]) {
            const VkTexImage *shape = &capture->image;
            cx->compute_declines[cx->compute_decline_count++] = (typeof(cx->compute_declines[0])){
                image, b->set, b->binding, format, shape->width, shape->height, shape->depth};
        }
    }
}

static void compute_storage_trace(const VkExec *ex, const VkImagePlane *plane, uint64_t registration, RcRegistryPosition at,
                                  uint64_t part, VkImageView view, unsigned set, unsigned binding, unsigned descriptor_type,
                                  int read, const RcRegistryNativeAttachment *version, RcRegistryPosition seed) {
    if (!rt_knob("COMPUTE_STORAGE_TRACE", "0")) return;
    const unsigned world = frame_step_world_us() >= 0;
    // Bound observations independently by format and extent, so one hot program cannot hide the others.
    static unsigned reports[2][2][32];
    const VkTexImage *shape = &plane->recipe;
    const unsigned bucket = (shape->format * 13u + shape->width * 7u + shape->height * 17u + shape->depth * 19u) % 32;
    if (__atomic_fetch_add(&reports[world][read][bucket], 1, __ATOMIC_RELAXED) >= 24) return;
    rt_log("resource-core compute-storage issued role=%s world=%u program=%llu scene=%llu ordinal=%llu part=%llu "
           "set=%u binding=%u descriptor_type=%u registration=%llu image=%p view=%p owner=%llu birth=%llu mapping=%llu "
           "format=%u width=%u height=%u depth=%u image_type=%u aspect=%u mip=0 layer=0 definedness=%s "
           "prior_scene=%llu prior_ordinal=%llu prior_part=%llu prior_completed=%u",
           read ? "image-read" : "storage-write",world,(unsigned long long)ex->prog->serial,
           (unsigned long long)at.scene,(unsigned long long)at.ordinal,(unsigned long long)part,set,binding,
           descriptor_type,(unsigned long long)registration,(void *)plane->recipe.image,(void *)view,
           (unsigned long long)plane->owner.id,(unsigned long long)plane->birth,(unsigned long long)plane->interval.mapping,
           (unsigned)plane->recipe.format,plane->recipe.width,plane->recipe.height,plane->recipe.depth,plane->recipe.type,plane->recipe.aspect,
           rc_registry_position_valid(seed) ? "preserved-seed" : "native-only",
           (unsigned long long)(version ? version->output.scene : seed.scene),
           (unsigned long long)(version ? version->output.ordinal : seed.ordinal),
           (unsigned long long)(version ? version->recording.part : 0),version ? version->completed : 0);
}

static void compute_storage_read_issued(VkExec *ex) {
    DrawCtx *cx = ex->dc;
    for (uint32_t i = 0; i < cx->compute_read_count; ++i) {
        const VkComputeStorageRead *held = &cx->compute_reads[i];
        if (!rc_registry_position_valid(held->producer.initialized)) {
            const VkTexImage *shape = &held->plane.recipe;
            const RcRegistryPosition read = vk_exec_resource_position();
            vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_UNPROVEN_IMAGE_COVERAGE,
                .program=ex->prog->serial,.operation=OP_DISPATCH,.set=cx->compute_read_set[i],
                .binding=cx->compute_read_binding[i],.format=shape->format,.width=shape->width,
                .height=shape->height,.depth=shape->depth}, read.scene,read.ordinal);
        }
        compute_storage_trace(ex,&held->plane,held->registration,vk_exec_resource_position(),held->part,
            cx->compute_read_view[i], cx->compute_read_set[i],cx->compute_read_binding[i],
            cx->compute_read_kind[i],1,&held->producer,held->producer.initialized);
    }
    cx->compute_read_count = 0;
}

static int compute_storage_output_issued(VkExec *ex, VkImage image) {
    DrawCtx *cx = ex->dc;
    for (uint32_t i = 0; i < cx->compute_decline_count; ++i) {
        const typeof(cx->compute_declines[0]) *decline = &cx->compute_declines[i];
        if (decline->image != image) continue;
        const RcRegistryPosition read = vk_exec_resource_position();
        vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_STORAGE_PREDECESSOR,
            .program=ex->prog->serial,.operation=OP_DISPATCH,.set=decline->set,.binding=decline->binding,
            .format=decline->format,.width=decline->width,.height=decline->height,.depth=decline->depth},
            read.scene,read.ordinal + 1);
    }
    for (uint32_t i = 0; i < cx->compute_write_count; ++i) {
        const VkComputeStorageWrite *out = &cx->compute_writes[i];
        if (out->write.plane.recipe.image != image || !vk_native_compute_storage_issued(out)) continue;
        const RcRegistryNativeAttachment *prior = out->prior.version ? &out->prior : NULL;
        compute_storage_trace(ex,&out->write.plane,out->registration,out->write.output,out->write.batch,
            cx->compute_write_view[i],cx->compute_write_set[i],cx->compute_write_binding[i],
            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,0,prior,prior ? prior->initialized : out->completed_seed);
        return 1;
    }
    return 0;
}
