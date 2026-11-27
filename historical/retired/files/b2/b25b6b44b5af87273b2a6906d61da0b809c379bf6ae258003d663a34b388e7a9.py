
"""Stage the ordered opaque completion proof on the accepted scene replay parent."""
from hashlib import sha256
from pathlib import Path
import json

HERE=Path(__file__).resolve().parent
SCENE=HERE.parent/"resource-core-hybrid-scene-parts"
BASE=HERE.parent/"resource-core-hybrid-12d/baseline-60e58dbb/runtime"
DEST=HERE/"lane/runtime"
DEST.mkdir(parents=True,exist_ok=True)
manifest=json.loads((SCENE/"input-manifest.json").read_text())
hashes={}

def input(name):
    path=SCENE/"lane/runtime"/name
    if not path.is_file():
        path=BASE/name
    raw=path.read_bytes()
    pinned=manifest["effective_source_inputs"][f"runtime/{name}"]
    assert sha256(raw).hexdigest()==pinned,(name,"parent mismatch")
    return raw.decode("utf8").replace("\r\n","\n")

def output(name,body):
    dest=DEST/name
    dest.write_text(body,encoding="utf8",newline="\n")
    hashes[f"runtime/{name}"]=sha256(dest.read_bytes()).hexdigest()

def edit(body,old,new):
    assert body.count(old)==1,(old,body.count(old))
    return body.replace(old,new)

name="resource_core_registry.h"
body=input(name)
body=edit(body,"RcRegistryResult rc_registry_write_guard_accumulate(RcRegistry *, RcRegistryWrite);",
"""RcRegistryResult rc_registry_write_guard_accumulate(RcRegistry *, RcRegistryWrite);
// Call only for a known actually emitted opaque command after the owning GPU part physically completed.
// Completion bounds when its possible bytes were written. Their addresses and visible values stay unknown.
RcRegistryResult rc_registry_write_guard_complete_native(RcRegistry *, RcRegistryWrite, RcRegistryPosition);
uint64_t rc_registry_completed_native_guard_before(RcRegistry *);""")
body=edit(body,"""    RcRegistryPosition initialized;
    RcRegistryNativeRecording recording;
} RcRegistryNativeImageOrder;""","""    RcRegistryPosition initialized;
    RcRegistryNativeRecording recording;
    uint64_t completed_opaque_before;
} RcRegistryNativeImageOrder;""")
output(name,body)

name="resource_core_registry.c"
body=input(name)
body=edit(body,"    uint32_t guards, unresolved_guard;", "    uint32_t guards, unresolved_guard, completed_native_guard;")
body=edit(body,"        if (r->unresolved_guard==i) r->unresolved_guard=0;",
"""        if (r->unresolved_guard == i) r->unresolved_guard = 0;
        if (r->completed_native_guard == i) r->completed_native_guard = 0;""")
body=edit(body,"""        if (order && slice->resident.image && slice->winner && slice->winner->confirmed && !slice->winner->physically_bound &&
            image_binding_equal(slice->binding, slice->resident) &&""","""        const int seeded = order && slice->resident.image && slice->winner && slice->winner->confirmed &&
            !slice->winner->physically_bound && image_binding_equal(slice->binding, slice->resident) &&
            !rc_registry_position_compare(slice->winner->output, order->initialized);
        if (seeded && i == r->completed_native_guard && w->id <= order->completed_opaque_before &&
            rc_registry_position_compare(w->visibility_latest, order->initialized) < 0) {
            if (slice->failure && !slice->failure->earlier_opaque.id) {
                slice->failure->earlier_opaque = (RcRegistryWrite){w->id, i};
                slice->failure->earlier_opaque_position = w->visibility_latest;
            }
            return 0;
        }
        if (seeded && order->recording.part && order->recording.command &&""")
body=edit(body,"""            w->position.scene == order->initialized.scene && rc_registry_position_compare(w->position, order->initialized) < 0 &&
            !rc_registry_position_compare(slice->winner->output, order->initialized)) {""","""            w->position.scene == order->initialized.scene && rc_registry_position_compare(w->position, order->initialized) < 0) {""")
body=edit(body,"""        return native_projection_blocked(slice, w, i, RC_NATIVE_IMAGE_BLOCK_GUARD, w->position);
    }
    if (slice->use_buffer""","""        return native_projection_blocked(slice, w, i, RC_NATIVE_IMAGE_BLOCK_GUARD,
            i == r->completed_native_guard ? w->visibility_latest : w->position);
    }
    if (slice->use_buffer""")
body=edit(body,"""    if (order && (!order->recording.part || !order->recording.command || order->initialized.scene != read.scene ||
                  !(order->initialized.ordinal & 1) || rc_registry_position_compare(order->initialized, read) >= 0))
        return 0;""","""    if (order) {
        const int in_recording = order->recording.part && order->recording.command &&
                                 order->initialized.scene == read.scene;
        if ((!in_recording && !order->completed_opaque_before) ||
            (order->recording.part || order->recording.command) != in_recording ||
            !rc_registry_position_valid(order->initialized) || !(order->initialized.ordinal & 1) ||
            rc_registry_position_compare(order->initialized, read) >= 0) return 0;
    }""")
