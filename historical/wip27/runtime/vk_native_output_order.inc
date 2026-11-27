// Follow one retained native output through every later original declaration. Pending and unknown
// effects close eligibility without claiming that their Vulkan commands changed texels.
enum { NATIVE_OUTPUT_WATCHES = 8 };
typedef struct {
    RcInterval mapped;
    RcRegistryPosition writer, blocked;
    VkImage image;
    uint64_t owner, batch, topology;
    VkNativeEffectResult reason;
    VkNativeOutputReason observed;
} NativeOutputWatch;
static NativeOutputWatch native_output_watches[NATIVE_OUTPUT_WATCHES];
static RcRegistryPosition native_effect_cursor;
static int native_effect_gapped;
static int native_output_watching;

int vk_native_output_read_possible(void) {
    return __atomic_load_n(&native_output_watching, __ATOMIC_ACQUIRE);
}

static int native_output_block(NativeOutputWatch *watch, RcRegistryPosition at, VkNativeEffectResult reason) {
    if (!watch->blocked.scene || rc_registry_position_compare(at, watch->blocked) < 0) {
        watch->blocked = at;
        watch->reason = reason;
        watch->observed = (VkNativeOutputReason){
            .writer = watch->writer, .writer_image = watch->image, .writer_batch = watch->batch,
            .blocked = at, .reason = reason,
        };
        return 1;
    }
    return 0;
}

static void native_output_observe(NativeOutputWatch *watch, RcRegistryPosition at, const VkNativeEffectSet *effects) {
    if (!watch->owner || rc_registry_position_compare(at, watch->writer) <= 0) return;
    // Only an earlier declaration can replace the recorded blocker.
    if (watch->blocked.scene && rc_registry_position_compare(at, watch->blocked) >= 0) return;
    if (effects->topology != watch->topology) native_output_block(watch, at, VK_NATIVE_EFFECT_TOPOLOGY);
    else if (effects->unknown) {
        if (native_output_block(watch, at, VK_NATIVE_EFFECT_UNKNOWN)) {
            watch->observed.opcode = effects->observed_opcode;
            watch->observed.roles = VN_OUT_OBS_OPAQUE;
        }
    }
    else for (uint32_t i = 0; i < effects->count; ++i)
        if (rc_range_overlap(watch->mapped.range, effects->extents[i].range)) {
            if (native_output_block(watch, at, VK_NATIVE_EFFECT_CONFLICT)) {
                const VkNativeEffectExtent *ext = &effects->extents[i];
                watch->observed.affected = ext->range;
                watch->observed.affected_image = ext->image;
                watch->observed.opcode = effects->observed_opcode;
                watch->observed.roles = ext->observed_roles;
                watch->observed.slot = ext->slot;
            }
            break;
        }
}

static void native_output_cut(RcRegistryPosition at, const VkNativeEffectSet *effects) {
    uint64_t expected = native_effect_cursor.scene == at.scene ? native_effect_cursor.ordinal + 2 : 3;
    if (at.ordinal != expected) native_effect_gapped = 1;
    if (rc_registry_position_compare(native_effect_cursor, at) < 0) native_effect_cursor = at;
    if (!vk_native_output_read_possible()) return;
    for (unsigned i = 0; i < NATIVE_OUTPUT_WATCHES; ++i) {
        NativeOutputWatch *watch = &native_output_watches[i];
        native_output_observe(watch, at, effects);
        if (native_effect_gapped && watch->owner && rc_registry_position_compare(at, watch->writer) > 0)
            native_output_block(watch, at, VK_NATIVE_EFFECT_UNSEALED);
    }
}

