"""Compose the opt-in Vk122 reader cause observation, with no selection changes."""
from pathlib import Path
import argparse
import hashlib
import json
import sys

HERE = Path(__file__).resolve().parent


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("baseline", type=Path)
    p.add_argument("lane", type=Path)
    p.add_argument("out", type=Path)
    args = p.parse_args()
    output = args.out/"runtime"
    output.mkdir(parents=True, exist_ok=True)
    source_hashes = {}
    results = {}

    def source(name):
        if name in results:
            return results[name]
        file = args.lane/name
        if not file.is_file():
            file = args.baseline/name
        data = file.read_bytes()
        source_hashes[name] = hashlib.sha256(data).hexdigest()
        return data.decode().replace("\r\n", "\n")

    def change(name, old, new):
        data = source(name)
        if data.count(old) != 1:
            raise ValueError(f"Unexpected anchor in {name}: {old}")
        results[name] = data.replace(old,new)

    def add_to(name, text):
        results[name] = source(name) + text

    change("vk_native_effects.h", """    uint32_t slot; // One-based original storage binding slot. Zero is a non-descriptor output.
""", """    uint32_t slot; // One-based original storage binding slot. Zero is a non-descriptor output.
    unsigned observed_roles;
""")
    change("vk_native_effects.h", """    uint32_t count;
    int unknown;
""", """    uint32_t count;
    int unknown;
    uint32_t observed_opcode;
""")
    change("vk_native_effects.h",
        "void vk_native_effect_note(VkNativeEffectSet *, uint64_t addr, uint64_t size, VkImage image, uint32_t slot);",
        """void vk_native_effect_note(VkNativeEffectSet *, uint64_t addr, uint64_t size, VkImage image, uint32_t slot);
void vk_native_effect_note_observed(VkNativeEffectSet *, uint64_t addr, uint64_t size,
                                    VkImage image, uint32_t slot, unsigned observed_role);
enum {
    VN_OUT_OBS_STORAGE_IMAGE = 1, VN_OUT_OBS_IMAGE = 2, VN_OUT_OBS_BUFFER = 4,
    VN_OUT_OBS_GPA = 8, VN_OUT_OBS_OPAQUE = 16,
};""")
    add_to("vk_native_custody.h", """
// Metadata for the first blocker of the original proof. This is independent of binding selection.
typedef struct {
    RcRegistryPosition writer, blocked;
    RcSourceRange affected;
    VkImage writer_image, affected_image;
    uint64_t writer_batch, block_batch;
    unsigned opcode, roles, slot;
    int record_seen, emitted, actual_same_image;
    VkNativeEffectResult reason;
} VkNativeOutputReason;
int vk_native_output_reason_read(RcInterval, RcRegistryPosition, VkNativeOutputReason *);
int vk_native_output_reason_record_needed(RcRegistryPosition);
void vk_native_output_reason_record(RcRegistryPosition, uint64_t batch, int emitted);
uint64_t vk_texture_output_observe_part(uint64_t fence);
""")
    change("vk_exec.c",
        "VkNativeEffectSet effects = {.topology = vk_native_effect_topology(), .unknown = !state_only && count != 1};",
        """VkNativeEffectSet effects = {.topology = vk_native_effect_topology(), .unknown = !state_only && count != 1,
                                     .observed_opcode = count == 1 ? op->op : UINT32_MAX};""")
    change("vk_exec_draw.c", "vk_native_effect_note(d->native_effects, addr, size, image, slot);",
        """vk_native_effect_note_observed(d->native_effects, addr, size, image, slot, slot ? VN_OUT_OBS_STORAGE_IMAGE :
        kind == RC_REGISTRY_IMAGE ? VN_OUT_OBS_IMAGE : VN_OUT_OBS_BUFFER);""")
    change("vk_exec_draw.c",
        "vk_native_effect_note(d->native_effects, v->addr + r->begin, r->size, VK_NULL_HANDLE, 0);",
        "vk_native_effect_note_observed(d->native_effects, v->addr + r->begin, r->size, VK_NULL_HANDLE, 0, VN_OUT_OBS_BUFFER);")
    change("vk_exec_draw.c", "vk_native_effect_note(&native_effects, d->gpa_effects[i].addr, d->gpa_effects[i].size, VK_NULL_HANDLE, 0);",
        "vk_native_effect_note_observed(&native_effects, d->gpa_effects[i].addr, d->gpa_effects[i].size, VK_NULL_HANDLE, 0, VN_OUT_OBS_GPA);")
    change("vk_exec_draw.c", "VkNativeEffectSet native_effects = {.topology = vk_native_effect_topology()};",
        "VkNativeEffectSet native_effects = {.topology = vk_native_effect_topology(), .observed_opcode = opcode};")
    change("vk_exec_draw.c", """    if(d)resource_effects_recorded(d->commands,emitted);
}""", """    if (!d) return;
    resource_effects_recorded(d->commands, emitted);
    if (vk_gpu_output_observer_on() && vk_native_output_reason_record_needed(d->position))
        vk_native_output_reason_record(d->position, vk_texture_output_observe_part(d->position.scene),
                                       resource_effects_was_emitted(d->commands));
}""")
    change("resource_command_effects.h", "void resource_effects_recorded(ResourceCommandEffects *, int emitted);",
        """void resource_effects_recorded(ResourceCommandEffects *, int emitted);
int resource_effects_was_emitted(const ResourceCommandEffects *);""")
    change("resource_command_effects.c", """static void dispose(ResourceCommandEffects *e,int completed,int may_have_executed) {""",
        """int resource_effects_was_emitted(const ResourceCommandEffects *e) {
    return e && e->emitted;
}
static void dispose(ResourceCommandEffects *e,int completed,int may_have_executed) {""")
    add_to("vk_native_output_texture.inc", """
uint64_t vk_texture_output_observe_part(uint64_t fence) {
    lock();
    const TextureUseBatch *batch = texture_use_active(fence, 0);
    const uint64_t id = batch ? batch->id : 0;
    unlock();
    return id;
}
""")
    change("vk_memory.c", "static void native_effect_extent(VkNativeEffectSet *set, RcSourceRange range, VkImage image, uint32_t slot) {",
        """static void native_effect_extent(VkNativeEffectSet *set, RcSourceRange range, VkImage image,
                                 uint32_t slot, unsigned role) {""")
    change("vk_memory.c", "        set->extents[i] = set->extents[--set->count];",
        "        role |= old->observed_roles;\n        set->extents[i] = set->extents[--set->count];")
    change("vk_memory.c", "set->extents[set->count++] = (VkNativeEffectExtent){range, image, slot};",
        "set->extents[set->count++] = (VkNativeEffectExtent){range, image, slot, role};")
    change("vk_memory.c", "void vk_native_effect_note(VkNativeEffectSet *set, uint64_t addr, uint64_t size, VkImage image, uint32_t slot) {",
        """void vk_native_effect_note_observed(VkNativeEffectSet *set, uint64_t addr, uint64_t size,
                                    VkImage image, uint32_t slot, unsigned role) {""")
    change("vk_memory.c", "pool->placement_backing.id, lo - pool->lo, hi - lo}, image, slot);",
        "pool->placement_backing.id, lo - pool->lo, hi - lo}, image, slot, role);")
    change("vk_memory.c", "mapped->off + relative - start, stop - relative}, image, slot);",
        "mapped->off + relative - start, stop - relative}, image, slot, role);")

    change("vk_memory.c", '#include "vk_native_effect_history.inc"', """void vk_native_effect_note(VkNativeEffectSet *set, uint64_t addr, uint64_t size, VkImage image, uint32_t slot) {
    vk_native_effect_note_observed(set, addr, size, image, slot, 0);
}

#include "vk_native_effect_history.inc"
""")

    change("vk_native_output_order.inc", "    VkNativeEffectResult reason;\n} NativeOutputWatch;",
        "    VkNativeEffectResult reason;\n    VkNativeOutputReason observed;\n} NativeOutputWatch;")
    change("vk_native_output_order.inc",
        "static void native_output_block(NativeOutputWatch *watch, RcRegistryPosition at, VkNativeEffectResult reason) {",
        "static int native_output_block(NativeOutputWatch *watch, RcRegistryPosition at, VkNativeEffectResult reason) {")
    change("vk_native_output_order.inc", "        watch->reason = reason;\n    }\n}",
        """        watch->reason = reason;
        watch->observed = (VkNativeOutputReason){
            .writer = watch->writer, .writer_image = watch->image, .writer_batch = watch->batch,
            .blocked = at, .reason = reason,
        };
        return 1;
    }
    return 0;
}""")
    change("vk_native_output_order.inc",
        "    else if (effects->unknown) native_output_block(watch, at, VK_NATIVE_EFFECT_UNKNOWN);",
        """    else if (effects->unknown) {
        if (native_output_block(watch, at, VK_NATIVE_EFFECT_UNKNOWN)) {
            watch->observed.opcode = effects->observed_opcode;
            watch->observed.roles = VN_OUT_OBS_OPAQUE;
        }
    }""")
    change("vk_native_output_order.inc", "            native_output_block(watch, at, VK_NATIVE_EFFECT_CONFLICT);\n            break;",
        """            if (native_output_block(watch, at, VK_NATIVE_EFFECT_CONFLICT)) {
                const VkNativeEffectExtent *ext = &effects->extents[i];
                watch->observed.affected = ext->range;
                watch->observed.affected_image = ext->image;
                watch->observed.opcode = effects->observed_opcode;
                watch->observed.roles = ext->observed_roles;
                watch->observed.slot = ext->slot;
            }
            break;""")
    change("vk_native_output_order.inc",
        """            if (rc_registry_position_compare(at, watch->writer) > 0)
                native_output_block(watch, at, VK_NATIVE_EFFECT_CONFLICT);""",
        """            if (rc_registry_position_compare(at, watch->writer) > 0) {
                native_output_block(watch, at, VK_NATIVE_EFFECT_CONFLICT);
                if (!rc_registry_position_compare(at, watch->blocked))
                    watch->observed.actual_same_image = 1;
            }""")
    anchor = "VkNativeEffectResult vk_native_output_candidate("
    calls = r'''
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
'''
    change("vk_native_output_order.inc", anchor, calls+'\n'+anchor)
    # Keep both queries on the same original identity selection.
    original = """    const NativeOutputWatch *found = NULL;
    for (unsigned i = 0; i < NATIVE_OUTPUT_WATCHES; ++i) {
        const NativeOutputWatch *watch = &native_output_watches[i];
        if (watch->mapped.mapping != mapped.mapping || !rc_range_equal(watch->mapped.range, mapped.range) ||
            rc_registry_position_compare(watch->writer, end) >= 0) continue;
        if (!found || rc_registry_position_compare(found->writer, watch->writer) < 0) found = watch;
    }
    if (found) {"""
    change("vk_native_output_order.inc", original,
        "    const NativeOutputWatch *found = native_output_find(mapped, end);\n    if (found) {")

    bind_reader(results, change, source)
    hashes = {}
    for name, data in results.items():
        out = output/name
        out.write_text(data,newline="\n")
        hashes[name] = hashlib.sha256(out.read_bytes()).hexdigest()
    (args.out/"source-verification.json").write_text(json.dumps({
        "input_sha256": source_hashes, "output_sha256": hashes,
        "files": sorted("runtime/"+name for name in results),
    },indent=2)+"\n")
    print(f"Composed {len(results)} optional reader observation files")


def bind_reader(results, change, source):
    # Binding and issue hooks are implemented alongside the separate probe source.
    sys.path.insert(0, str(HERE))
    from reader_bind import bind_reader
    bind_reader(results, change, source)


if __name__ == "__main__":
    main()
