static int compute_storage_input(const VkExec *ex, const VkPipeBinding *b, uint64_t handle) {
    const GfxShaderRes *r = b->res;
    if (!ex->dc->original_direct_compute || !handle || !r || r->pool || r->type != 3 ||
        b->stage != GFX_STAGE_CS || b->count > 1 || r->slot < 0) return 0;
    if (b->kind == GFX_RES_IMG)
        return b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE && !(r->flags & 4) && r->slot < 32;
    return b->kind == GFX_RES_TEX && r->slot < 128 &&
        (b->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
}

static int compute_storage_candidate(const VkExec *ex, const VkPipeInfo *info) {
    if (!ex->dc->original_direct_compute || info->pool || ex->in_pass ||
        ex->tonemap_extent.width || vk_dlaa_swap_img || !effect_current) return 0;
    const RcRegistryPosition read = vk_exec_resource_position();
    int use = 0;
    vk_texture_lock();
    for (uint32_t i = 0; !use && i < info->n_bindings; ++i) {
        const VkPipeBinding *b = &info->bindings[i];
        if (!compute_storage_input(ex, b, 1)) continue;
        const uint64_t handle = b->kind == GFX_RES_IMG ? ex->img[NVN_STAGE_CS][b->res->slot] :
                                                       ex->tex[NVN_STAGE_CS][b->res->slot];
        use = handle && vk_texture_compute_storage_read_locked(NVN_HANDLE_TEX(handle),read,ex->fence,0,NULL,NULL,NULL);
        rt_log("fixture storage reader binding: slot=%d type=%u handle=%#llx prospective=%d cut=%llu/%llu",
            b->res->slot, b->type, (unsigned long long)handle, use,
            (unsigned long long)read.scene, (unsigned long long)read.ordinal);
    }
    vk_texture_unlock();
    return use;
}

static int compute_storage_view_exact(VkImage image, VkImageView selected, VkFormat format) {
    const ViewNode *view = views_by_image.klen ? nvn_hm_get(&views_by_image, &image) : NULL;
    while (view && view->view != selected) view = view->next;
    return view && view->k.type == VK_IMAGE_VIEW_TYPE_2D && view->k.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
        !view->k.level0 && view->k.levels == 1 && !view->k.layer0 && view->k.layers == 1 &&
        view->k.format == format;
}

static int compute_storage_bind(VkExec *ex, const VkPipeBinding *b, uint64_t handle, uint32_t nd,
                                VkDescriptorImageInfo *binding) {
    DrawCtx *cx = ex->dc;
    const uint32_t at = cx->compute_read_count;
    VkComputeStorageRead held;
    view_t view;
    int has_view;
    if (at == sizeof cx->compute_reads / sizeof cx->compute_reads[0] || !vk_texture_compute_storage_read_locked(
            NVN_HANDLE_TEX(handle),vk_exec_resource_position(),ex->fence,1,&held,&view,&has_view)) return 0;
    const VkImagePlane *plane = &held.plane;
    for (uint32_t i = 0; i < effect_current->image_count; ++i) {
        const EffectImageCapture *write = &effect_current->images[i];
        if (!write->written || !write->image.image) continue;
        if (write->image.image == plane->recipe.image ||
            vk_native_placed_overlap(write->image.image,plane->recipe.image)) return 0;
    }
    const int storage = b->kind == GFX_RES_IMG;
    VkImageView actual = get_view(ex,&plane->recipe,&view,has_view,b->res->type,storage);
    const int fixture_exact = actual && compute_storage_view_exact(plane->recipe.image, actual, plane->recipe.format);
    rt_log("fixture storage reader view: image=%p view=%p exact=%d", (void *)plane->recipe.image, (void *)actual, fixture_exact);
    if (!fixture_exact) return 0;
    VkSampler sampler = VK_NULL_HANDLE;
    if (b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
        sampler = vk_sampler_by_id_locked((int)(handle >> 20 & 0xfff));
        if (!sampler) sampler = Z.samp;
    }
    *binding = (VkDescriptorImageInfo){sampler,actual,VK_IMAGE_LAYOUT_GENERAL};
    cx->bind_images[nd] = plane->recipe.image;
    cx->compute_reads[at] = held;
    cx->compute_read_view[at] = actual;
    cx->compute_read_set[at] = b->set;
    cx->compute_read_binding[at] = b->binding;
    cx->compute_read_kind[at] = b->type;
    cx->compute_read_count++;
    return 1;
}

static void compute_storage_prepare_outputs(VkExec *ex, const VkPipeInfo *info, const VkDescSlot *slots) {
    DrawCtx *cx = ex->dc;
    rt_log("fixture storage descriptor scope: direct=%d pool=%d bindings=%u",
        cx->original_direct_compute, !!info->pool, info->n_bindings);
    if (!cx->original_direct_compute || info->pool || ex->tonemap_extent.width || vk_dlaa_swap_img) return;
    uint32_t count = 0;
    for (uint32_t i = 0; i < info->n_bindings; ++i)
        count += info->bindings[i].count ? info->bindings[i].count : 1;
    for (uint32_t i = 0, index = 0; i < info->n_bindings; ++i) {
        const VkPipeBinding *b = &info->bindings[i];
        const uint32_t at = index;
        index += b->count ? b->count : 1;
        const GfxShaderRes *r = b->res;
        if (!r || b->stage != GFX_STAGE_CS || r->pool || r->type != 3 || b->count > 1 ||
            b->kind != GFX_RES_IMG || b->type != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
            r->slot < 0 || r->slot >= 32 || !(r->flags & 4) ||
            cx->compute_write_count == sizeof cx->compute_writes / sizeof cx->compute_writes[0]) continue;
        const uint64_t handle = ex->img[NVN_STAGE_CS][r->slot];
        const VkImage image = cx->bind_images[at];
        const VkDescriptorImageInfo *descriptor = &slots[at].image;
        const EffectImageCapture *capture = effect_image_capture(r,handle);
        rt_log("fixture storage writer binding: slot=%d flags=%#x image=%p view=%p capture=%p layout=%u",
            r->slot, r->flags, (void *)image, (void *)descriptor->imageView, (void *)capture, descriptor->imageLayout);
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
        const int exact = compute_storage_view_exact(image, descriptor->imageView, format);
        vk_texture_unlock();
        rt_log("fixture storage selected view: exact=%d format=%u", exact, format);
        const VkImageSubresourceRange base = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        VkComputeStorageWrite *out = &cx->compute_writes[cx->compute_write_count];
        if (exact && vk_texture_compute_storage_prepare(NVN_HANDLE_TEX(handle), image, format, base, ex->fence, out)) {
            cx->compute_write_view[cx->compute_write_count] = descriptor->imageView;
            cx->compute_write_set[cx->compute_write_count] = b->set;
            cx->compute_write_binding[cx->compute_write_count] = b->binding;
            cx->compute_write_count++;
        }
    }
}

static void compute_storage_trace(const VkExec *ex, const VkImagePlane *plane, uint64_t registration, RcRegistryPosition at,
                                  uint64_t part, VkImageView view, unsigned set, unsigned binding, unsigned descriptor_type,
                                  int read, const RcRegistryNativeAttachment *version, RcRegistryPosition seed) {
    if (!rt_knob("COMPUTE_STORAGE_TRACE", "0")) return;
    const unsigned world = frame_step_world_us() >= 0;
    static unsigned reports[2][2];
    if (__atomic_fetch_add(&reports[world][read],1,__ATOMIC_RELAXED) >= 24) return;
    rt_log("resource-core compute-storage issued role=%s world=%u program=%llu scene=%llu ordinal=%llu part=%llu "
           "set=%u binding=%u descriptor_type=%u registration=%llu image=%p view=%p owner=%llu birth=%llu mapping=%llu "
           "format=%u width=%u height=%u aspect=%u mip=0 layer=0 definedness=%s "
           "prior_scene=%llu prior_ordinal=%llu prior_part=%llu prior_completed=%u",
           read ? "image-read" : "storage-write",world,(unsigned long long)ex->prog->serial,
           (unsigned long long)at.scene,(unsigned long long)at.ordinal,(unsigned long long)part,set,binding,
           descriptor_type,(unsigned long long)registration,(void *)plane->recipe.image,(void *)view,
           (unsigned long long)plane->owner.id,(unsigned long long)plane->birth,(unsigned long long)plane->interval.mapping,
           (unsigned)plane->recipe.format,plane->recipe.width,plane->recipe.height,plane->recipe.aspect,
           rc_registry_position_valid(seed) ? "preserved-seed" : "opaque-native",
           (unsigned long long)(version ? version->output.scene : seed.scene),
           (unsigned long long)(version ? version->output.ordinal : seed.ordinal),
           (unsigned long long)(version ? version->recording.part : 0),version ? version->completed : 0);
}

static void compute_storage_read_issued(VkExec *ex) {
    DrawCtx *cx = ex->dc;
    for (uint32_t i = 0; i < cx->compute_read_count; ++i) {
        const VkComputeStorageRead *held = &cx->compute_reads[i];
        compute_storage_trace(ex,&held->plane,held->registration,vk_exec_resource_position(),held->part,
            cx->compute_read_view[i], cx->compute_read_set[i],cx->compute_read_binding[i],
            cx->compute_read_kind[i],1,&held->producer,held->producer.initialized);
    }
    cx->compute_read_count = 0;
}

static int compute_storage_output_issued(VkExec *ex, VkImage image) {
    DrawCtx *cx = ex->dc;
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
