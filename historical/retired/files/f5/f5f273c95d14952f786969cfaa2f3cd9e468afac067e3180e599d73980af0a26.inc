// Retain the ordered declarations only within the live recorder. Losing a position declines the native cut.
enum { NATIVE_EFFECT_HISTORY = 4096 };
static PlatMutex native_effect_lock = PLAT_MUTEX_INIT;
static uint64_t native_effect_scene, native_effect_epoch, native_effect_poison;
static struct {
    uint64_t epoch, ordinal;
    VkNativeEffectSet effects;
} native_effect_history[NATIVE_EFFECT_HISTORY];

#include "vk_native_output_order.inc"

void vk_native_effect_begin(uint64_t scene) {
    plat_mutex_lock(&native_effect_lock);
    if (++native_effect_epoch == 0) rt_fatal("vk: native effect recorder identity exhausted");
    if (native_effect_scene && scene <= native_effect_scene)
        for (unsigned i = 0; i < NATIVE_OUTPUT_WATCHES; ++i)
            if (native_output_watches[i].owner)
                native_output_block(&native_output_watches[i], native_output_watches[i].writer, VK_NATIVE_EFFECT_UNSEALED);
    native_effect_scene = scene;
    native_effect_poison = 0;
    native_effect_gapped = 0;
    native_effect_cursor = (RcRegistryPosition){0};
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
        native_output_cut(output, effects);
    } else if (vk_native_output_read_possible()) native_output_unbounded();
    plat_mutex_unlock(&native_effect_lock);
}

void vk_native_effect_unordered(RcRegistryPosition at) {
    plat_mutex_lock(&native_effect_lock);
    if (!rc_registry_position_valid(at) || at.scene != native_effect_scene || at.ordinal == UINT64_MAX) {
        native_effect_poison = native_effect_epoch;
        native_output_unbounded();
    } else {
        uint64_t output = at.ordinal | 1;
        uint32_t slot = (uint32_t)((output / 2) % NATIVE_EFFECT_HISTORY);
        if (native_effect_history[slot].epoch != native_effect_epoch || native_effect_history[slot].ordinal != output)
            native_effect_poison = native_effect_epoch;
        else native_effect_history[slot].effects.unknown = 1;
        for (unsigned i = 0; i < NATIVE_OUTPUT_WATCHES; ++i)
            if (native_output_watches[i].owner &&
                rc_registry_position_compare(at, native_output_watches[i].writer) > 0)
                native_output_block(&native_output_watches[i], at, VK_NATIVE_EFFECT_UNKNOWN);
    }
    plat_mutex_unlock(&native_effect_lock);
}

const char *vk_native_effect_plane_decline(RcInterval mapped, RcRegistryPosition output) {
    if (!mapped.mapping || !(output.ordinal & 1) || !rc_registry_position_open(rc_registry_runtime(), output))
        return "effect-cut";
    plat_mutex_lock(&native_effect_lock);
    const uint32_t slot = (uint32_t)((output.ordinal / 2) % NATIVE_EFFECT_HISTORY);
    const VkNativeEffectSet *set = &native_effect_history[slot].effects;
    const char *reason = "effect-declaration-missing";
    if (output.scene != native_effect_scene || native_effect_poison == native_effect_epoch ||
        native_effect_history[slot].epoch != native_effect_epoch || native_effect_history[slot].ordinal != output.ordinal)
        reason = "effect-history";
    else if (set->unknown) reason = "effect-opaque";
    else if (set->topology != vk_native_effect_topology()) reason = "effect-topology";
    else {
        for (uint32_t i = 0; i < set->count; ++i) {
            const VkNativeEffectExtent *e = &set->extents[i];
            if (!rc_range_overlap(e->range, mapped.range)) continue;
            if (!reason || e->kind != RC_REGISTRY_IMAGE || e->mapping != mapped.mapping || e->address != mapped.address ||
                !rc_range_equal(e->range, mapped.range)) { reason = "effect-competing-extent"; break; }
            reason = NULL;
        }
    }
    plat_mutex_unlock(&native_effect_lock);
    return reason;
}

int vk_native_effect_plane_check(RcInterval mapped, RcRegistryPosition output) {
    return vk_native_effect_plane_decline(mapped, output) == NULL;
}

VkNativeEffectResult vk_native_effect_writer_check(RcSourceRange target, RcRegistryPosition output,
    VkImage image, uint32_t storage_slot) {
    if (!rc_range_valid(target) || !rc_registry_position_valid(output) || !(output.ordinal & 1) ||
        !image || !storage_slot || !rc_registry_position_open(rc_registry_runtime(), output)) return VK_NATIVE_EFFECT_UNSEALED;
    plat_mutex_lock(&native_effect_lock);
    const uint32_t slot = (uint32_t)((output.ordinal / 2) % NATIVE_EFFECT_HISTORY);
    const VkNativeEffectSet *effects = &native_effect_history[slot].effects;
    VkNativeEffectResult result = VK_NATIVE_EFFECT_UNSEALED;
    if (output.scene == native_effect_scene && native_effect_poison != native_effect_epoch &&
        native_effect_history[slot].epoch == native_effect_epoch && native_effect_history[slot].ordinal == output.ordinal) {
        result = effects->topology != vk_native_effect_topology() ? VK_NATIVE_EFFECT_TOPOLOGY :
            effects->unknown ? VK_NATIVE_EFFECT_UNKNOWN : VK_NATIVE_EFFECT_NO_EXACT_WRITER;
        if (result == VK_NATIVE_EFFECT_NO_EXACT_WRITER) {
            for (uint32_t i = 0; i < effects->count; ++i) {
                const VkNativeEffectExtent *extent = &effects->extents[i];
                if (!rc_range_overlap(target, extent->range)) continue;
                if (result != VK_NATIVE_EFFECT_NO_EXACT_WRITER || extent->image != image ||
                    extent->slot != storage_slot || !rc_range_equal(target, extent->range)) {
                    result = VK_NATIVE_EFFECT_CONFLICT;
                    break;
                }
                result = VK_NATIVE_EFFECT_READY;
            }
        }
    }
    plat_mutex_unlock(&native_effect_lock);
    return result;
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
