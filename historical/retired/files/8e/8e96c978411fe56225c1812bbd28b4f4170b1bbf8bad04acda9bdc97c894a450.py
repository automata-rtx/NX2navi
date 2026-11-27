"""Compose exact physical-scope lifetime on the accepted GPA envelope."""
from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / "resource-core-hybrid-finite-gpa-footprint"
PARENT_SHA = "011d4401f241e43216b9b2d6e027be34d690bd168048d1fa87c3b2dd4ddba0f9"


def edit(text, before, after):
    if text.count(before) != 1:
        raise ValueError(f"Expected one exact registry scope anchor: {before[:120]!r}")
    return text.replace(before, after, 1)


def registry_header(text):
    text = edit(text, '''RcRegistryResult rc_registry_write_guard_complete_graphics(RcRegistry *, RcRegistryWrite,''', '''// Adopt one reference for an actual opaque command. Native disjointness never projects raw guest bytes.
typedef struct { uint64_t memory, offset, bytes; int external; } RcRegistryPhysicalRange;
typedef struct {
    void *owner;
    int (*disjoint)(const void *, uint64_t memory, uint64_t padded_offset, uint64_t padded_bytes);
    void (*release)(void *);
    uint32_t (*count)(const void *);
    int (*range)(const void *, uint32_t index, RcRegistryPhysicalRange *);
} RcRegistryPhysicalWriter;
RcRegistryResult rc_registry_write_guard_physical(RcRegistry *, RcRegistryWrite, RcRegistryPosition,
    RcRegistryNativeRecording, RcRegistryPhysicalWriter);
RcRegistryResult rc_registry_write_guard_complete_graphics(RcRegistry *, RcRegistryWrite,''')
    text = edit(text, '''} RcRegistryImageMemory;''', '''    uint64_t granularity;
} RcRegistryImageMemory;''')
    return edit(text, '''int rc_registry_placed_image_written(''', '''enum {
    RC_PLACED_COPY_READY, RC_PLACED_COPY_POSITION, RC_PLACED_COPY_PREDECESSOR, RC_PLACED_COPY_BLOCKED,
    RC_PLACED_COPY_VERSION
};
typedef struct {
    RcRegistryImageMemory memory;
    RcRegistryPosition blocker_at;
    RcRegistryNativeRecording blocker_recording;
    RcRegistryGraphicsStamp blocker_completion;
    uint64_t blocker, disjoint;
    unsigned gate, blocker_kind, blocker_state, blocker_scope;
} RcRegistryPlacedCopyDecision;
int rc_registry_placed_image_read_checked(RcRegistry *, RcRegistryImageBinding, RcInterval,
    RcRegistryPosition output, RcRegistryPosition established, RcRegistryPosition read, int queued_predecessor,
    uint64_t graphics_epoch, RcRegistryOpaqueFrontier, RcRegistryPlacedCopyDecision *);
int rc_registry_placed_image_written(''')


