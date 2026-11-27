"""Attach bounded observation to the original c749 placed-copy decision."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path


HERE = Path(__file__).resolve().parent
BASE = HERE.parent


def splice(source, before, after):
    if source.count(before) != 1:
        raise ValueError(f"Physical decision anchor changed: {before[:100]}")
    return source.replace(before, after, 1)


def registry(source, frontier=False):
    anchor = "int rc_registry_placed_image_version(RcRegistry *r, RcRegistryImageBinding image, uint64_t birth,"
    source = splice(source, anchor, '''static _Thread_local unsigned placed_cut_query;
void rc_registry_placed_cut_query(unsigned watch) { placed_cut_query = watch; }

''' + anchor)
    start, end = source.index(anchor), source.index("// The adapter attests", source.index(anchor))
    function = splice(source[start:end], "    if (exact) *out = *version;", '''    if (placed_cut_query) {
        const char *why = r->stats.fail_closed ? "fail-closed" : !owner ? "missing-owner" :
            !owner->image_memory.identity ? "missing-memory" : !version || !version->version ? "missing-version" :
            version->birth != birth ? "birth-changed" : exact ? "selected" : "not-earlier";
        rt_log("resource-core placed-cut registry-version subject=%u result=%s image=%#llx owner=%llu "
               "birth=%llu version=%llu prior_scene=%llu prior_ordinal=%llu prior_part=%llu prior_command=%#llx "
               "complete=%d native_output_scene=%llu native_output_ordinal=%llu read_scene=%llu read_ordinal=%llu",
               placed_cut_query, why, (unsigned long long)image.image, (unsigned long long)image.hold.id,
               (unsigned long long)birth, (unsigned long long)(version ? version->version : 0),
               (unsigned long long)(version ? version->output.scene : 0), (unsigned long long)(version ? version->output.ordinal : 0),
               (unsigned long long)(version ? version->recording.part : 0), (unsigned long long)(version ? version->recording.command : 0),
               version ? version->completed : 0, (unsigned long long)(owner ? owner->native_output.scene : 0),
               (unsigned long long)(owner ? owner->native_output.ordinal : 0),
               (unsigned long long)read.scene, (unsigned long long)read.ordinal);
    }
    if (exact) *out = *version;''')
    source = source[:start] + function + source[end:]
    anchor = "static int placed_physical_read_blocker(RcRegistry *r, uint32_t i, void *arg) {"
    source = splice(source, anchor, '''static int placed_cut_blocked(const Writer *w, const Writer *actual, RcRegistryPosition cut, const char *why) {
    if (placed_cut_query) {
        const RcRegistryImageMemory m = actual ? actual->image_memory : w->image_memory;
        rt_log("resource-core placed-cut blocker subject=%u result=%s writer=%llu state=%u kind=%u guard=%u "
               "guard_reason=%u flags=%u submission=%llu scene=%llu ordinal=%llu opaque_part=%llu opaque_command=%#llx "
               "observed_scene=%llu observed_ordinal=%llu backing=%llu offset=%llu size=%llu image=%#llx "
               "memory=%#llx native_offset=%llu native_size=%llu",
               placed_cut_query, why, (unsigned long long)w->id, w->state, w->kind, w->guard,
               w->diagnostic_guard_reason, w->diagnostic_flags, (unsigned long long)w->submission,
               (unsigned long long)cut.scene, (unsigned long long)cut.ordinal,
               (unsigned long long)w->opaque_recording.part, (unsigned long long)w->opaque_recording.command,
               (unsigned long long)w->diagnostic_position.scene, (unsigned long long)w->diagnostic_position.ordinal,
               (unsigned long long)w->interval.range.backing, (unsigned long long)w->interval.range.offset,
               (unsigned long long)w->interval.range.size, (unsigned long long)(actual ? actual->image : w->image),
               (unsigned long long)m.identity, (unsigned long long)m.offset, (unsigned long long)m.bytes);
    }
    return 1;
}

''' + anchor)
    start, end = source.index(anchor), source.index("static int native_projected_interval", source.index(anchor))
    function = source[start:end]
    function = splice(function, "        return native_image_read_blocker(r, i, (void *)wanted);", '''        return native_image_read_blocker(r, i, (void *)wanted) &&
            placed_cut_blocked(w, NULL, w->state == WRITE_FOREIGN ? w->visibility_latest : w->position,
                w->guard ? "registry-guard" : w->state == WRITE_HOLD ? "other-held-image" :
                w->kind != RC_REGISTRY_IMAGE ? "raw-or-opaque" : "incomplete-image-history");''')
    function = splice(function, "        if (produced->unresolved || produced->unknown) return 1;", '''        if (produced->unresolved || produced->unknown)
            return placed_cut_blocked(w, NULL, produced->position, "unresolved-image-output");''')
    function = splice(function, "        if (!actual || !actual_image_memory_disjoint(state->owner, actual)) return 1;", '''        if (!actual || !actual_image_memory_disjoint(state->owner, actual))
            return placed_cut_blocked(w, actual, produced->position, actual ? "overlap-device-memory" : "image-owner-unknown");''')
    function = splice(function, "    int exact = !r->stats.fail_closed && read_position_open(r, read) &&\n        (output.scene == read.scene || queued_predecessor || rc_registry_position_compare(output, r->handed) <= 0) &&\n        native_image_hold_exact(r, w, image.hold, image.image, &whole) && w->image_memory.identity &&\n        !rc_registry_position_compare(w->native_output, output) &&\n        !authority_overlaps(r, whole.range, placed_physical_read_blocker, &state);", '''    const char *why = r->stats.fail_closed ? "fail-closed" : !read_position_open(r, read) ? "read-not-open" :
        !(output.scene == read.scene || queued_predecessor || rc_registry_position_compare(output, r->handed) <= 0) ? "producer-not-handed" :
        !native_image_hold_exact(r, w, image.hold, image.image, &whole) ? "hold-extent-changed" :
        !w->image_memory.identity ? "memory-missing" : rc_registry_position_compare(w->native_output, output) ? "native-output-changed" :
        authority_overlaps(r, whole.range, placed_physical_read_blocker, &state) ? "authority-blocked" : NULL;
    const int exact = !why;
    if (placed_cut_query) rt_log("resource-core placed-cut registry-current subject=%u result=%s image=%#llx "
        "output_scene=%llu output_ordinal=%llu established_scene=%llu established_ordinal=%llu "
        "read_scene=%llu read_ordinal=%llu handed_scene=%llu handed_ordinal=%llu queued=%d",
        placed_cut_query, why ? why : "selected", (unsigned long long)image.image,
        (unsigned long long)output.scene, (unsigned long long)output.ordinal, (unsigned long long)established.scene,
        (unsigned long long)established.ordinal, (unsigned long long)read.scene, (unsigned long long)read.ordinal,
        (unsigned long long)r->handed.scene, (unsigned long long)r->handed.ordinal, queued_predecessor);''')
    actual = function.index("int rc_registry_placed_image_read_frontier(") if frontier else 0
    head, function = function[:actual], function[actual:]
    function = splice(function, "        rc_registry_position_compare(output, read) >= 0) return 0;", '''        rc_registry_position_compare(output, read) >= 0) {
        if (placed_cut_query) rt_log("resource-core placed-cut registry-current subject=%u result=invalid-cut "
            "output_scene=%llu output_ordinal=%llu established_scene=%llu established_ordinal=%llu read_scene=%llu read_ordinal=%llu",
            placed_cut_query, (unsigned long long)output.scene, (unsigned long long)output.ordinal,
            (unsigned long long)established.scene, (unsigned long long)established.ordinal,
            (unsigned long long)read.scene, (unsigned long long)read.ordinal);
        return 0;
    }''')
    if frontier:
        observed = '    PlacedPhysicalRead state = {{established, read, image}, w, established, cut};'
        function = splice(function, observed, '''    if (placed_cut_query) rt_log("resource-core placed-cut frontier subject=%u graphics_epoch=%llu "
        "cut_epoch=%llu cut_revision=%llu cut_point=%llu cut_seed_scene=%llu cut_seed_ordinal=%llu "
        "closed_writer=%llu closed_revision=%llu closed_epoch=%llu closed_point=%llu unresolved_index=%u",
        placed_cut_query, (unsigned long long)graphics_epoch, (unsigned long long)cut.epoch,
        (unsigned long long)cut.revision, (unsigned long long)cut.point,
        (unsigned long long)cut.seed.scene, (unsigned long long)cut.seed.ordinal,
        (unsigned long long)r->completed_graphics_guard,
        (unsigned long long)(r->completed_graphics_guard ? r->writers[r->completed_graphics_guard].id : 0),
        (unsigned long long)r->completed_graphics_epoch, (unsigned long long)r->completed_graphics_point, r->unresolved_guard);
''' + observed)
    return source[:start] + head + function + source[end:]


def memory(source, frontier=False):
    anchor = "static void native_plane_forget(VkNativeImageHold *hold) {"
    watch = (HERE / "watch.inc").read_text(encoding="utf-8")
    if frontier:
        watch = splice(watch, "static void placed_cut_lifecycle(",
            (HERE / "watch_history.inc").read_text(encoding="utf-8") + "\nstatic void placed_cut_lifecycle(")
        watch = splice(watch, '    if (destructive && !rc_registry_position_valid(plane->output) && !actor) return;', '''    if (destructive || !strcmp(event, "part-canceled") || !strcmp(event, "plane-retire"))
        placed_cut_remember(hold, actor, event, original, part);
    if (destructive && !rc_registry_position_valid(plane->output) && !actor) return;''')
    source = splice(source, anchor, watch + "\n" + anchor)
    source = splice(source, '    native_plane_watch_lost(&hold->plane, "plane-retired-before-load");',
        '    placed_cut_lifecycle(hold, NULL, "plane-retire", vk_exec_resource_position(), 0);\n'
        '    native_plane_watch_lost(&hold->plane, "plane-retired-before-load");')
    source = splice(source, "            hold->immutable_plane_recipe = *image;\n        }\n    }\n    if (exact && hold->plane.birth",
        "            hold->immutable_plane_recipe = *image;\n"
        '            placed_cut_lifecycle(hold, NULL, "registered", vk_exec_resource_position(), 0);\n'
        "        }\n    }\n    if (exact && hold->plane.birth")
    anchor = "        rc_registry_native_attachment_discard(rc_registry_runtime(), binding);"
    source = splice(source, anchor, '''        placed_cut_lifecycle(peer, writer, include_self ? "self-or-alias-write" : "overlapping-image-write",
            vk_exec_resource_position(), 0);
''' + anchor)
    anchor = "    if (whole) {\n        plane->initialization = (RcRegistryNativeImageOrder){output, recording};"
    source = splice(source, anchor, "    if (whole) {\n"
        '        placed_cut_lifecycle(hold, NULL, "full-seed", output, recording.part);\n'
        "        plane->initialization = (RcRegistryNativeImageOrder){output, recording};")
    source = splice(source, '        if (!published) {\n            rc_registry_native_attachment_discard(registry, binding);',
        '        if (!published) {\n            placed_cut_lifecycle(hold, NULL, "attachment-publication-failed", write->output, write->batch);\n'
        '            rc_registry_native_attachment_discard(registry, binding);')
    source = splice(source, '        (authored && !placed_plane_effect_locked(hold, output))) {\n        rc_registry_native_attachment_discard(registry, binding);',
        '        (authored && !placed_plane_effect_locked(hold, output))) {\n'
        '        placed_cut_lifecycle(hold, NULL, "typed-write-discard", output, recording.part);\n'
        '        rc_registry_native_attachment_discard(registry, binding);')
    source = splice(source, '        if (!recorded) rc_registry_native_attachment_discard(registry, binding);',
        '        if (!recorded) {\n            placed_cut_lifecycle(hold, NULL, "opaque-copy-discard", write->output, write->batch);\n'
        '            rc_registry_native_attachment_discard(registry, binding);\n        }')
    source = splice(source, '        native_plane_watch_lost(&hold->plane, "compatibility-write-before-load");',
        '        placed_cut_lifecycle(hold, NULL, "compatibility-plane-revoke", vk_exec_resource_position(), 0);\n'
        '        native_plane_watch_lost(&hold->plane, "compatibility-write-before-load");')
    source = splice(source, '                else rc_registry_native_attachment_discard(rc_registry_runtime(), plane_binding(hold));',
        '                else {\n                    placed_cut_lifecycle(hold, NULL, "compatibility-attachment-discard", vk_exec_resource_position(), 0);\n'
        '                    rc_registry_native_attachment_discard(rc_registry_runtime(), plane_binding(hold));\n                }')
    start = source.index("void vk_native_plane_finish(VkNativeImageHold *hold, uint64_t batch, int handed)")
    body = splice(source[start:], "    if (hold->plane.owner.id)\n        rc_registry_native_attachment_finish",
        '    if (hold->plane.batch == batch || hold->placed_layout.at.recording.part == batch)\n'
        '        placed_cut_lifecycle(hold, NULL, handed ? "part-completed" : "part-canceled", (RcRegistryPosition){0}, batch);\n'
        '    if (hold->plane.owner.id)\n        rc_registry_native_attachment_finish')
    source = source[:start] + body
    if frontier:
        start = source.index("int vk_native_placed_transfer_version(")
        end = source.index("\n}\n", start)
        body = splice(source[start:end], '    plat_rmutex_unlock(&cmd_lock);',
            '    placed_cut_at_read(hold, read, exact);\n    plat_rmutex_unlock(&cmd_lock);')
        source = source[:start] + body + source[end:]
    return source


def uses(source):
    start = source.index("const VkTexImage *vk_texture_placed_transfer_load(")
    end = source.index("\nvoid vk_texture_attachment_written(", start)
    function = source[start:end]
    function = splice(function, "    lock();", '''    unsigned watch = 0;
    if (chosen->format == VK_FORMAT_D32_SFLOAT && rt_knob("PLACED_CUT_WATCH", "0") && frame_step_world_us() >= 0) {
        static unsigned requests[2];
        const unsigned case_id = chosen->width == 2580 && chosen->height == 1080 ? 1 :
                                 chosen->width == 1290 && chosen->height == 540 ? 2 : 0;
        if (case_id && __atomic_fetch_add(&requests[case_id - 1], 1, __ATOMIC_RELAXED) < 4) watch = case_id;
    }
    extern void rc_registry_placed_cut_query(unsigned);
    if (watch) rc_registry_placed_cut_query(watch);
    lock();''')
    function = splice(function, "    const VkTexImage *selected = NULL;", '''    const VkTexImage *selected = NULL;
    const char *result = "selected-image-retired";''')
    function = splice(function, "        if (hold && vk_native_placed_transfer_version(hold, chosen, at, version)) {", '''        result = hold ? "placed-version-unavailable" : "original-use-hold-unavailable";
        if (hold && vk_native_placed_transfer_version(hold, chosen, at, version)) {''')
    function = splice(function, "            if (active || queued) {", '''            result = "prior-part-unhanded";
            if (watch) {
                unsigned historical_state = 255;
                uint64_t historical_fence = 0;
                for (const TextureUseBatch *p = texture_uses.sealed_head; p; p = p->next) if (p->id == version->recording.part) {
                    historical_state = __atomic_load_n(&p->handover, __ATOMIC_ACQUIRE);
                    historical_fence = p->fence;
                    break;
                }
                rt_log("resource-core placed-cut queue subject=%u active=%d queued=%d complete=%d "
                       "producer_fence=%llu producer_part=%llu producer_command=%#llx found_fence=%llu found_state=%u "
                       "reader_fence=%llu reader_part=%llu reader_command=%#llx",
                       watch, active, queued, version->completed, (unsigned long long)version->output.scene,
                       (unsigned long long)version->recording.part, (unsigned long long)version->recording.command,
                       (unsigned long long)historical_fence, historical_state, (unsigned long long)fence,
                       (unsigned long long)batch, (unsigned long long)vk_exec_recording_command());
            }
            if (active || queued) {''')
    function = splice(function, "                if (selected) *read_part = batch;", '''                result = selected ? "selected" : "current-content-unproved";
                if (selected) *read_part = batch;''')
    function = splice(function, "    unlock();", '''    unlock();
    if (watch) {
        rc_registry_placed_cut_query(0);
        rt_log("resource-core placed-cut transfer subject=%u result=%s read_scene=%llu read_ordinal=%llu image=%p width=%u height=%u",
               watch, result, (unsigned long long)at.scene, (unsigned long long)at.ordinal,
               (void *)chosen->image, chosen->width, chosen->height);
    }''')
    return source[:start] + function + source[end:]


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=HERE / "proposal")
    parser.add_argument("--frontier-parent", type=Path, help="use the exact independently verified frontier candidate")
    args = parser.parse_args()
    base = args.frontier_parent.resolve(strict=True) if args.frontier_parent else BASE
    verified = json.loads((base / "verified-build.json").read_bytes())
    raw = (base / "input-manifest.json").read_bytes()
    assert sha256(raw).hexdigest() == verified["input_manifest_sha256"]
    expected = json.loads(raw)["effective_source_inputs"]
    functions = {"resource_core_registry.c": lambda source: registry(source, bool(args.frontier_parent)),
                 "vk_native_image_plane_memory.inc": lambda source: memory(source, bool(args.frontier_parent)),
                 "vk_texture_uses.h": uses}
    outputs = {}
    for name, fn in functions.items():
        target = "runtime/" + name
        raw = (base / "inputs" / target).read_bytes()
        assert sha256(raw).hexdigest() == expected[target]
        data = fn(raw.decode().replace("\r\n", "\n")).encode()
        out = args.out / target
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_bytes(data)
        outputs[target] = {"original": expected[target], "sha256": sha256(data).hexdigest()}
    evidence = {"parent_exe_sha256": verified["sha256"],
                "files": outputs, "units": ["resource_core_registry.c", "vk_memory.c", "vk_texture.c"]}
    (args.out / "composition-manifest.json").write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
