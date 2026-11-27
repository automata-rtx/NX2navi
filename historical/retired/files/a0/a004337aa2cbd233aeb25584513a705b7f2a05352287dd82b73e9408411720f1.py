"""Retain ordinary typed direct storage views through their original recording part."""


def texture(text, replace):
    text = replace(text,
        '''    return nvn_gpu_only(i->addr) && (d->flags & NVN_TEXTURE_FLAGS_IMAGE) &&
        d->target == NVN_TEXTURE_TARGET_2D && d->levels == 1 && e->f.ideal == i->format &&
        i->type == VK_IMAGE_TYPE_2D && i->aspect == VK_IMAGE_ASPECT_COLOR_BIT && i->samples == 1 &&
        i->levels == 1 && i->layers == 1 && i->depth == 1 && i->scale <= 1 &&''',
        '''    const int shape = (d->target == NVN_TEXTURE_TARGET_2D && i->type == VK_IMAGE_TYPE_2D && i->depth == 1) ||
        (d->target == NVN_TEXTURE_TARGET_3D && i->type == VK_IMAGE_TYPE_3D && (uint32_t)d->depth == i->depth);
    return nvn_gpu_only(i->addr) && (d->flags & NVN_TEXTURE_FLAGS_IMAGE) && shape &&
        d->levels == 1 && e->f.ideal == i->format && i->aspect == VK_IMAGE_ASPECT_COLOR_BIT && i->samples == 1 &&
        i->levels == 1 && i->layers == 1 && i->scale <= 1 &&''')
    return replace(text,
        '''    if (!e->pub.bound && e->native_placement.original.interval.mapping &&
        vk_native_compute_storage_prepaid_format(e->pub.format) && native_compute_storage_layout(e))''',
        '''    if (!e->pub.bound && e->native_placement.original.interval.mapping && native_compute_storage_layout(e))''')


def texture_uses(text, replace):
    text = replace(text,
        '''static VkNativeImageHold *texture_native_use(const tex_t *texture, VkImage image, uint64_t *batch_id,
                                            int mapped_only, VkNativeMappingQualification *qualification) {
    if (!vk_exec_recording_fence() || texture->d.target != NVN_TEXTURE_TARGET_2D ||
        !nvn_gpu_only((uintptr_t)texture->mem)) return NULL;''',
        '''static VkNativeImageHold *texture_native_use_mapped(const tex_t *texture, VkImage image, uint64_t *batch_id,
        int mapped_only, VkNativeMappingQualification *qualification) {
    if (!vk_exec_recording_fence() || !nvn_gpu_only((uintptr_t)texture->mem)) return NULL;''')
    return replace(text, 'VkNativeImageHold *vk_texture_native_use_locked(',
        '''static VkNativeImageHold *texture_native_use(const tex_t *texture, VkImage image, uint64_t *batch_id,
        int mapped_only, VkNativeMappingQualification *qualification) {
    return texture->d.target == NVN_TEXTURE_TARGET_2D ?
        texture_native_use_mapped(texture, image, batch_id, mapped_only, qualification) : NULL;
}

VkNativeImageHold *vk_texture_native_use_locked(''')


def header(text, replace):
    text = replace(text,
        '''static inline int vk_native_compute_storage_prepaid_format(VkFormat format) {
    return format == VK_FORMAT_R8_UNORM || format == VK_FORMAT_R8G8B8A8_UNORM;
}
''', '')
    text = replace(text, 'int vk_texture_compute_storage_read_selected_locked(int id, VkImage, VkFormat, RcRegistryPosition,',
        '''int vk_texture_compute_storage_read_selected_locked(int id, VkImage, VkFormat, VkImageViewType, RcRegistryPosition,''')
    return replace(text, 'int vk_texture_compute_storage_prepare(int id, VkImage, VkFormat, VkImageSubresourceRange,',
        '''int vk_texture_compute_storage_prepare(int id, VkImage, VkFormat, VkImageViewType, VkImageSubresourceRange,''')


