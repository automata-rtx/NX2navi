enum { NATIVE_EFFECT_HISTORY = 4096 };
static PlatMutex native_effect_lock = PLAT_MUTEX_INIT;
static uint64_t native_effect_scene, native_effect_epoch, native_effect_poison;
static uint64_t native_effect_publication;
typedef struct {
    uint64_t epoch, ordinal, publication;
    VkNativeEffectSet effects;
    VkNativeEffectOrigins origins;
} NativeEffectDeclaration;
static NativeEffectDeclaration native_effect_history[NATIVE_EFFECT_HISTORY];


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


static void native_output_unbounded(void) {
    for (unsigned i = 0; i < NATIVE_OUTPUT_WATCHES; ++i)
        if (native_output_watches[i].owner)
            native_output_block(&native_output_watches[i], native_output_watches[i].writer, VK_NATIVE_EFFECT_UNKNOWN);
}


void vk_native_effect_publish(RcRegistryPosition output, const VkNativeEffectSet *effects) {
    if (!rc_registry_position_valid(output) || !(output.ordinal & 1)) return;
    plat_mutex_lock(&native_effect_lock);
    if (output.scene == native_effect_scene) {
        uint32_t slot = (uint32_t)((output.ordinal / 2) % NATIVE_EFFECT_HISTORY);
        NativeEffectDeclaration *declaration = &native_effect_history[slot];
        declaration->epoch = native_effect_epoch;
        declaration->ordinal = output.ordinal;
        declaration->publication = ++native_effect_publication;
        declaration->effects.topology = effects->topology;
        declaration->effects.count = effects->count;
        declaration->effects.unknown = effects->unknown;
        declaration->effects.observed_opcode = effects->observed_opcode;
        if (effects->count)
            memcpy(declaration->effects.extents, effects->extents, effects->count * sizeof effects->extents[0]);
        const VkNativeEffectOrigins *origins = effects->origins;
        declaration->origins.count = origins && !origins->overflow ? origins->count : 0;
        if (declaration->origins.count) memcpy(declaration->origins.items, origins->items,
            declaration->origins.count * sizeof origins->items[0]);
        native_output_cut(output, effects);
    } else if (vk_native_output_read_possible()) native_output_unbounded();
    plat_mutex_unlock(&native_effect_lock);
}


