static int native_output_read_binding(const VkPipeBinding *binding) {
    const GfxShaderRes *r = binding->res;
    return binding->stage == GFX_STAGE_FS && binding->set == 1 && binding->binding == 5 &&
        binding->kind == GFX_RES_TEX && (binding->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
        binding->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) && binding->count <= 1 &&
        r && !r->pool && r->type == 3 && r->slot >= 0 && r->slot < 128;
}

static int native_output_read_candidate(VkExec *ex, const VkPipeInfo *info) {
    if (info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS || ex->nfbl ||
        ex->tonemap_extent.width || vk_dlaa_swap_img || !vk_native_output_read_possible()) return 0;
    for (uint32_t j = 0; j < info->n_bindings; ++j)
        if (native_output_read_binding(&info->bindings[j])) return 1;
    return 0;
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
    if (found <= 0) {
        if (found < 0 && rt_knob("NATIVE_CUSTODY_LOG", "0")) {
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
    if (!native) return 0;
    VkSampler sampler = binding->res->separate ? VK_NULL_HANDLE : vk_sampler_by_id_locked((int)(handle >> 20 & 0xfff));
    if (!binding->res->separate && !sampler) sampler = Z.samp;
    *out = (VkDescriptorImageInfo){sampler, native, VK_IMAGE_LAYOUT_GENERAL};
    ex->dc->bind_images[index] = selected.target.image;
    ex->dc->native_output_read = (struct NativeOutputRead){.position = read, .version = selected, .view = native};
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
    rt_log("resource-core native-output sample-issued strategy=retained-native frame=%llu scene=%llu ordinal=%llu set=1 binding=5 "
           "format=122 image=%#llx view=%#llx native_owner=%llu producer_scene=%llu producer_ordinal=%llu "
           "producer_batch=%llu mapping=%llu",
           (unsigned long long)f, (unsigned long long)r.position.scene, (unsigned long long)r.position.ordinal,
           (unsigned long long)(uintptr_t)r.version.target.image, (unsigned long long)(uintptr_t)r.view,
           (unsigned long long)r.version.target.owner, (unsigned long long)r.version.position.scene,
           (unsigned long long)r.version.position.ordinal, (unsigned long long)r.version.batch,
           (unsigned long long)r.version.target.interval.mapping);
}