mark="RcRegistryWrite rc_registry_unresolved_guard(RcRegistry *r) {"
body=edit(body,mark,"""RcRegistryResult rc_registry_write_guard_complete_native(RcRegistry *r, RcRegistryWrite ticket, RcRegistryPosition at) {
    if (!r || !rc_registry_position_valid(at)) return RC_REGISTRY_INVALID;
    lock_registry(r);
    Writer *w = writer_of(r, ticket);
    if (!w || w->state != WRITE_PENDING || !w->guard || w->kind != RC_REGISTRY_UNKNOWN ||
        w->diagnostic_guard_reason != RC_REGISTRY_GUARD_COMMAND_OPAQUE ||
        !w->opaque_recording.part || !w->opaque_recording.command || rc_registry_position_compare(w->position, at)) {
        unlock_registry(r);
        return RC_REGISTRY_STALE;
    }

    // A captured upper bound is on completion observation, not on declaration IDs. Every merge acquires a
    // new identity even if a GPU/callback completed original commands out of ordinal order.
    uint64_t revision = identity(r);
    if (!revision) {
        unlock_registry(r);
        return RC_REGISTRY_EXHAUSTED;
    }
    invalidate(r, (RcSourceRange){0});
    if (r->completed_native_guard) {
        Writer *summary = &r->writers[r->completed_native_guard];
        summary->visibility_latest = gpu_visibility_latest(summary->visibility_latest, at);
        summary->id = summary->producer_order = revision;
        free_writer(r, ticket.index);
    } else {
        w->id = w->producer_order = revision;
        w->diagnostic_flags |= RC_REGISTRY_DIAG_COMPLETED;
        w->unordered = 1; // It is still a global unknown-byte blocker outside this exact earlier GPU proof.
        w->visibility_latest = at;
        w->position = w->visibility_position = (RcRegistryPosition){0};
        w->opaque_recording = (RcRegistryNativeRecording){0};
        writer_set_state(r, w, WRITE_FOREIGN);
        r->completed_native_guard = ticket.index;
    }
    unlock_registry(r);
    return RC_REGISTRY_OK;
}

uint64_t rc_registry_completed_native_guard_before(RcRegistry *r) {
    if (!r) return 0;
    lock_registry(r);
    const uint64_t revision = r->completed_native_guard ? r->writers[r->completed_native_guard].id : 0;
    unlock_registry(r);
    return revision;
}

"""+mark)
output(name,body)

name="resource_command_effects.c"
body=input(name)
body=edit(body,"static void settle_opaque(ResourceCommandEffects *e,int completed,int maybe) {",
"""static void settle_opaque(ResourceCommandEffects *e, int completed, int maybe, int exact_part) {""")
body=edit(body,"""        if (result!=RC_REGISTRY_OK) result=rc_registry_write_guard_accumulate(r,guard);
    }
    if (result!=RC_REGISTRY_OK) rc_registry_fail_closed(r);
}
int resource_effects_was_emitted""","""        if (result != RC_REGISTRY_OK && completed && exact_part && !e->opaque_resolved)
            result = rc_registry_write_guard_complete_native(r, guard, e->position);
        if (result!=RC_REGISTRY_OK) result=rc_registry_write_guard_accumulate(r,guard);
    }
    if (result!=RC_REGISTRY_OK) rc_registry_fail_closed(r);
}
int resource_effects_was_emitted""")
body=edit(body,"    settle_opaque(e,completed,may_have_executed);",
"""    settle_opaque(e, completed, may_have_executed, part == RC_EFFECT_PART_HANDED || part == RC_EFFECT_PART_COMPLETED);""")
body=edit(body,"            settle_opaque(e,0,0);","            settle_opaque(e, 0, 0, 0);")
output(name,body)

name="vk_texture_uses.h"
body=input(name)
body=edit(body,"""    if (ready) *out = (VkImagePlaneWrite){.plane = plane, .native = hold,
                                         .output = {read.scene, read.ordinal | 1}, .batch = batch};""","""    if (ready) {
        plane.initialization.completed_opaque_before = rc_registry_completed_native_guard_before(rc_registry_runtime());
        *out = (VkImagePlaneWrite){.plane = plane, .native = hold,
                                  .output = {read.scene, read.ordinal | 1}, .batch = batch};
    }""")
output(name,body)

name="vk_native_image_plane_memory.inc"
body=input(name)
body=edit(body,"""        const RcRegistryNativeImageOrder *order = NULL;
        if (recording.part && recording.command && plane->initialization.recording.part == recording.part &&
            plane->initialization.recording.command == recording.command) order = &plane->initialization;
        if (prove && !rc_registry_native_image_resident_covers_ordered(rc_registry_runtime(), (uint64_t)(uintptr_t)hold->image,
                &plane->owner, 1, hold->plane_demands, hold->plane_spans, read, order, failure)) continue;""","""        RcRegistryNativeImageOrder order = plane->initialization;
        if (order.recording.part != recording.part || order.recording.command != recording.command)
            order.recording = (RcRegistryNativeRecording){0};
        const RcRegistryNativeImageOrder *proof =
            order.recording.part || order.completed_opaque_before ? &order : NULL;
        if (prove && !rc_registry_native_image_resident_covers_ordered(rc_registry_runtime(), (uint64_t)(uintptr_t)hold->image,
                &plane->owner, 1, hold->plane_demands, hold->plane_spans, read, proof, failure)) continue;""")
body=edit(body,"""            hold->plane.initialization = (RcRegistryNativeImageOrder){write->output,
                {write->batch, vk_exec_recording_command()}};""","""            hold->plane.initialization = (RcRegistryNativeImageOrder){
                .initialized = write->output, .recording = {write->batch, vk_exec_recording_command()},
                .completed_opaque_before = write->plane.initialization.completed_opaque_before};""")
output(name,body)

(HERE/"source-inputs.json").write_text(json.dumps({"parent": "5eb80e97f08581b84a4e54501f5760c74963413143550adab1f9a5f1547ae54b",
    "files":hashes},indent=2)+"\n",encoding="utf8")
print(f"Staged {len(hashes)} exact canonical effect source files")

