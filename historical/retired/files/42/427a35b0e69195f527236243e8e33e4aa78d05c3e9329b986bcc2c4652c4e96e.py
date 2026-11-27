"""Observe why the exact selected placed D32 birth has no transferable version."""
import argparse
from hashlib import sha256
import json
from pathlib import Path


def edit(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f"expected one source anchor: {old[:120]}")
    return text.replace(old, new)


def memory(text):
    text = edit(text, "static void native_plane_forget(VkNativeImageHold *hold) {",
        '#include "placed_lifecycle_observer.inc"\n\nstatic void native_plane_forget(VkNativeImageHold *hold) {')
    text = edit(text, '    native_plane_watch_lost(&hold->plane, "plane-retired-before-load");',
        '    placed_lifecycle_lost(hold, NULL, "retire", (RcRegistryPosition){0}, 0);\n'
        '    native_plane_watch_lost(&hold->plane, "plane-retired-before-load");')
    text = edit(text, "static void placed_overlap_written(const VkNativeImageHold *writer, int include_self) {",
        "static void placed_overlap_written(const VkNativeImageHold *writer, int include_self, const char *reason,\n"
        "                                   RcRegistryPosition at, uint64_t part) {")
    text = edit(text, "        rc_registry_native_attachment_discard(rc_registry_runtime(), binding);",
        '        placed_lifecycle_lost(peer, writer, peer == writer ? reason : "physical-alias-write", at, part);\n'
        "        rc_registry_native_attachment_discard(rc_registry_runtime(), binding);")
    text = edit(text,
        "static void placed_unknown_write_locked(const VkNativeImageHold *writer) {\n"
        "    placed_overlap_written(writer, 1);\n}\n\nvoid vk_native_placed_unknown_write(VkImage image) {",
        "static void placed_unknown_write_locked(const VkNativeImageHold *writer, const char *reason,\n"
        "                                        RcRegistryPosition at, uint64_t part) {\n"
        "    placed_overlap_written(writer, 1, reason, at, part);\n}\n\n"
        "void vk_native_placed_unknown_write_reason(VkImage image, const char *reason) {")
    text = edit(text, "    if (hold && hold->pool_placement) placed_unknown_write_locked(hold);",
        "    if (hold && hold->pool_placement) placed_unknown_write_locked(hold, reason, (RcRegistryPosition){0}, 0);")
    text = edit(text, "        placed_unknown_write_locked(hold);\n        return 0;",
        '        placed_unknown_write_locked(hold, "authored-write-rejected", output, recording.part);\n'
        "        return 0;")
    text = edit(text, "    if ((!whole && !placed_plane_predecessor_locked(hold, read, recording, &prior)) ||\n"
        "        !rc_registry_placed_image_written(registry, binding, plane->interval, output, whole) ||\n"
        "        !rc_registry_native_attachment_write(registry, binding, plane->birth, output, recording, whole) ||\n"
        "        (authored && !placed_plane_effect_locked(hold, output))) {\n"
        "        rc_registry_native_attachment_discard(registry, binding);",
        "    const char *failure = NULL;\n"
        "    if (!whole && !placed_plane_predecessor_locked(hold, read, recording, &prior))\n"
        '        failure = "plane-write-missing-predecessor";\n'
        "    else if (!rc_registry_placed_image_written(registry, binding, plane->interval, output, whole))\n"
        '        failure = "plane-write-placement-rejected";\n'
        "    else if (!rc_registry_native_attachment_write(registry, binding, plane->birth, output, recording, whole))\n"
        '        failure = "plane-write-recording-rejected";\n'
        "    else if (authored && !placed_plane_effect_locked(hold, output))\n"
        '        failure = "plane-write-effect-rejected";\n'
        "    if (failure) {\n"
        "        placed_lifecycle_lost(hold, hold, failure, output, recording.part);\n"
        "        rc_registry_native_attachment_discard(registry, binding);")
    text = edit(text, "    placed_overlap_written(hold, 0);\n    // The registry tracks opaque backing hazards.",
        "    placed_overlap_written(hold, 0, NULL, output, recording.part);\n"
        "    // The registry tracks opaque backing hazards.")
    text = edit(text, "    const int exact = placed_transfer_shape(hold, chosen) && rc_registry_placed_image_version(rc_registry_runtime(),\n"
        "        plane_binding(hold), hold->plane.birth, read, version);",
        "    const int shape = placed_transfer_shape(hold, chosen);\n"
        "    const int exact = shape && rc_registry_placed_image_version(rc_registry_runtime(),\n"
        "        plane_binding(hold), hold->plane.birth, read, version);\n"
        "    placed_lifecycle_copy(hold, read, shape, exact ? version : NULL);")
    text = edit(text, "        placed_overlap_written(hold, 1);",
        '        placed_overlap_written(hold, 1, "layout-discard", write->output, write->batch);')
    text = edit(text, "            placed_overlap_written(hold, 0);\n"
        "            plane->output", "            placed_overlap_written(hold, 0, NULL, write->output, write->batch);\n"
        "            plane->output")
    text = edit(text, "        if (!published) {\n            rc_registry_native_attachment_discard(registry, binding);",
        "        if (!published) {\n"
        '            placed_lifecycle_lost(hold, hold, "attachment-advance-rejected", write->output, write->batch);\n'
        "            rc_registry_native_attachment_discard(registry, binding);")
    text = edit(text, "                placed_overlap_written(hold, 0);",
        "                placed_overlap_written(hold, 0, NULL, write->output, write->batch);")
    text = edit(text, "                if (recording.part) placed_unknown_write_locked(hold);\n"
        "                else rc_registry_native_attachment_discard(rc_registry_runtime(), plane_binding(hold));",
        '                if (recording.part) placed_unknown_write_locked(hold, "attachment-update-rejected", output, recording.part);\n'
        "                else {\n"
        '                    placed_lifecycle_lost(hold, hold, "attachment-without-recording", output, 0);\n'
        "                    rc_registry_native_attachment_discard(rc_registry_runtime(), plane_binding(hold));\n"
        "                }")
    text = edit(text, "void vk_native_plane_finish(VkNativeImageHold *hold, uint64_t batch, int handed) {\n"
        "    native_image_lock();",
        "void vk_native_plane_finish(VkNativeImageHold *hold, uint64_t batch, int handed) {\n"
        "    native_image_lock();\n"
        "    if (!handed && (hold->plane.batch == batch || hold->placed_layout.at.recording.part == batch))\n"
        '        placed_lifecycle_lost(hold, NULL, "known-unhanded", hold->plane.output, batch);')
    return edit(text, '        native_plane_watch_lost(&hold->plane, "compatibility-write-before-load");',
        '        placed_lifecycle_lost(hold, hold, "compatibility-revoke", (RcRegistryPosition){0}, 0);\n'
        '        native_plane_watch_lost(&hold->plane, "compatibility-write-before-load");')


