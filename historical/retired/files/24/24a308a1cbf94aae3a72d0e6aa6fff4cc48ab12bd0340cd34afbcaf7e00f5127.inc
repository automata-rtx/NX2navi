static int effect_target_projection(EffectDeclaration *d, VkExec *ex) {
    VkNativeEffectSet *effects = d->native_effects;
    DrawTargetProjection *saved = &ex->dc->target_projection;
    DrawTargetRange ranges[9];
    uint32_t count = 0;
    for (int i = 0; i <= 8; ++i) {
        const tex_t *target = i == 8 ? ex->rt.depth : i < ex->rt.n ? ex->rt.color[i] : NULL;
        if (!target || !target->L.size) continue;
        const uint64_t addr = (uintptr_t)target->mem, size = target->L.size;
        if (!nvn_gpu_only(addr) || size - 1 > UINT64_MAX - addr || !nvn_gpu_only(addr + size - 1))
            return 0;
        ranges[count++] = (DrawTargetRange){addr, size};
    }
    if (!count) return 1;
    if (saved->topology == effects->topology && saved->target_count == count &&
        !memcmp(saved->targets, ranges, count * sizeof ranges[0]) &&
        vk_native_effect_topology_current(effects->topology)) {
        effects->count = saved->extent_count;
        memcpy(effects->extents, saved->extents, saved->extent_count * sizeof effects->extents[0]);
        VkNativeEffectOrigins *origins = effects->origins;
        for (uint32_t i = 0; i < count; ++i)
            origins->items[i] = (VkNativeEffectOrigin){ranges[i].address, ranges[i].size,
                VK_NULL_HANDLE, 0, RC_REGISTRY_IMAGE, VN_OUT_OBS_IMAGE};
        origins->count = count;
        return 1;
    }
    for (uint32_t i = 0; i < count; ++i)
        vk_native_effect_note_typed(effects, ranges[i].address, ranges[i].size, VK_NULL_HANDLE,
                                    0, RC_REGISTRY_IMAGE, VN_OUT_OBS_IMAGE);
    // Each projection checked this revision while holding the pool lock. If any check failed,
    // the conservative declaration must reach the registry without replacing a valid template.
    if (!effects->unknown) {
        saved->topology = effects->topology;
        saved->target_count = count;
        saved->extent_count = effects->count;
        memcpy(saved->targets, ranges, count * sizeof ranges[0]);
        memcpy(saved->extents, effects->extents, effects->count * sizeof effects->extents[0]);
    }
    return 1;
}


