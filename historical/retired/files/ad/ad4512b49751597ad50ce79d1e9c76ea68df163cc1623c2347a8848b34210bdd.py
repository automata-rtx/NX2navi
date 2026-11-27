"""Use the original selected D32 descriptor and attachment in the shared packet."""


def header(text, replace):
    return replace(text,
        'VkDirectSourceStatus vk_texture_direct_source_locked(int, const VkTexImage **, view_t *, int *);',
        '''VkDirectSourceStatus vk_texture_direct_source_locked(int, VkImage depth_attachment,
                                                      const VkTexImage **, view_t *, int *);
int vk_texture_direct_depth_pair_locked(TextureImagePublication **, int id, VkImage,
                                        const VkTexImage *, const tex_t *, uint64_t owners[2]);''')


def origin(text, replace):
    text = replace(text,
        'VkDirectSourceStatus vk_texture_direct_source_locked(int id, const VkTexImage **image, view_t *view, int *has_view) {',
        '''// An independently placed depth image can follow its established descriptor association. This path
// uses only the already prepared selection at the same texture epoch and grants lifetime custody.
static int direct_depth_cached(int id, const TexSlot *slot, const Tex *entry, VkImage attachment) {
    return attachment && entry && entry == slot->ce && slot->cgen == agen[sinfo[id] & 0xffff] &&
        entry->pub.image && entry->pub.image != attachment && !entry->pub.gone && !entry->retiring &&
        entry->pub.format == VK_FORMAT_D32_SFLOAT && entry->pub.aspect == VK_IMAGE_ASPECT_DEPTH_BIT &&
        entry->pub.type == VK_IMAGE_TYPE_2D && entry->pub.samples == 1 && !entry->pub.skip &&
        entry->pub.layers == 1 && (entry->pub.usage & VK_IMAGE_USAGE_SAMPLED_BIT) &&
        nvn_gpu_only(entry->pub.addr) && (!from_storage(entry) || entry->pub.gpu_owned) &&
        native_texture_mapping_matches(entry, &slot->t);
}

VkDirectSourceStatus vk_texture_direct_source_locked(int id, VkImage depth_attachment,
        const VkTexImage **image, view_t *view, int *has_view) {''')
    return replace(text,
        '    const uint32_t generation = agen[sinfo[id] & 0xffff];',
        '''    Tex *prepared = slot->ce;
    if (direct_depth_cached(id, slot, prepared, depth_attachment) && slot->cepoch == submit_epoch &&
        prepared->wr_fence <= vk_exec_recording_fence() && !prepared->released && !prepared->up_retry) {
        content_use(prepared);
        touch(prepared);
        *image = &prepared->pub;
        if (view) *view = slot->cview;
        if (has_view) *has_view = slot->chas_view;
        return VK_DIRECT_SOURCE_READY;
    }
    const uint32_t generation = agen[sinfo[id] & 0xffff];''')


def selected(text, replace):
    begin = text.index('    if (!*packet)')
    end = text.index('    if (!sample) return;', begin)
    packet = text[begin:end]
    shared = '''static int direct_depth_cached(int id, const TexSlot *, const Tex *, VkImage attachment);

static VkNativeImageHold *direct_native_packet_hold(TextureImagePublication **packet,
                                                       VkImage image, uint64_t fence) {
''' + packet + '''    return hold;
}

int vk_texture_direct_depth_pair_locked(TextureImagePublication **packet, int id, VkImage image,
        const VkTexImage *attachment, const tex_t *attachment_texture, uint64_t owners[2]) {
    const uint64_t fence = vk_exec_recording_fence();
    if (!fence || !vk_exec_recording_command() || !rc_registry_position_valid(vk_exec_resource_position()) ||
        id < 0 || id >= ntslots || !tslots[id].used || !attachment || !attachment_texture ||
        attachment->format != VK_FORMAT_D32_SFLOAT || !vk_texture_image_live_locked(attachment) ||
        !native_texture_mapping_matches((const Tex *)attachment, attachment_texture)) return 0;
    const TexSlot *slot = &tslots[id];
    const Tex *entry = slot->ce;
    if (!direct_depth_cached(id, slot, entry, attachment->image) || entry->pub.image != image) return 0;

    // These are the two views already selected by the draw and its render pass. Retention preserves
    // those Vulkan allocations without establishing defined bytes or changing either image layout.
    VkNativeImageHold *hold[2] = {direct_native_packet_hold(packet, image, fence),
        direct_native_packet_hold(packet, attachment->image, fence)};
    if (owners) {
        for (unsigned i = 0; i < 2; i++) {
            VkNativeImageFact fact;
            if (!vk_native_image_fact(hold[i], &fact, NULL)) rt_fatal("vk: missing retained D32 descriptor owner");
            owners[i] = fact.generation;
        }
    }
    return 1;
}

'''
    text = text[:begin] + '    VkNativeImageHold *hold = direct_native_packet_hold(packet, image, fence);\n' + text[end:]
    return replace(text, 'void vk_texture_direct_sample_locked(', shared + 'void vk_texture_direct_sample_locked(')