def registry_source(text):
    text = edit(text, '''    RcRegistryNativeRecording opaque_recording;
} Writer;''', '''    RcRegistryNativeRecording opaque_recording;
    uint16_t physical_slot;
} Writer;

enum { RC_PHYSICAL_GUARD_LIMIT = 64, RC_PHYSICAL_SPILL_LIMIT = 512 };
typedef struct {
    RcRegistryPhysicalWriter proof;
    RcRegistryGraphicsStamp stamp;
    uint32_t writer;
} RcRegistryPhysicalGuard;''')
    text = edit(text, '''    uint64_t completed_graphics_epoch, completed_graphics_point;''', '''    uint64_t completed_graphics_epoch, completed_graphics_point;
    RcRegistryPhysicalGuard physical_guards[RC_PHYSICAL_GUARD_LIMIT];
    uint32_t physical_spill_guard, physical_spill_count;
    int physical_spill_unknown;
    RcRegistryPhysicalRange physical_spill[RC_PHYSICAL_SPILL_LIMIT];''')
    text = edit(text, '''void rc_registry_destroy(RcRegistry *r) {
    if (!r) return;''', '''void rc_registry_destroy(RcRegistry *r) {
    if (!r) return;
    for (uint32_t i = 0; i < RC_PHYSICAL_GUARD_LIMIT; ++i) {
        RcRegistryPhysicalWriter proof = r->physical_guards[i].proof;
        if (proof.owner) proof.release(proof.owner);
    }''')
    text = edit(text, '''static void free_writer(RcRegistry *r, uint32_t i) {''', '''static void physical_guard_release(RcRegistry *, Writer *);

static void free_writer(RcRegistry *r, uint32_t i) {''')
    text = edit(text, '''    if (w->guard) {
        if (r->unresolved_guard == i)''', '''    if (w->guard) {
        physical_guard_release(r, w);
        if (r->physical_spill_guard == i) {
            r->physical_spill_guard = 0;
            r->physical_spill_count = 0;
            r->physical_spill_unknown = 0;
        }
        if (r->unresolved_guard == i)''')
    text = edit(text, '''                     owner->image_memory.bytes == memory.bytes;''', '''                     owner->image_memory.bytes == memory.bytes &&
                     owner->image_memory.granularity == memory.granularity;''')
    text = edit(text, '''typedef struct {
    NativeImageRead logical;
    const Writer *owner;''', '''#include "resource_core_physical_guard.inc"

typedef struct {
    NativeImageRead logical;
    const Writer *owner;''')
    text = edit(text, '''    const RcRegistryOpaqueFrontier cut = state->frontier;
    if (i == r->completed_graphics_guard''', '''    const RcRegistryOpaqueFrontier cut = state->frontier;
    if (w->physical_slot) {
        const RcRegistryPhysicalGuard *scope = &r->physical_guards[w->physical_slot - 1];
        if (physical_guard_disjoint(scope, state->owner->image_memory)) {
            if (state->decision) state->decision->disjoint++;
            return 0;
        }
    }
    if (i == r->physical_spill_guard && physical_spill_disjoint(r, state->owner->image_memory)) {
        if (state->decision) state->decision->disjoint++;
        return 0;
    }
    if (i == r->completed_graphics_guard''')
    text = edit(text, '''    RcRegistryOpaqueFrontier frontier;
} PlacedPhysicalRead;''', '''    RcRegistryOpaqueFrontier frontier;
    RcRegistryPlacedCopyDecision *decision;
} PlacedPhysicalRead;

static int placed_physical_note_blocker(const RcRegistry *r, uint32_t i, const PlacedPhysicalRead *state) {
    if (state->decision) {
        const Writer *w = &r->writers[i];
        state->decision->blocker = w->id;
        state->decision->blocker_at = w->diagnostic_position;
        state->decision->blocker_recording = w->opaque_recording;
        state->decision->blocker_kind = w->kind;
        state->decision->blocker_state = w->state;
        state->decision->blocker_scope = w->physical_slot ? 1 : i == r->physical_spill_guard ? 2 : 0;
        if (w->physical_slot)
            state->decision->blocker_completion = r->physical_guards[w->physical_slot - 1].stamp;
    }
    return 1;
}''')
    text = edit(text, '''        return native_image_read_blocker(r, i, (void *)wanted);''',
        '''        return native_image_read_blocker(r, i, (void *)wanted) && placed_physical_note_blocker(r, i, state);''')
    text = edit(text, '''        if (produced->unresolved || produced->unknown) return 1;
        if (!produced->active || image_binding_equal(produced->image, wanted->binding)) continue;
        const Writer *actual = native_attachment_writer(r, produced->image);
        if (!actual || !actual_image_memory_disjoint(state->owner, actual)) return 1;''',
        '''        if (produced->unresolved || produced->unknown) return placed_physical_note_blocker(r, i, state);
        if (!produced->active || image_binding_equal(produced->image, wanted->binding)) continue;
        const Writer *actual = native_attachment_writer(r, produced->image);
        if (!actual || !actual_image_memory_disjoint(state->owner, actual)) return placed_physical_note_blocker(r, i, state);''')
    text = edit(text, '''        uint64_t graphics_epoch, RcRegistryOpaqueFrontier cut) {
    if (!r || !image.image''', '''        uint64_t graphics_epoch, RcRegistryOpaqueFrontier cut) {
    return rc_registry_placed_image_read_checked(r, image, whole, output, established, read, queued_predecessor,
        graphics_epoch, cut, NULL);
}

int rc_registry_placed_image_read_checked(RcRegistry *r, RcRegistryImageBinding image, RcInterval whole,
        RcRegistryPosition output, RcRegistryPosition established, RcRegistryPosition read, int queued_predecessor,
        uint64_t graphics_epoch, RcRegistryOpaqueFrontier cut, RcRegistryPlacedCopyDecision *decision) {
    if (decision) *decision = (RcRegistryPlacedCopyDecision){.gate = RC_PLACED_COPY_POSITION};
    if (!r || !image.image''')
    text = edit(text, '''    PlacedPhysicalRead state = {{established, read, image}, w, established, cut};''',
        '''    PlacedPhysicalRead state = {{established, read, image}, w, established, cut, decision};
    if (decision && w) decision->memory = w->image_memory;''')
    text = edit(text, '''    int exact = !r->stats.fail_closed && read_position_open(r, read) &&
        (output.scene == read.scene || queued_predecessor || rc_registry_position_compare(output, r->handed) <= 0) &&
        native_image_hold_exact(r, w, image.hold, image.image, &whole) && w->image_memory.identity &&
        !rc_registry_position_compare(w->native_output, output) &&
        !authority_overlaps(r, whole.range, placed_physical_read_blocker, &state);
    unlock_registry(r);
    return exact;''', '''    if (decision) decision->gate = RC_PLACED_COPY_PREDECESSOR;
    const int exact = !r->stats.fail_closed && read_position_open(r, read) &&
        (output.scene == read.scene || queued_predecessor || rc_registry_position_compare(output, r->handed) <= 0) &&
        native_image_hold_exact(r, w, image.hold, image.image, &whole) && w->image_memory.identity &&
        !rc_registry_position_compare(w->native_output, output);
    const int ready = exact && !authority_overlaps(r, whole.range, placed_physical_read_blocker, &state);
    if (decision && exact) decision->gate = ready ? RC_PLACED_COPY_READY : RC_PLACED_COPY_BLOCKED;
    unlock_registry(r);
    return ready;''')
    text = edit(text, '''    if (w && w->guard) {
        if (!r->unresolved_guard)''', '''    if (w && w->guard) {
        // Missing handoff/completion provenance remains in the unresolved global domain.
        physical_guard_release(r, w);
        if (!r->unresolved_guard)''')
    text = edit(text, '''    invalidate(r, (RcSourceRange){0});
    if (dispatched.point > r->completed_graphics_point)''', '''    invalidate(r, (RcSourceRange){0});
    if (physical_guard_complete(r, w, ticket.index, at, dispatched, revision)) {
        unlock_registry(r);
        return RC_REGISTRY_OK;
    }
    if (dispatched.point > r->completed_graphics_point)''')
    return text


