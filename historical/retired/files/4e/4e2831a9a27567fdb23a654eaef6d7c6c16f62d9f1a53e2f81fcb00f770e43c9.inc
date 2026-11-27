uint64_t vk_native_effect_buffer_window(RcRegistryPosition first, RcRegistryPosition read,
    uint64_t topology, const RcSourceRange *ranges, uint64_t candidates) {
    if (!candidates || !rc_registry_position_valid(first) || !rc_registry_position_valid(read) ||
        (first.ordinal & 1) || (read.ordinal & 1) || first.scene != read.scene || first.ordinal > read.ordinal ||
        read.ordinal - first.ordinal >= 2 * NATIVE_EFFECT_HISTORY ||
        !rc_registry_position_open(rc_registry_runtime(), read)) return 0;
    plat_mutex_lock(&native_effect_lock);
    if (native_effect_scene != read.scene || native_effect_poison == native_effect_epoch ||
        topology != vk_native_effect_topology()) candidates = 0;
    for (uint64_t ordinal = first.ordinal + 1; candidates && ordinal < read.ordinal; ordinal += 2) {
        uint32_t slot = (uint32_t)((ordinal / 2) % NATIVE_EFFECT_HISTORY);
        const VkNativeEffectSet *effects = &native_effect_history[slot].effects;
        if (native_effect_history[slot].epoch != native_effect_epoch || native_effect_history[slot].ordinal != ordinal ||
            effects->topology != topology || effects->unknown) {
            candidates = 0;
            break;
        }
        for (uint32_t i = 0; i < effects->count; ++i)
            for (uint64_t bits = candidates; bits; bits &= bits - 1) {
                unsigned index = (unsigned)__builtin_ctzll(bits);
                if (rc_range_overlap(ranges[index], effects->extents[i].range))
                    candidates &= ~(UINT64_C(1) << index);
            }
    }
    plat_mutex_unlock(&native_effect_lock);
    return candidates;
}