def storage_texture(text, replace):
    text = replace(text, 'static const Tex *compute_storage_entry_locked(int id) {\n    if (!vk_texture_plane_source_locked(id)) return NULL;',
        '''static int compute_storage_source(int id) {
    if (id < 0 || id >= ntslots || !tslots[id].used) return 0;
    const tex_t *texture = &tslots[id].t;
    return nvn_gpu_only((uintptr_t)texture->mem) && texture->d.levels == 1 &&
        (texture->d.target == NVN_TEXTURE_TARGET_2D || texture->d.target == NVN_TEXTURE_TARGET_3D);
}

static const Tex *compute_storage_entry_locked(int id) {
    if (!compute_storage_source(id)) return NULL;''')
    text = replace(text,
        '''static int compute_storage_selected_shape(const tex_t *texture, VkFormat format, const VkImagePlane *plane) {
    return texture->d.format == plane->authored_format && (uint32_t)texture->d.width == plane->recipe.width &&
        (uint32_t)texture->d.height == plane->recipe.height && format == plane->recipe.format;
}''',
        '''static int compute_storage_selected_shape(const tex_t *texture, VkFormat format, VkImageViewType view,
        const VkTexImage *image) {
    const int volume = texture->d.target == NVN_TEXTURE_TARGET_3D;
    return (uint32_t)texture->d.width == image->width && (uint32_t)texture->d.height == image->height &&
        image->depth == (volume ? (uint32_t)texture->d.depth : 1) && format == image->format &&
        image->type == (volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D) &&
        view == (volume ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D);
}''')
    text = replace(text, 'int vk_texture_compute_storage_read_selected_locked(int id, VkImage image, VkFormat format, RcRegistryPosition read,',
        '''int vk_texture_compute_storage_read_selected_locked(int id, VkImage image, VkFormat format, VkImageViewType view,
        RcRegistryPosition read,''')
    text = replace(text, '!image || !vk_texture_plane_source_locked(id)', '!image || !compute_storage_source(id)')
    text = replace(text,
        '''    if (slot->finalized || !texture_plane_view_supported(slot) || !vk_native_mapping_capture(texture, &mapped) ||
        !vk_native_compute_storage_read(image,&mapped,read,texture_plane_active_recording(fence),&result) ||
        !compute_storage_selected_shape(texture,format,&result.plane))''',
        '''    if (slot->finalized || !vk_native_mapping_capture(texture, &mapped) ||
        !vk_native_compute_storage_read(image, &mapped, read, texture_plane_active_recording(fence), &result) ||
        texture->d.format != result.plane.authored_format ||
        !compute_storage_selected_shape(texture, format, view, &result.plane.recipe))''')
    text = replace(text, 'if (!texture_native_use(texture, image, &batch, 1, NULL)',
                           'if (!texture_native_use_mapped(texture, image, &batch, 1, NULL)')
    text = replace(text, '!compute_storage_selected_shape(texture,format,&result.plane))',
        '''texture->d.format != result.plane.authored_format ||
        !compute_storage_selected_shape(texture, format, view, &result.plane.recipe))''')
    text = replace(text, 'int vk_texture_compute_storage_prepare(int id, VkImage image, VkFormat format, VkImageSubresourceRange range,',
        '''int vk_texture_compute_storage_prepare(int id, VkImage image, VkFormat format, VkImageViewType view,
        VkImageSubresourceRange range,''')
    text = replace(text,
        '''    int ready = entry && image == entry->pub.image && format == entry->pub.format;''',
        '''    int ready = entry && image == entry->pub.image &&
        compute_storage_selected_shape(&tslots[id].t, format, view, &entry->pub) &&
        (!entry->pub.bound || view == VK_IMAGE_VIEW_TYPE_2D);''')
    return replace(text, 'VkNativeImageHold *hold = texture_native_use(&slot->t, image, &batch, 1, NULL);',
                         'VkNativeImageHold *hold = texture_native_use_mapped(&slot->t, image, &batch, 1, NULL);')


def memory(text, replace):
    text = replace(text,
        '(!hold->pool_placement && vk_native_compute_storage_prepaid_format(p->recipe.format))',
        '(!hold->pool_placement && hold->storage_prepaid == COMPUTE_PROJECTION_OWNED)')
    text = replace(text,
        '!hold->pool_placement && vk_native_compute_storage_prepaid_format(write->plane.recipe.format)',
        '!hold->pool_placement && hold->storage_prepaid == COMPUTE_PROJECTION_OWNED')
    return replace(text,
        '!hold->pool_placement && vk_native_compute_storage_prepaid_format(p->recipe.format)',
        '!hold->pool_placement && hold->storage_prepaid == COMPUTE_PROJECTION_OWNED')