static void native_output_state_cut(RcRegistryPosition first, uint32_t count, const VkNativeEffectSet *effects) {
    const uint64_t expected = native_effect_cursor.scene == first.scene ? native_effect_cursor.ordinal + 2 : 3;
    if (count == 1 || expected != first.ordinal || native_effect_gapped) {
        for (uint32_t i = 0; i < count; ++i, first.ordinal += 2) native_output_cut(first, effects);
        return;
    }
    RcRegistryPosition last = {first.scene, first.ordinal + 2ull * (count - 1)};
    if (vk_native_output_read_possible()) {
        for (unsigned i = 0; i < NATIVE_OUTPUT_WATCHES; ++i) {
            NativeOutputWatch *watch = &native_output_watches[i];
            if (!watch->owner || rc_registry_position_compare(last, watch->writer) <= 0) continue;
            RcRegistryPosition cut = first;
            if (rc_registry_position_compare(first, watch->writer) <= 0) cut.ordinal = watch->writer.ordinal + 2;
            native_output_observe(watch, cut, effects);
        }
    }
    native_effect_cursor = last;
}

int vk_native_output_watch(RcInterval mapped, RcRegistryPosition at, VkImage image, uint64_t owner, uint64_t batch) {
    if (!mapped.mapping || !owner || !batch || !image) return 0;
    plat_mutex_lock(&native_effect_lock);
    int ready = 0;
    if (at.scene == native_effect_scene && native_effect_cursor.scene == at.scene &&
        native_effect_cursor.ordinal >= at.ordinal && !native_effect_gapped &&
        native_effect_cursor.ordinal - at.ordinal < 2 * NATIVE_EFFECT_HISTORY) {
        // A bounded collision only expires an older proof. The newer proof remains tied to its native birth.
        NativeOutputWatch *watch = &native_output_watches[owner % NATIVE_OUTPUT_WATCHES];
        if (!watch->owner || rc_registry_position_compare(watch->writer, at) <= 0) {
            *watch = (NativeOutputWatch){.mapped = mapped, .writer = at, .image = image, .owner = owner, .batch = batch,
                .topology = vk_native_effect_topology()};
            for (uint64_t ordinal = at.ordinal + 2; ordinal <= native_effect_cursor.ordinal; ordinal += 2) {
                const uint32_t i = (uint32_t)((ordinal / 2) % NATIVE_EFFECT_HISTORY);
                RcRegistryPosition later = {at.scene, ordinal};
                native_effect_slot(i);
                if (native_effect_history[i].epoch != native_effect_epoch || native_effect_history[i].ordinal != ordinal)
                    native_output_block(watch, later, VK_NATIVE_EFFECT_UNSEALED);
                else native_output_observe(watch, later, &native_effect_history[i].effects);
            }
            __atomic_store_n(&native_output_watching, 1, __ATOMIC_RELEASE);
            ready = 1;
        }
    }
    plat_mutex_unlock(&native_effect_lock);
    return ready;
}

static void native_output_unbounded(void) {
    for (unsigned i = 0; i < NATIVE_OUTPUT_WATCHES; ++i)
        if (native_output_watches[i].owner)
            native_output_block(&native_output_watches[i], native_output_watches[i].writer, VK_NATIVE_EFFECT_UNKNOWN);
}

void vk_native_output_revoke(VkImage image, RcRegistryPosition at) {
    if (!vk_native_output_read_possible()) return;
    plat_mutex_lock(&native_effect_lock);
    for (unsigned i = 0; i < NATIVE_OUTPUT_WATCHES; ++i) {
        NativeOutputWatch *watch = &native_output_watches[i];
        if (!watch->owner || watch->image != image) continue;
        if (!rc_registry_position_valid(at)) {
            native_output_block(watch, watch->writer, VK_NATIVE_EFFECT_UNKNOWN);
        } else {
            at.ordinal |= 1;
            if (rc_registry_position_compare(at, watch->writer) > 0) {
                native_output_block(watch, at, VK_NATIVE_EFFECT_CONFLICT);
                if (!rc_registry_position_compare(at, watch->blocked))
                    watch->observed.actual_same_image = 1;
            }
        }
    }
    plat_mutex_unlock(&native_effect_lock);
}


