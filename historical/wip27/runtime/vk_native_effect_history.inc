// Retain the ordered declarations only within the live recorder. Losing a position declines the native cut.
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

// Empty declarations share topology and consecutive publication numbers. Keep their individual
// identities in a compact bitmap; expand a slot only when a caller needs a full declaration.
enum { STATE_BLOCK = 32 };
typedef struct {
    uint64_t epoch, base, publication, topology;
    uint32_t bits, named;
} NativeStateBlock;
// Two laps can be live in one block during a partial wrap. Only one bit per physical slot is authoritative.
static NativeStateBlock native_states[2][NATIVE_EFFECT_HISTORY / STATE_BLOCK];
static uint32_t native_state_opcodes[NATIVE_EFFECT_HISTORY];

static NativeEffectDeclaration *native_effect_slot(uint32_t slot) {
    NativeEffectDeclaration *entry = &native_effect_history[slot];
    unsigned bit = slot % STATE_BLOCK;
    const NativeStateBlock *block = &native_states[0][slot / STATE_BLOCK];
    if (!(block->bits & (UINT32_C(1) << bit))) block = &native_states[1][slot / STATE_BLOCK];
    if (block->bits & (UINT32_C(1) << bit)) {
        entry->epoch = block->epoch;
        entry->ordinal = block->base + 2 * bit + 1;
        entry->publication = block->publication + bit;
        entry->effects.topology = block->topology;
        entry->effects.origins = NULL;
        entry->effects.count = entry->effects.unknown = entry->origins.count = 0;
        entry->effects.observed_opcode = block->named & (UINT32_C(1) << bit) ? native_state_opcodes[slot] : UINT32_MAX;
    }
    return entry;
}

static void native_state_store(uint64_t ordinal, uint32_t count, const VkNativeEffectSet *effects) {
    while (count) {
        uint32_t slot = ordinal / 2 % NATIVE_EFFECT_HISTORY;
        unsigned lap = ordinal / 2 / NATIVE_EFFECT_HISTORY % 2;
        NativeStateBlock *block = &native_states[lap][slot / STATE_BLOCK];
        unsigned bit = slot % STATE_BLOCK;
        uint32_t n = count < STATE_BLOCK - bit ? count : STATE_BLOCK - bit;
        uint64_t base = ordinal - 2 * bit - 1;
        uint64_t publication = native_effect_publication + 1 - bit;
        if (block->epoch != native_effect_epoch || block->base != base ||
            block->publication != publication || block->topology != effects->topology) {
            // A partial ring wrap, reordered publication or a topology change can leave live
            // neighbors with the preceding identity. Preserve those before changing the block.
            if (block->epoch == native_effect_epoch)
                for (uint32_t bits = block->bits; bits; bits &= bits - 1)
                    native_effect_slot(slot - bit + (unsigned)__builtin_ctz(bits));
            *block = (NativeStateBlock){native_effect_epoch, base, publication, effects->topology, 0, 0};
        }
        uint32_t mask = (UINT32_MAX >> (STATE_BLOCK - n)) << bit;
        native_states[1 - lap][slot / STATE_BLOCK].bits &= ~mask;
        block->bits |= mask;
        if (effects->observed_opcode == UINT32_MAX) block->named &= ~mask;
        else {
            block->named |= mask;
            for (uint32_t i = 0; i < n; ++i) native_state_opcodes[slot + i] = effects->observed_opcode;
        }
        native_effect_publication += n;
        ordinal += 2ull * n;
        count -= n;
    }
}

// Return only consecutive, individually present, known-empty outputs at this exact order and topology.
static uint32_t native_state_run(uint64_t ordinal, uint64_t topology) {
    uint32_t slot = ordinal / 2 % NATIVE_EFFECT_HISTORY, bit = slot % STATE_BLOCK;
    const NativeStateBlock *block = &native_states[ordinal / 2 / NATIVE_EFFECT_HISTORY % 2][slot / STATE_BLOCK];
    if (block->epoch != native_effect_epoch || block->base != ordinal - 2 * bit - 1 ||
        block->topology != topology) return 0;
    uint32_t remaining = block->bits >> bit;
    return remaining == UINT32_MAX ? STATE_BLOCK : (uint32_t)__builtin_ctz(~remaining);
}

