// Ordinary direct samples can receive the registry-selected plane before compatibility lookup.
static VkImageLayout plane_sample_layout(const VkExec *, const VkPipeBinding *, const VkImagePlane *);

#include "vk_compute_storage_draw.inc"

static int plane_sample_binding(const VkPipeBinding *b) {
    const GfxShaderRes *r = b->res;
    return b->kind == GFX_RES_TEX && r && !r->pool && r->type == 3 && r->slot >= 0 && r->slot < 128 &&
        b->count <= 1 && (b->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                         b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
}

static int plane_sample_candidate(const VkExec *ex, const VkPipeInfo *info) {
    if (!vk_native_plane_read_possible() || ex->tonemap_extent.width || vk_dlaa_swap_img || ex->dc->mo_ovr_on) return 0;
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read)) return 0;
    int possible = 0;
    vk_texture_lock();
    for (uint32_t j = 0; !possible && j < info->n_bindings; ++j) {
        const VkPipeBinding *b = &info->bindings[j];
        if (!plane_sample_binding(b)) continue;
        uint64_t handle = ex->tex[nvn_stage_of(b->stage)][b->res->slot];
        VkImagePlane dependency;
        possible = handle && vk_texture_plane_dependency_locked(NVN_HANDLE_TEX(handle), read, &dependency) &&
            plane_sample_layout(ex, b, &dependency) != VK_IMAGE_LAYOUT_UNDEFINED;
    }
    vk_texture_unlock();
    return possible;
}

typedef struct {
    uint64_t publication, topology;
    int possible;
} PlaneSampleGate;

static PlaneSampleGate plane_sample_gate(const VkExec *ex, const VkPipeInfo *info) {
    const uint64_t publication = vk_native_plane_dependency_epoch();
    const uint64_t topology = vk_native_effect_topology();
    return (PlaneSampleGate){publication, topology, plane_sample_candidate(ex, info)};
}

// A publication can land while a compatible prepared packet is inspected. Retry selection before consuming it.
// A changed unrelated epoch merely rechecks the same original texture dependencies.
static int plane_sample_gate_changed(const VkExec *ex, const VkPipeInfo *info, PlaneSampleGate *gate) {
    if (gate->possible || (gate->publication == vk_native_plane_dependency_epoch() &&
                          gate->topology == vk_native_effect_topology())) return 0;
    *gate = plane_sample_gate(ex, info);
    return gate->possible;
}

// The render pass already chose the layout and sampled attachment mask. Direct read-only feedback
// can keep the exact plane in that layout. A writable same-image target or an alias needs another adapter.
static VkImageLayout plane_sample_layout(const VkExec *ex, const VkPipeBinding *binding, const VkImagePlane *sample) {
    if (!ex->in_pass) return VK_IMAGE_LAYOUT_GENERAL;
    VkNativeEffectSet using = {.topology = vk_native_effect_topology()};
    uint32_t same = 0;
    for (uint32_t bits = ex->target_binding_mask; bits; bits &= bits - 1) {
        const unsigned slot = (unsigned)__builtin_ctz(bits);
        const VkExecTargetBinding *t = &ex->target_bindings[slot];
        VkImage image = (VkImage)(uintptr_t)t->binding.image;
        if (!image || !t->range.size) return VK_IMAGE_LAYOUT_UNDEFINED;
        if (image == sample->recipe.image) {
            const VkExecTarget *target = slot < 8 ? &ex->color[slot] : &ex->depth;
            if (target->aspect != sample->recipe.aspect || target->level || target->base_layer || target->layers != 1 ||
                target->format != sample->recipe.format || same) return VK_IMAGE_LAYOUT_UNDEFINED;
            same = 1u << slot;
        } else vk_native_effect_note(&using, t->range.offset, t->range.size, image, 0);
    }
    for (uint32_t j = 0; j < using.count; ++j)
        if (rc_range_overlap(using.extents[j].range, sample->interval.range)) return VK_IMAGE_LAYOUT_UNDEFINED;
    if (using.unknown) return VK_IMAGE_LAYOUT_UNDEFINED;
    if (!same) return in_fbl(ex, sample->recipe.image) ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
    const DrawCtx *cx = ex->dc;
    const unsigned pipeline_feedback = same & 0x100 ? 2 : 1;
    if (binding->stage != GFX_STAGE_FS || vk_ctx()->feedback != VK_FEEDBACK_LAYOUT ||
        !in_fbl(ex, sample->recipe.image) || !(ex->fbl_mask & same) || !(cx->plane_feedback_sampled & same) ||
        !(cx->B.st.feedback & pipeline_feedback) || (feedback_writes(ex, &cx->B.st) & same) ||
        !(sample->recipe.usage & VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT) ||
        rc_registry_position_compare(cx->plane_feedback_at, vk_exec_resource_position()))
        return VK_IMAGE_LAYOUT_UNDEFINED;
    return VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT;
}

