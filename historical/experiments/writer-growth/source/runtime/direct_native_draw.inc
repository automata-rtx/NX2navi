static VkImage readonly_depth_attachment(const VkExec *ex) {
    const VkExecTarget *depth = &ex->depth;
    const VkPipeState *state = &ex->dc->B.st;
    if (ex->in_pass && (ex->target_binding_mask & 0x100) &&
        depth->format == VK_FORMAT_D32_SFLOAT && depth->img && depth->image == depth->img->image &&
        !(state->ds.dt && state->ds.dw)) return depth->image;
    return VK_NULL_HANDLE;
}

static VkDirectSourceStatus direct_source_for(const VkExec *ex, uint64_t handle, uint16_t type,
                                             const VkTexImage **image, view_t *view, int *has_view) {
    if (!ex->in_pass || !handle || res_view_type(type) != VK_IMAGE_VIEW_TYPE_2D || (type & 0x200) ||
        vk_dlaa_swap_img || ex->dc->mo_ovr_on || ex->tonemap_extent.width) return VK_DIRECT_SOURCE_OTHER;
    return vk_texture_direct_source_locked(NVN_HANDLE_TEX(handle), readonly_depth_attachment(ex),
                                           image, view, has_view);
}

static int direct_native_observer_on(void) {
    static int observed = -1;
    int enabled = __atomic_load_n(&observed, __ATOMIC_RELAXED);
    if (enabled < 0) {
        enabled = rt_knob("DIRECT_NATIVE_SAMPLE_OBS", "0") != 0;
        __atomic_store_n(&observed, enabled, __ATOMIC_RELAXED);
    }
    return enabled;
}

static void direct_native_selected_locked(VkExec *ex, uint64_t handle, VkImage image, VkImageView view) {
    DrawCtx *draw = ex->dc;
    if (!draw->regular_graphics || !ex->in_pass || !handle || !image || !view ||
        vk_dlaa_swap_img || draw->mo_ovr_on || ex->tonemap_extent.width) return;
    VkDirectNativeSample sample;
    int observe = direct_native_observer_on() && draw->direct_native_count < 8;
    CbRes *owner = cb_res(ex);
    vk_texture_direct_sample_locked(&owner->images, NVN_HANDLE_TEX(handle), image, view, observe ? &sample : NULL);
    if (!observe || !sample.owner) return;
    for (unsigned i = 0; i < draw->direct_native_count; i++)
        if (draw->direct_native_candidate[i].image == image && draw->direct_native_candidate[i].view == view) return;
    draw->direct_native_candidate[draw->direct_native_count++] = sample;
}

static int direct_native_memo_current(VkExec *ex, uint64_t handle, VkImage image, VkImageView view) {
    if (!handle) return !image;
    vk_texture_lock();
    int current = vk_texture_binding_current_locked(NVN_HANDLE_TEX(handle), image);
    if (current) direct_native_selected_locked(ex, handle, image, view);
    vk_texture_unlock();
    return current;
}

static void direct_native_bound(VkExec *ex, const VkDescSlot *descriptors, uint32_t count) {
    DrawCtx *draw = ex->dc;
    for (unsigned i = 0; i < draw->direct_native_count; i++) {
        const VkDirectNativeSample *candidate = &draw->direct_native_candidate[i];
        for (uint32_t j = 0; j < count; j++) {
            if (draw->bind_images[j] != candidate->image || descriptors[j].image.imageView != candidate->view) continue;
            draw->direct_native_issue = *candidate;
            draw->direct_native_issue.layout = descriptors[j].image.imageLayout;
            return;
        }
    }
}

static void direct_native_issued(VkExec *ex) {
    DrawCtx *draw = ex->dc;
    const VkDirectNativeSample *r = &draw->direct_native_issue;
    if (!r->owner || rc_registry_position_compare(r->position, vk_exec_resource_position())) return;
    static uint32_t reports[16][2];
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    unsigned window = frame / 300 < 15 ? (unsigned)(frame / 300) : 15;
    unsigned placement = r->bound || r->mapping;
    if (__atomic_load_n(&reports[window][placement], __ATOMIC_RELAXED) >= 4 ||
        __atomic_fetch_add(&reports[window][placement], 1, __ATOMIC_RELAXED) >= 4) return;
    rt_log("resource-core direct-native sample issued scene=%llu ordinal=%llu frame=%llu part=%llu owner=%llu "
           "serial=%llu registration=%llu address=%#llx bytes=%llu mapping=%llu writer=%llu format=%u "
           "image=%p view=%p usage=%#x layout=%u bound=%u gpu_owned=%u source=%u authored_serial=%llu",
           (unsigned long long)r->position.scene, (unsigned long long)r->position.ordinal, (unsigned long long)frame,
           (unsigned long long)r->part, (unsigned long long)r->owner, (unsigned long long)r->serial,
           (unsigned long long)r->registration, (unsigned long long)r->address, (unsigned long long)r->bytes,
           (unsigned long long)r->mapping, (unsigned long long)r->writer, r->format,
           (void *)r->image, (void *)r->view, r->usage, r->layout, r->bound, r->gpu_owned,
           r->direct_source, (unsigned long long)r->authored_serial);
}