#include "vk_native_output_order.inc"

static void native_state_forget(uint32_t slot) {
    uint32_t keep = ~(UINT32_C(1) << (slot % STATE_BLOCK));
    native_states[0][slot / STATE_BLOCK].bits &= keep;
    native_states[1][slot / STATE_BLOCK].bits &= keep;
}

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

static void native_effect_publish_span(RcRegistryPosition output, const VkNativeEffectSet *effects, uint32_t count) {
    if (!rc_registry_position_valid(output) || !(output.ordinal & 1) || !count ||
        count - 1 > (UINT64_MAX - output.ordinal) / 2) return;
    plat_mutex_lock(&native_effect_lock);
    if (output.scene != native_effect_scene) {
        if (vk_native_output_read_possible()) native_output_unbounded();
        plat_mutex_unlock(&native_effect_lock);
        return;
    }
    if (!effects->count && !effects->unknown && (!effects->origins || !effects->origins->count)) {
        native_state_store(output.ordinal, count, effects);
        native_output_state_cut(output, count, effects);
        plat_mutex_unlock(&native_effect_lock);
        return;
    }
    for (uint32_t i = 0; i < count; ++i, output.ordinal += 2) {
        uint32_t slot = (uint32_t)((output.ordinal / 2) % NATIVE_EFFECT_HISTORY);
        native_state_forget(slot);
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
    }
    plat_mutex_unlock(&native_effect_lock);
}

void vk_native_effect_publish(RcRegistryPosition output, const VkNativeEffectSet *effects) {
    native_effect_publish_span(output, effects, 1);
}

void vk_native_effect_publish_state(RcRegistryPosition first, uint32_t count, uint32_t opcode) {
    VkNativeEffectSet effects = {.topology = vk_native_effect_topology(), .observed_opcode = opcode};
    native_effect_publish_span(first, &effects, count);
}