def native_plane(text):
    text = edit(text, '(RcRegistryImageMemory){(uint64_t)(uintptr_t)p->memory, p->offset, p->size});',
        '(RcRegistryImageMemory){(uint64_t)(uintptr_t)p->memory, p->offset, p->size,\n'
        '                                vk_ctx()->props.limits.bufferImageGranularity});')
    return edit(text, '''    if (placed_transfer_shape(hold, chosen) && rc_registry_placed_image_version(rc_registry_runtime(),
        plane_binding(hold), hold->plane.birth, read, &version) && version.version == expected &&
        rc_registry_placed_image_read_frontier(rc_registry_runtime(), plane_binding(hold), hold->plane.interval,
            version.output, hold->placed_layout.at.initialized, read, already_queued,
            vk_sync_graphics_queue_epoch(), hold->placed_frontier)) {
        *plane = hold->plane;
        selected = &hold->immutable_plane_recipe;
    }
    plat_rmutex_unlock(&cmd_lock);
    return selected;''', '''    RcRegistryPlacedCopyDecision decision = {.gate = RC_PLACED_COPY_VERSION};
    static unsigned reports[2];
    const int setting = rt_knob("PLACED_PHYSICAL_TRACE", "0");
    const int world = setting && frame_step_world_us() >= 0;
    const int trace = setting && __atomic_fetch_add(&reports[world], 1, __ATOMIC_RELAXED) < 16;
    if (placed_transfer_shape(hold, chosen) && rc_registry_placed_image_version(rc_registry_runtime(),
        plane_binding(hold), hold->plane.birth, read, &version) && version.version == expected &&
        rc_registry_placed_image_read_checked(rc_registry_runtime(), plane_binding(hold), hold->plane.interval,
            version.output, hold->placed_layout.at.initialized, read, already_queued,
            vk_sync_graphics_queue_epoch(), hold->placed_frontier, trace ? &decision : NULL)) {
        *plane = hold->plane;
        selected = &hold->immutable_plane_recipe;
    }
    plat_rmutex_unlock(&cmd_lock);
    if (trace)
        rt_log("resource-core placed-physical decision scene=%llu ordinal=%llu image=%p "
               "version=%llu queued=%d gate=%u disjoint=%llu memory=%#llx offset=%llu bytes=%llu "
               "blocker=%llu blocker_scene=%llu blocker_ordinal=%llu blocker_part=%llu blocker_cb=%#llx "
               "blocker_kind=%u blocker_state=%u blocker_scope=%u completed_epoch=%llu completed_point=%llu completed_part=%llu",
               (unsigned long long)read.scene, (unsigned long long)read.ordinal, (void *)chosen->image,
               (unsigned long long)expected, already_queued, decision.gate,
               (unsigned long long)decision.disjoint, (unsigned long long)decision.memory.identity,
               (unsigned long long)decision.memory.offset, (unsigned long long)decision.memory.bytes,
               (unsigned long long)decision.blocker, (unsigned long long)decision.blocker_at.scene,
               (unsigned long long)decision.blocker_at.ordinal, (unsigned long long)decision.blocker_recording.part,
               (unsigned long long)decision.blocker_recording.command, decision.blocker_kind, decision.blocker_state,
               decision.blocker_scope, (unsigned long long)decision.blocker_completion.epoch,
               (unsigned long long)decision.blocker_completion.point,
               (unsigned long long)decision.blocker_completion.part);
    return selected;''')


