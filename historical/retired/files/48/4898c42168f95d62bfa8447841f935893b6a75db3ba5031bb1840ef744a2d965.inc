// Retain the ordered declarations only within the live recorder. Losing a position declines the native cut.
enum { NATIVE_EFFECT_HISTORY = 4096 };
static PlatMutex native_effect_lock = PLAT_MUTEX_INIT;
static uint64_t native_effect_scene, native_effect_epoch, native_effect_poison;
static struct {
    uint64_t epoch, ordinal;
    VkNativeEffectSet effects;
} native_effect_history[NATIVE_EFFECT_HISTORY];

void vk_native_effect_begin(uint64_t scene) {
    plat_mutex_lock(&native_effect_lock);
    if (++native_effect_epoch == 0) rt_fatal("vk: native effect recorder identity exhausted");
    native_effect_scene = scene;
    native_effect_poison = 0;
    plat_mutex_unlock(&native_effect_lock);
}

void vk_native_effect_publish(RcRegistryPosition output, const VkNativeEffectSet *effects) {
    if (!rc_registry_position_valid(output) || !(output.ordinal & 1)) return;
    plat_mutex_lock(&native_effect_lock);
    if (output.scene == native_effect_scene) {
        uint32_t slot = (uint32_t)((output.ordinal / 2) % NATIVE_EFFECT_HISTORY);
        native_effect_history[slot].epoch = native_effect_epoch;
        native_effect_history[slot].ordinal = output.ordinal;
        native_effect_history[slot].effects = *effects;
    }
    plat_mutex_unlock(&native_effect_lock);
}

void vk_native_effect_unordered(RcRegistryPosition at) {
    plat_mutex_lock(&native_effect_lock);
    if (!rc_registry_position_valid(at) || at.scene != native_effect_scene || at.ordinal == UINT64_MAX) {
        native_effect_poison = native_effect_epoch;
    } else {
        uint64_t output = at.ordinal | 1;
        uint32_t slot = (uint32_t)((output / 2) % NATIVE_EFFECT_HISTORY);
        if (native_effect_history[slot].epoch != native_effect_epoch || native_effect_history[slot].ordinal != output)
            native_effect_poison = native_effect_epoch;
        else native_effect_history[slot].effects.unknown = 1;
    }
    plat_mutex_unlock(&native_effect_lock);
}

VkNativeEffectResult vk_native_effect_check(RcSourceRange target, RcRegistryPosition initialized,
    RcRegistryPosition last_output, RcRegistryPosition writer, VkImage writer_image, uint32_t writer_slot) {
    if (!rc_range_valid(target) || !rc_registry_position_valid(initialized) || !rc_registry_position_valid(last_output) ||
        initialized.scene != last_output.scene || writer.scene != initialized.scene ||
        !(initialized.ordinal & 1) || !(last_output.ordinal & 1) || !(writer.ordinal & 1) ||
        initialized.ordinal >= writer.ordinal || writer.ordinal > last_output.ordinal ||
        last_output.ordinal - initialized.ordinal >= 2 * NATIVE_EFFECT_HISTORY ||
        !rc_registry_position_open(rc_registry_runtime(), last_output)) return VK_NATIVE_EFFECT_UNSEALED;
    plat_mutex_lock(&native_effect_lock);
    if (last_output.scene != native_effect_scene || native_effect_poison == native_effect_epoch) {
        plat_mutex_unlock(&native_effect_lock);
        return VK_NATIVE_EFFECT_UNSEALED;
    }
    const uint64_t topology = vk_native_effect_topology();
    int matched = 0;
    VkNativeEffectResult status = VK_NATIVE_EFFECT_READY;
    for (uint64_t ordinal = initialized.ordinal + 2;; ordinal += 2) {
        uint32_t slot = (uint32_t)((ordinal / 2) % NATIVE_EFFECT_HISTORY);
        if (native_effect_history[slot].epoch != native_effect_epoch || native_effect_history[slot].ordinal != ordinal) {
            status = VK_NATIVE_EFFECT_UNSEALED;
            break;
        }
        const VkNativeEffectSet *effects = &native_effect_history[slot].effects;
        if (effects->topology != topology) { status = VK_NATIVE_EFFECT_TOPOLOGY; break; }
        if (effects->unknown) { status = VK_NATIVE_EFFECT_UNKNOWN; break; }
        for (uint32_t i = 0; i < effects->count; ++i) {
            const VkNativeEffectExtent *extent = &effects->extents[i];
            if (!rc_range_overlap(target, extent->range)) continue;
            if (ordinal == writer.ordinal && extent->image == writer_image && extent->slot == writer_slot &&
                rc_range_equal(extent->range, target) && !matched) matched = 1;
            else { status = VK_NATIVE_EFFECT_CONFLICT; break; }
        }
        if (status != VK_NATIVE_EFFECT_READY || ordinal == last_output.ordinal) break;
    }
    plat_mutex_unlock(&native_effect_lock);
    return status == VK_NATIVE_EFFECT_READY && !matched ? VK_NATIVE_EFFECT_NO_EXACT_WRITER : status;
}