void vk_native_effect_unordered(RcRegistryPosition at) {
    plat_mutex_lock(&native_effect_lock);
    if (!rc_registry_position_valid(at) || at.scene != native_effect_scene || at.ordinal == UINT64_MAX) {
        native_effect_poison = native_effect_epoch;
        native_output_unbounded();
    } else {
        uint64_t output = at.ordinal | 1;
        uint32_t slot = (uint32_t)((output / 2) % NATIVE_EFFECT_HISTORY);
        native_effect_slot(slot);
        native_state_forget(slot);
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

static int native_effect_extents_equal(const VkNativeEffectSet *a, const VkNativeEffectSet *b) {
    if (a->count != b->count) return 0;
    unsigned matched = 0;
    for (uint32_t i = 0; i < a->count; ++i) {
        const VkNativeEffectExtent *x = &a->extents[i];
        uint32_t j = 0;
        for (; j < b->count; ++j) {
            const VkNativeEffectExtent *y = &b->extents[j];
            if (!(matched & (1u << j)) && x->image == y->image && x->slot == y->slot &&
                x->address == y->address && x->mapping == y->mapping && x->kind == y->kind &&
                x->observed_roles == y->observed_roles && rc_range_equal(x->range, y->range)) break;
        }
        if (j == b->count) return 0;
        matched |= 1u << j;
    }
    return 1;
}

static uint64_t native_effect_recheck(const VkNativeEffectSet *declared, const VkNativeEffectOrigins *origins) {
    VkNativeEffectSet current = {.topology = vk_native_effect_topology()};
    for (uint32_t i = 0; i < origins->count && !current.unknown; ++i) {
        const VkNativeEffectOrigin *origin = &origins->items[i];
        vk_native_effect_note_typed(&current, origin->address, origin->bytes, origin->image,
                                    origin->slot, origin->kind, origin->role);
    }
    return !current.unknown && current.topology == vk_native_effect_topology() &&
        native_effect_extents_equal(declared, &current) ? current.topology : 0;
}

static const char *native_effect_plane_match(const VkNativeEffectSet *set, RcInterval mapped) {
    int found = 0;
    for (uint32_t i = 0; i < set->count; ++i) {
        const VkNativeEffectExtent *e = &set->extents[i];
        if (!rc_range_overlap(e->range, mapped.range)) continue;
        if (found || e->kind != RC_REGISTRY_IMAGE || e->mapping != mapped.mapping || e->address != mapped.address ||
            !rc_range_equal(e->range, mapped.range)) return "effect-competing-extent";
        found = 1;
    }
    return found ? NULL : "effect-declaration-missing";
}

static int native_effect_at(const NativeEffectDeclaration *declaration, RcRegistryPosition output) {
    return output.scene == native_effect_scene && native_effect_poison != native_effect_epoch &&
        declaration->epoch == native_effect_epoch && declaration->ordinal == output.ordinal;
}

const char *vk_native_effect_plane_decline(RcInterval mapped, RcRegistryPosition output) {
    if (!mapped.mapping || !(output.ordinal & 1) || !rc_registry_position_open(rc_registry_runtime(), output))
        return "effect-cut";
    plat_mutex_lock(&native_effect_lock);
    const NativeEffectDeclaration *declaration = native_effect_slot((output.ordinal / 2) % NATIVE_EFFECT_HISTORY);
    const VkNativeEffectSet *set = &declaration->effects;
    const char *reason = !native_effect_at(declaration, output) ? "effect-history" :
        set->unknown ? "effect-opaque" : native_effect_plane_match(set, mapped);
    if (!reason && set->topology != vk_native_effect_topology()) {
        reason = "effect-topology";
        if (declaration->origins.count) {
            const uint64_t publication = declaration->publication;
            const VkNativeEffectSet saved = *set;
            VkNativeEffectOrigins origins = {.count = declaration->origins.count};
            memcpy(origins.items, declaration->origins.items, origins.count * sizeof origins.items[0]);
            plat_mutex_unlock(&native_effect_lock);

            // Compare the entire authored inventory at one pool generation. Keep the published declaration
            // immutable so range readers and the registry still see the original ordered effects.
            const uint64_t topology = native_effect_recheck(&saved, &origins);
            const int open = rc_registry_position_open(rc_registry_runtime(), output);

            plat_mutex_lock(&native_effect_lock);
            declaration = native_effect_slot((output.ordinal / 2) % NATIVE_EFFECT_HISTORY);
            if (!open) reason = "effect-cut";
            else if (!native_effect_at(declaration, output) || publication != declaration->publication)
                reason = "effect-history";
            else if (set->unknown) reason = "effect-opaque";
            else if (topology && topology == vk_native_effect_topology()) reason = NULL;
            if (!reason && rt_knob("PLACED_LIFECYCLE_TRACE", "0")) {
                static unsigned reports[2];
                const unsigned world = frame_step_world_us() >= 0;
                if (__atomic_fetch_add(&reports[world], 1, __ATOMIC_RELAXED) < 12)
                    rt_log("resource-core placed-lifecycle mapping-rechecked world=%u scene=%llu ordinal=%llu "
                           "origins=%u prior_topology=%llu topology=%llu", world, (unsigned long long)output.scene,
                           (unsigned long long)output.ordinal, origins.count, (unsigned long long)saved.topology,
                           (unsigned long long)topology);
            }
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
    native_effect_slot(slot);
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
        uint32_t empty = native_state_run(ordinal, topology);
        if (empty) {
            if (empty > (last_output.ordinal - ordinal) / 2) break;
            ordinal += 2ull * (empty - 1);
            continue;
        }
        uint32_t slot = (uint32_t)((ordinal / 2) % NATIVE_EFFECT_HISTORY);
        native_effect_slot(slot);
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
        uint32_t empty = native_state_run(ordinal, topology);
        if (empty) {
            if (empty > (read.ordinal - ordinal) / 2) break;
            ordinal += 2ull * (empty - 1);
            continue;
        }
        uint32_t slot = (uint32_t)((ordinal / 2) % NATIVE_EFFECT_HISTORY);
        native_effect_slot(slot);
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