def digest(raw):
    return sha256(raw).hexdigest()


def compose():
    proof = json.loads((PARENT / "verified-build.json").read_bytes())
    raw = (PARENT / "input-manifest.json").read_bytes()
    archive = PARENT / "source-overlay.zip"
    assert proof["sha256"] == PARENT_SHA and digest(raw) == proof["input_manifest_sha256"]
    assert digest(archive.read_bytes()) == proof["archive_sha256"]
    effective = json.loads(raw)["effective_source_inputs"]
    transforms = {"resource_core_registry.c": registry_source, "resource_core_registry.h": registry_header,
                  "vk_native_image_plane_memory.inc": native_plane}
    paths = {"runtime/resource_core_physical_guard.inc": (HERE / "registry_scope.inc").read_bytes()}
    with ZipFile(archive) as exact:
        for name, transform in transforms.items():
            path = "runtime/" + name
            before = exact.read(path)
            assert effective[path] == digest(before)
            paths[path] = transform(before.decode().replace("\r\n", "\n")).encode()
    hashes = {name: {"sha256": digest(source)} for name, source in sorted(paths.items())}
    key = digest(json.dumps(hashes, sort_keys=True).encode())[:16]
    out = HERE / "physical-scopes-on-011d" / key
    for member, source in paths.items():
        file = out / member
        file.parent.mkdir(parents=True, exist_ok=True)
        if file.exists():
            assert file.read_bytes() == source, file
        else:
            file.write_bytes(source)
    manifest = {"parent_exe_sha256": PARENT_SHA, "layout_changes": False, "files": hashes}
    (out / "composition-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(out)


if __name__ == "__main__":
    compose()