def draw_include(text, replace):
    return replace(text,
        '    return vk_texture_direct_source_locked(NVN_HANDLE_TEX(handle), image, view, has_view);',
        '''    return vk_texture_direct_source_locked(NVN_HANDLE_TEX(handle), readonly_depth_attachment(ex),
                                           image, view, has_view);''').replace(
        'static VkDirectSourceStatus direct_source_for(',
        '''static VkImage readonly_depth_attachment(const VkExec *ex) {
    const VkExecTarget *depth = &ex->depth;
    const VkPipeState *state = &ex->dc->B.st;
    if (ex->in_pass && (ex->target_binding_mask & 0x100) &&
        depth->format == VK_FORMAT_D32_SFLOAT && depth->img && depth->image == depth->img->image &&
        !(state->ds.dt && state->ds.dw)) return depth->image;
    return VK_NULL_HANDLE;
}

static VkDirectSourceStatus direct_source_for(''')


def draw(text, replace):
    text = replace(text, 'static void binding_images_publish(VkExec *ex, uint32_t count) {',
        '''// Both a fresh packet and a reused packet already contain the actual emitted image and view.
// Use that descriptor identity and the active pass attachment without resolving the handle again.
static void direct_depth_descriptors(VkExec *ex, const VkPipeInfo *info, const VkDescSlot *descriptors) {
    DrawCtx *draw = ex->dc;
    if (!draw->regular_graphics || vk_dlaa_swap_img || draw->mo_ovr_on ||
        ex->tonemap_extent.width || !readonly_depth_attachment(ex)) return;
    uint32_t descriptor = 0;
    int locked = 0;
    for (uint32_t i = 0; i < info->n_bindings; i++) {
        const VkPipeBinding *binding = &info->bindings[i];
        const uint32_t count = binding->count ? binding->count : 1;
        const uint32_t start = descriptor;
        descriptor += count;
        if (binding->kind != GFX_RES_TEX || !binding->res || binding->res->pool ||
            (binding->type != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE &&
             binding->type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) ||
            res_view_type(binding->res->type) != VK_IMAGE_VIEW_TYPE_2D || (binding->res->type & 0x200)) continue;
        const int stage = nvn_stage_of(binding->stage);
        for (uint32_t k = 0; k < count; k++) {
            const int64_t slot = (int64_t)binding->res->slot + k;
            if (slot < 0 || slot >= 128) continue;
            const uint64_t handle = ex->tex[stage][slot];
            const VkImage image = draw->bind_images[start + k];
            const VkDescriptorImageInfo *actual = &descriptors[start + k].image;
            if (!handle || !image || !actual->imageView || actual->imageLayout != VK_IMAGE_LAYOUT_GENERAL) continue;
            if (!locked) vk_texture_lock(), locked = 1;
            const ViewNode *view = views_by_image.klen ? nvn_hm_get(&views_by_image, &image) : NULL;
            while (view && view->view != actual->imageView) view = view->next;
            if (!view || view->k.format != VK_FORMAT_D32_SFLOAT || view->k.aspect != VK_IMAGE_ASPECT_DEPTH_BIT ||
                view->k.level0 || view->k.levels != 1 || view->k.layer0 || view->k.layers != 1) continue;
            uint64_t *owners = draw->depth_audit_active && draw->depth_audit.sample.image == image &&
                draw->depth_audit.sample.view == actual->imageView ? draw->depth_audit.held_owners : NULL;
            CbRes *owner = cb_res(ex);
            vk_texture_direct_depth_pair_locked(&owner->images, NVN_HANDLE_TEX(handle), image,
                                                ex->depth.img, ex->depth.tex, owners);
        }
    }
    if (locked) vk_texture_unlock();
}

static void binding_images_publish(VkExec *ex, uint32_t count) {''')
    text = replace(text, '            vk_texture_publication_use(cx->res->images);',
        '''            direct_depth_descriptors(ex, info, cx->bind_d);
            vk_texture_publication_use(cx->res->images);''')
    return replace(text, '    binding_images_publish(ex, nd);',
        '''    direct_depth_descriptors(ex, info, d);
    binding_images_publish(ex, nd);''')


def audit_header(text, replace):
    return replace(text, '    uint64_t handle, registration;',
                         '    uint64_t handle, registration, held_owners[2];')


def audit(text, replace):
    text = replace(text, '           "physical_known=%d physical_overlap=%d",',
                         '           "physical_known=%d physical_overlap=%d held_sample=%llu held_attachment=%llu",')
    return replace(text, '        (unsigned long long)geometry, physical_known, physical);',
        '''        (unsigned long long)geometry, physical_known, physical,
        (unsigned long long)draw->held_owners[0], (unsigned long long)draw->held_owners[1]);''')
