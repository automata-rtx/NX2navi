static int native_output_read_matches(const VkPipeInfo *info, const VkBindRecipe *recipe, const VkPipeBinding *binding) {
    // binding_recipe matches the full ordered interface before sharing a recipe across pipelines.
    // Use its index through the live pipeline because that pipeline may own another binding array.
    if (recipe) return recipe->native_output_op && &info->bindings[recipe->native_output_op - 1] == binding;
    return vk_bind_recipe_native_output_binding(binding);
}

enum { VN_READ_READY, VN_READ_FEEDBACK, VN_READ_TONEMAP, VN_READ_SUBSTITUTION,
       VN_READ_NO_OUTPUT, VN_READ_LAYOUT };
static _Thread_local unsigned native_output_bind_outcome;

static unsigned native_output_read_path(VkExec *ex, const VkPipeInfo *info, const VkBindRecipe *recipe) {
    if (info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS) return VN_READ_LAYOUT;
    if (ex->nfbl) return VN_READ_FEEDBACK;
    if (ex->tonemap_extent.width) return VN_READ_TONEMAP;
    if (vk_dlaa_swap_img) return VN_READ_SUBSTITUTION;
    if (!vk_native_output_read_possible()) return VN_READ_NO_OUTPUT;
    if (recipe) return recipe->native_output_op ? VN_READ_READY : VN_READ_LAYOUT;
    for (uint32_t j = 0; j < info->n_bindings; ++j)
        if (vk_bind_recipe_native_output_binding(&info->bindings[j])) return VN_READ_READY;
    return VN_READ_LAYOUT;
}

static int native_output_read_bind(VkExec *ex, const VkPipeBinding *binding, uint64_t handle, uint32_t index,
                                   VkDescriptorImageInfo *out) {
    const RcRegistryPosition read = vk_exec_resource_position();
    VkNativeOutputVersion selected;
    view_t view;
    int has_view;
    VkNativeEffectResult reason;
    int found = vk_texture_native_output_read_locked(NVN_HANDLE_TEX(handle), read, ex->fence, &selected,
                                                     &view, &has_view, &reason);
    if (vk_gpu_output_observer_on())
        native_output_bind_outcome = found > 0 ? 1 : !found ? 2 : 3 + (unsigned)reason;
    if (found <= 0) {        if (found < 0 && rt_knob("NATIVE_CUSTODY_LOG", "0")) {
            static uint64_t windows[VK_NATIVE_EFFECT_NO_EXACT_WRITER + 1];
            const uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), window = f / 120 + 1;
            static const char *const names[] = {"not-handed-or-incomplete", "journal-gap", "mapping-changed",
                                                 "opaque-output", "canonical-overlap", "no-qualified-writer"};
            if (__atomic_exchange_n(&windows[reason], window, __ATOMIC_RELAXED) != window)
                rt_log("resource-core native-output consumer qualification reason=%s frame=%llu program=%llu "
                       "scene=%llu ordinal=%llu", names[reason], (unsigned long long)f,
                       (unsigned long long)(ex->prog ? ex->prog->serial : 0),
                       (unsigned long long)read.scene, (unsigned long long)read.ordinal);
        }
        return 0;
    }
    VkImageView native = get_view(ex, &selected.target.recipe, &view, has_view, binding->res->type, 0);
    if (!native) {
        if (vk_gpu_output_observer_on()) native_output_bind_outcome = 9;
        return 0;
    }
    VkSampler sampler = binding->res->separate ? VK_NULL_HANDLE : vk_sampler_by_id_locked((int)(handle >> 20 & 0xfff));
    if (!binding->res->separate && !sampler) sampler = Z.samp;
    *out = (VkDescriptorImageInfo){sampler, native, VK_IMAGE_LAYOUT_GENERAL};
    ex->dc->bind_images[index] = selected.target.image;
    ex->dc->native_output_read = (struct NativeOutputRead){.position = read, .version = selected, .view = native, .fate = found};
    return 1;
}

static void native_output_read_issued(VkExec *ex) {
    const struct NativeOutputRead r = ex->dc->native_output_read;
    if (!r.view || rc_registry_position_compare(r.position, vk_exec_resource_position())) return;
    ex->dc->native_output_read.view = VK_NULL_HANDLE;
    if (!rt_knob("NATIVE_CUSTODY_LOG", "0")) return;
    static uint64_t sampled;
    const uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    const uint64_t window = f / 120 + 1;
    if (__atomic_exchange_n(&sampled, window, __ATOMIC_RELAXED) == window) return;
    static const char *const fates[] = {"invalid", "active", "handed", "completed"};
    const VkNativeOutputVersion *v = &r.version;
    rt_log("resource-core native-output sample-issued strategy=retained-native frame=%llu scene=%llu ordinal=%llu set=1 binding=5 "
           "format=122 image=%#llx view=%#llx native_owner=%llu producer_scene=%llu producer_ordinal=%llu "
           "producer_batch=%llu mapping=%llu consumer_fence=%llu producer_fence=%llu producer_fate=%s "
           "producer_program=%llu producer_view=%#llx backing=%llu content_epoch=%llu width=%u height=%u full=%d "
           "c0_offset=%llu c0_bytes=%llu max_x=%d max_y=%d origin_x=%d origin_y=%d",
           (unsigned long long)f, (unsigned long long)r.position.scene, (unsigned long long)r.position.ordinal,
           (unsigned long long)(uintptr_t)v->target.image, (unsigned long long)(uintptr_t)r.view,
           (unsigned long long)v->target.owner, (unsigned long long)v->position.scene,
           (unsigned long long)v->position.ordinal, (unsigned long long)v->batch,
           (unsigned long long)v->target.interval.mapping, (unsigned long long)ex->fence,
           (unsigned long long)v->fence, fates[r.fate], (unsigned long long)v->program,
           (unsigned long long)(uintptr_t)v->view, (unsigned long long)v->target.interval.range.backing,
           (unsigned long long)v->target.content_epoch, v->coverage.width, v->coverage.height, v->coverage.full,
           (unsigned long long)v->packet.offset, (unsigned long long)v->packet.range,
           v->words[0], v->words[1], v->words[2], v->words[3]);
}