def plane_memory(text, replace):
    text = replace(text, 'void vk_native_compute_storage_provision(',
        '''// A whole 3D descriptor has one exact native recipe. Its backing footprint bounds hazards only.
// The footprint does not describe any mapping from its optimal-tiled texels to guest bytes.
static int storage_volume_footprint(const tex_t *original, const VkTexImage *image, RcInterval mapped,
                                   PlaneProjection *out) {
    if (!mapped.mapping || !rc_range_valid(mapped.range) || (uintptr_t)original->mem != mapped.address ||
        original->L.size != mapped.range.size || image->addr != mapped.address ||
        original->d.target != NVN_TEXTURE_TARGET_3D || image->type != VK_IMAGE_TYPE_3D ||
        image->levels != 1 || image->layers != 1 || image->samples != 1 || image->bound ||
        (uint32_t)original->d.depth != image->depth) return 0;
    const size_t bytes = sizeof(RcSourceRange) + sizeof(RcInterval);
    RcAdmissionVector cost = {{0}};
    cost.amount[RC_BUDGET_RAM] = cost.amount[RC_BUDGET_COMMIT] = bytes;
    if (resource_core_budget_reserve(RC_BUDGET_TEXTURE, 0, &cost, &out->charge) != RC_ADMISSION_OK) return 0;
    out->ranges = malloc(bytes);
    if (!out->ranges) {
        resource_core_budget_cancel(&out->charge);
        return 0;
    }
    if (resource_core_budget_materialize(&out->charge, &cost) != RC_ADMISSION_OK)
        rt_fatal("vk: storage volume lost its metadata allowance");
    *out->ranges = mapped.range;
    out->mapped = mapped;
    out->n = out->cap = 1;
    return 1;
}

void vk_native_compute_storage_provision(''')
    text = replace(text,
        '        if (plane_project(original, image, hold->fact.placement.original.interval, &projection)) {',
        '''        const RcInterval mapped = hold->fact.placement.original.interval;
        const int projected = image->type == VK_IMAGE_TYPE_3D ?
            storage_volume_footprint(original, image, mapped, &projection) :
            plane_project(original, image, mapped, &projection);
        if (projected) {''')
    text = replace(text, 'const int require_prepaid = storage && vk_native_compute_storage_prepaid_format(image->format);',
                          'const int require_prepaid = storage && !hold->pool_placement;')
    text = replace(text,
        '''        const int reserved = hold->storage_prepaid == COMPUTE_PROJECTION_PENDING && prepaid->image == image->image &&
            prepaid->format == image->format && prepaid->width == image->width && prepaid->height == image->height &&
            prepaid->aspect == image->aspect &&''',
        '''        const int reserved = hold->storage_prepaid == COMPUTE_PROJECTION_PENDING && prepaid->image == image->image &&
            (storage || image->type == VK_IMAGE_TYPE_2D) && prepaid->type == image->type &&
            prepaid->format == image->format && prepaid->width == image->width && prepaid->height == image->height &&
            prepaid->depth == image->depth && prepaid->aspect == image->aspect &&''')
    return replace(text,
        '''        hold->plane.recipe.height == image->height && hold->plane.recipe.aspect == image->aspect;''',
        '''        hold->plane.recipe.height == image->height && hold->plane.recipe.depth == image->depth &&
        hold->plane.recipe.type == image->type && hold->plane.recipe.aspect == image->aspect;''')


def draw(text, replace):
    text = replace(text, '''static int compute_storage_input(const VkPipeBinding *b) {''',
        '''static int compute_storage_type(uint16_t type) {
    const VkImageViewType view = res_view_type(type);
    return !(type & 0x200) && (view == VK_IMAGE_VIEW_TYPE_2D || view == VK_IMAGE_VIEW_TYPE_3D);
}

static int compute_storage_input(const VkPipeBinding *b) {''')
    assert text.count('r->pool || r->type != 3') == 2
    text = text.replace('r->pool || r->type != 3', 'r->pool || !compute_storage_type(r->type)')
    text = replace(text,
        'return view && view->k.type == VK_IMAGE_VIEW_TYPE_2D && view->k.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&',
        '''return view && (view->k.type == VK_IMAGE_VIEW_TYPE_2D || view->k.type == VK_IMAGE_VIEW_TYPE_3D) &&
        view->k.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&''')
    text = replace(text, 'view->k.format, read, ex->fence, held);',
                          'view->k.format, view->k.type, read, ex->fence, held);')
    text = replace(text,
        '''        const int exact = view && view->k.format == format;
        vk_texture_unlock();''',
        '''        const int exact = view && view->k.format == format && view->k.type == res_view_type(r->type);
        const VkImageViewType view_type = exact ? view->k.type : VK_IMAGE_VIEW_TYPE_MAX_ENUM;
        vk_texture_unlock();''')
    text = replace(text, 'image, format, base, ex->fence, out)',
                          'image, format, view_type, base, ex->fence, out)')
    text = replace(text,
        '''    static unsigned reports[2][2];
    if (__atomic_fetch_add(&reports[world][read],1,__ATOMIC_RELAXED) >= 24) return;''',
        '''    // Bound observations independently by format and extent, so one hot program cannot hide the others.
    static unsigned reports[2][2][32];
    const VkTexImage *shape = &plane->recipe;
    const unsigned bucket = (shape->format * 13u + shape->width * 7u + shape->height * 17u + shape->depth * 19u) % 32;
    if (__atomic_fetch_add(&reports[world][read][bucket], 1, __ATOMIC_RELAXED) >= 24) return;''')
    text = replace(text, '"format=%u width=%u height=%u aspect=%u mip=0 layer=0 definedness=%s "',
                          '"format=%u width=%u height=%u depth=%u image_type=%u aspect=%u mip=0 layer=0 definedness=%s "')
    return replace(text, 'plane->recipe.width,plane->recipe.height,plane->recipe.aspect,',
        '''plane->recipe.width,plane->recipe.height,plane->recipe.depth,plane->recipe.type,plane->recipe.aspect,''')