static int plane_sample_bind(VkExec *ex, const VkPipeBinding *b, uint64_t handle,
                             uint32_t index, VkDescriptorImageInfo *out) {
    VkImagePlane plane;
    view_t view;
    int has_view;
    RcRegistryPosition read = vk_exec_resource_position();
    if (!vk_texture_plane_read_locked(NVN_HANDLE_TEX(handle), read, ex->fence, &plane, &view, &has_view)) return 0;
    VkImageLayout layout = plane_sample_layout(ex, b, &plane);
    if (layout == VK_IMAGE_LAYOUT_UNDEFINED) return 0;
    VkImageView bound = get_view(ex, &plane.recipe, &view, has_view, b->res->type, 0);
    if (!bound) return 0;
    VkSampler sampler = b->res->separate ? VK_NULL_HANDLE : vk_sampler_by_id_locked((int)(handle >> 20 & 0xfff));
    if (!b->res->separate && !sampler) sampler = Z.samp;
    *out = (VkDescriptorImageInfo){sampler, bound, layout};
    ex->dc->bind_images[index] = plane.recipe.image;
    ex->dc->plane_sample = (struct PlaneSample){.read = read, .plane = plane, .view = bound,
        .stage = b->stage, .set = b->set, .binding = b->binding, .layout = layout};
    return 1;
}

static void plane_sample_issued(VkExec *ex) {
    const struct PlaneSample sample = ex->dc->plane_sample;
    ex->dc->plane_sample.view = VK_NULL_HANDLE;
    if (!sample.view || rc_registry_position_compare(sample.read, vk_exec_resource_position()) ||
        !rt_knob("NATIVE_CUSTODY_LOG", "0")) return;
    static uint64_t reported[8];
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    const unsigned stage = nvn_stage_of(sample.stage);
    const uint64_t window = frame / 120 + 1;
    if (stage >= 8 || __atomic_exchange_n(&reported[stage], window, __ATOMIC_RELAXED) == window) return;
    rt_log("resource-core image-plane sample-issued stage=%u set=%u binding=%u scene=%llu ordinal=%llu "
           "producer_scene=%llu producer_ordinal=%llu producer_part=%llu owner=%llu birth=%llu image=%#llx "
           "view=%#llx format=%u layout=%u mapping=%llu backing=%llu frame=%llu",
           stage, sample.set, sample.binding, (unsigned long long)sample.read.scene, (unsigned long long)sample.read.ordinal,
           (unsigned long long)sample.plane.output.scene, (unsigned long long)sample.plane.output.ordinal,
           (unsigned long long)sample.plane.batch, (unsigned long long)sample.plane.owner.id,
           (unsigned long long)sample.plane.birth, (unsigned long long)(uintptr_t)sample.plane.recipe.image,
           (unsigned long long)(uintptr_t)sample.view, sample.plane.recipe.format, (unsigned)sample.layout,
           (unsigned long long)sample.plane.interval.mapping, (unsigned long long)sample.plane.interval.range.backing,
           (unsigned long long)frame);
}

static void plane_targets_before_draw(const VkExec *ex) {
    ex->dc->plane_attachment_mask = 0;
    if (!ex->in_pass || ex->tonemap_extent.width || vk_dlaa_swap_img ||
        !vk_native_plane_read_possible()) return;
    const uint32_t writes = feedback_writes(ex, &ex->dc->B.st);
    for (uint32_t bits = ex->target_binding_mask; bits; bits &= bits - 1) {
        const unsigned slot = (unsigned)__builtin_ctz(bits);
        const VkExecTarget *target = slot < 8 ? &ex->color[slot] : &ex->depth;
        if (!(writes & (1u << slot)) || in_fbl(ex, target->image) || !target->img ||
            target->img->image != target->image || target->format != target->img->format ||
            !vk_native_plane_has_recipe(target->img)) continue;
        const VkImageSubresourceRange range = {target->aspect, target->level, 1, target->base_layer, target->layers};
        const RcSourceRange raw = ex->target_bindings[slot].range;
        VkNativeEffectSet aliases = {.topology = vk_native_effect_topology()};
        for (uint32_t others = ex->target_binding_mask & ~(1u << slot); others; others &= others - 1) {
            const VkExecTargetBinding *other = &ex->target_bindings[__builtin_ctz(others)];
            if ((VkImage)(uintptr_t)other->binding.image == target->image || !other->range.size ||
                rc_range_overlap(raw, other->range)) {
                aliases.unknown = 1;
                break;
            }
            vk_native_effect_note(&aliases, other->range.offset, other->range.size, VK_NULL_HANDLE, 0);
        }
        if (aliases.unknown) continue;
        VkNativeMapping mapping;
        if (!vk_native_mapping_capture(target->tex, &mapping)) continue;
        int overlaps = 0;
        for (uint32_t i = 0; !overlaps && i < aliases.count; ++i)
            overlaps = rc_range_overlap(mapping.interval.range, aliases.extents[i].range);
        if (overlaps) continue;
        if (vk_texture_plane_preserve_prepare(target->tex, target->img, range, ex->fence, &ex->dc->plane_attachments[slot]))
            ex->dc->plane_attachment_mask |= 1u << slot;
    }
}