def exec_source(text):
    text = edit(text, "                if (target->tex && attachment_same_plane(target, target->img) &&\n"
        "                    vk_texture_placed_attachment_written(target->tex, target->img, ex->fence)) {",
        "                const int same = target->tex && attachment_same_plane(target, target->img);\n"
        "                if (same && vk_texture_placed_attachment_written(target->tex, target->img, ex->fence)) {")
    text = edit(text, "vk_native_placed_unknown_write((VkImage)(uintptr_t)t->binding.image);",
        "vk_native_placed_unknown_write_reason((VkImage)(uintptr_t)t->binding.image,\n"
        '                    same ? "draw-output-rejected" : "draw-target-shape");')
    text = edit(text, "            vk_native_placed_unknown_write(target->image);",
        '            vk_native_placed_unknown_write_reason(target->image, attachment->loadOp == VK_ATTACHMENT_LOAD_OP_DONT_CARE ?\n'
        '                "initial-pass-discard-rejected" : "initial-pass-clear-rejected");')
    text = edit(text, "if (target->img && target->img->bound) vk_native_placed_unknown_write(target->image);",
        'if (target->img && target->img->bound) vk_native_placed_unknown_write_reason(target->image, "scissored-clear-rejected");')
    old = "if (t->img && t->img->bound) vk_native_placed_unknown_write(t->image);"
    if text.count(old) != 2:
        raise ValueError("expected both full attachment clear anchors")
    text = text.replace(old,
        'if (t->img && t->img->bound) vk_native_placed_unknown_write_reason(t->image, "full-attachment-clear-rejected");')
    return text


def transfer(text):
    for expression, reason in (("s.img->image", "copy-buffer-to-image"), ("d.img->image", "copy-image-to-image"),
                               ("img->image", "clear-texture-rejected")):
        text = edit(text, f"vk_native_placed_unknown_write({expression});",
            f'vk_native_placed_unknown_write_reason({expression}, "{reason}");')
    return text


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    parser.add_argument("lane", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    target = args.out / "runtime"
    target.mkdir(parents=True, exist_ok=True)
    transforms = {
        "vk_native_image_plane.h": lambda text: edit(text, "void vk_native_placed_unknown_write(VkImage);",
            "void vk_native_placed_unknown_write_reason(VkImage, const char *);\n"
            "#define vk_native_placed_unknown_write(image) vk_native_placed_unknown_write_reason((image), __func__)"),
        "vk_native_image_plane_memory.inc": memory,
        "vk_exec.c": exec_source,
        "vk_exec_xfer.c": transfer,
    }
    files = {}
    for name, transform in transforms.items():
        path = args.lane / name
        if not path.exists():
            path = args.base / name
        original = path.read_bytes()
        candidate = transform(original.decode()).encode()
        (target / name).write_bytes(candidate)
        files[f"runtime/{name}"] = {"parent": sha256(original).hexdigest(), "candidate": sha256(candidate).hexdigest()}
    extra = Path(__file__).with_name("placed_lifecycle_observer.inc")
    data = extra.read_bytes()
    (target / extra.name).write_bytes(data)
    files[f"runtime/{extra.name}"] = {"candidate": sha256(data).hexdigest()}
    (args.out / "composition-manifest.json").write_text(json.dumps({"files": files,
        "rebuild_units": ["vk_memory.c", "vk_exec.c", "vk_exec_xfer.c"]}, indent=2) + "\n", encoding="utf8")


if __name__ == "__main__":
    main()