// A blocker may be declared before its recording callback. Keep its place even when disposition is unavailable.
static const NativeOutputWatch *native_output_find(RcInterval mapped, RcRegistryPosition end) {
    const NativeOutputWatch *found = NULL;
    for (unsigned i = 0; i < NATIVE_OUTPUT_WATCHES; ++i) {
        const NativeOutputWatch *watch = &native_output_watches[i];
        if (watch->mapped.mapping != mapped.mapping || !rc_range_equal(watch->mapped.range, mapped.range) ||
            rc_registry_position_compare(watch->writer, end) >= 0) continue;
        if (!found || rc_registry_position_compare(found->writer, watch->writer) < 0) found = watch;
    }
    return found;
}

int vk_native_output_reason_read(RcInterval mapped, RcRegistryPosition end, VkNativeOutputReason *reason) {
    if (!mapped.mapping || !rc_registry_position_valid(end)) return 0;
    plat_mutex_lock(&native_effect_lock);
    const NativeOutputWatch *watch = native_output_find(mapped, end);
    if (watch) {
        if (watch->blocked.scene && rc_registry_position_compare(watch->blocked, end) <= 0)
            *reason = watch->observed;
        else *reason = (VkNativeOutputReason){.writer = watch->writer, .writer_batch = watch->batch,
                                             .writer_image = watch->image, .reason = VK_NATIVE_EFFECT_READY};
    }
    plat_mutex_unlock(&native_effect_lock);
    return watch != NULL;
}

int vk_native_output_reason_record_needed(RcRegistryPosition at) {
    if (!vk_native_output_read_possible()) return 0;
    int match = 0;
    plat_mutex_lock(&native_effect_lock);
    for (unsigned i = 0; !match && i < NATIVE_OUTPUT_WATCHES; ++i)
        match = !rc_registry_position_compare(at, native_output_watches[i].blocked);
    plat_mutex_unlock(&native_effect_lock);
    return match;
}

void vk_native_output_reason_record(RcRegistryPosition at, uint64_t batch, int emitted) {
    plat_mutex_lock(&native_effect_lock);
    for (unsigned i = 0; i < NATIVE_OUTPUT_WATCHES; ++i) {
        NativeOutputWatch *watch = &native_output_watches[i];
        if (rc_registry_position_compare(at, watch->blocked)) continue;
        watch->observed.record_seen = 1;
        watch->observed.emitted |= emitted;
        if (batch) watch->observed.block_batch = batch;
    }
    plat_mutex_unlock(&native_effect_lock);
}

VkNativeEffectResult vk_native_output_candidate(RcInterval mapped, RcRegistryPosition end, RcRegistryPosition *writer,
    VkImage *image, uint64_t *owner, uint64_t *batch) {
    if (!mapped.mapping || !rc_registry_position_valid(end) || !(end.ordinal & 1) ||
        !rc_registry_position_open(rc_registry_runtime(), end)) return VK_NATIVE_EFFECT_UNSEALED;
    plat_mutex_lock(&native_effect_lock);
    VkNativeEffectResult result = VK_NATIVE_EFFECT_NO_EXACT_WRITER;
    const NativeOutputWatch *found = native_output_find(mapped, end);
    if (found) {
        if (found->blocked.scene && rc_registry_position_compare(found->blocked, end) <= 0) result = found->reason;
        else if (found->topology != vk_native_effect_topology()) result = VK_NATIVE_EFFECT_TOPOLOGY;
        else if (end.scene != native_effect_cursor.scene || end.ordinal > native_effect_cursor.ordinal || native_effect_gapped ||
                 native_effect_poison == native_effect_epoch) result = VK_NATIVE_EFFECT_UNSEALED;
        else {
            *writer = found->writer;
            *image = found->image;
            *owner = found->owner;
            *batch = found->batch;
            result = VK_NATIVE_EFFECT_READY;
        }
    }
    plat_mutex_unlock(&native_effect_lock);
    return result;
}