static uint32_t plane_targets_issued(VkExec *ex) {
    const uint32_t prepared = ex->dc->plane_attachment_mask;
    ex->dc->plane_attachment_mask = 0;
    uint32_t published = 0;
    const unsigned opcode = effect_current ? effect_current->opcode : OP_COUNT_;
    for (uint32_t bits = prepared; bits; bits &= bits - 1) {
        const unsigned slot = (unsigned)__builtin_ctz(bits);
        const VkImagePlaneWrite *write = &ex->dc->plane_attachments[slot];
        if (!vk_texture_plane_issued(write, opcode)) continue;
        vk_texture_storage_written(write->plane.recipe.image, write->plane.recipe.addr);
        published |= 1u << slot;
    }
    // Exclude a read-only feedback attachment from the draw's speculative write inventory.
    // The actual pipeline mask and selected native subresource are known at this issue.
    const struct PlaneSample *sample = &ex->dc->plane_sample;
    if (sample->view && sample->layout == VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT &&
        !rc_registry_position_compare(sample->read, vk_exec_resource_position())) {
        RcRegistryPosition output = sample->read;
        output.ordinal |= 1;
        for (uint32_t bits = ex->target_binding_mask & ~feedback_writes(ex, &ex->dc->B.st); bits; bits &= bits - 1) {
            const unsigned slot = (unsigned)__builtin_ctz(bits);
            const VkExecTarget *target = slot < 8 ? &ex->color[slot] : &ex->depth;
            if (target->image == sample->plane.recipe.image && vk_native_effect_plane_check(sample->plane.interval, output) &&
                resource_effects_cancel_untouched_plane(sample->plane.interval, output))
                published |= 1u << slot;
        }
    }
    return published;
}

static void plane_storage_before_dispatch(VkExec *ex, const VkPipeInfo *info, const VkDescSlot *slots) {
    DrawCtx *cx = ex->dc;
    if (info->pool || !vk_native_plane_bounds() || !vk_native_plane_read_possible() || ex->tonemap_extent.width ||
        vk_dlaa_swap_img) return;
    for (uint32_t j = 0, index = 0; j < info->n_bindings; ++j) {
        const VkPipeBinding *b = &info->bindings[j];
        const uint32_t at = index;
        index += b->count ? b->count : 1;
        const GfxShaderRes *r = b->res;
        if (!r || b->stage != GFX_STAGE_CS || r->pool || r->type != 3 || b->count > 1 ||
            b->kind != GFX_RES_IMG || b->type != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
            r->slot < 0 || r->slot >= 32 || !(r->flags & 4) ||
            cx->plane_storage_count == sizeof cx->plane_storage / sizeof cx->plane_storage[0]) continue;
        const uint64_t handle = ex->img[NVN_STAGE_CS][r->slot];
        const VkImage image = cx->bind_images[at];
        const VkDescriptorImageInfo *actual = &slots[at].image;
        if (!handle || !image || !actual->imageView || actual->imageLayout != VK_IMAGE_LAYOUT_GENERAL ||
            cx->native_output.plane.plane.recipe.image == image) continue;

        // A retained original compute writer already owns this descriptor's publication.
        uint32_t selected = 0;
        while (selected < cx->compute_write_count && cx->compute_writes[selected].write.plane.recipe.image != image)
            selected++;
        if (selected < cx->compute_write_count) continue;

        vk_texture_lock();
        const ViewNode *view = views_by_image.klen ? nvn_hm_get(&views_by_image, &image) : NULL;
        while (view && view->view != actual->imageView) view = view->next;
        int eligible = view && view->k.type == VK_IMAGE_VIEW_TYPE_2D && view->k.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
            !view->k.level0 && view->k.levels == 1 && !view->k.layer0 && view->k.layers == 1;
        VkImageSubresourceRange range = eligible ? (VkImageSubresourceRange){view->k.aspect, 0, 1, 0, 1} :
                                                   (VkImageSubresourceRange){0};
        vk_texture_unlock();
        if (eligible && vk_texture_plane_storage_prepare(NVN_HANDLE_TEX(handle), image, range, ex->fence,
                                                        &cx->plane_storage[cx->plane_storage_count]))
            cx->plane_storage_count++;
    }
}
