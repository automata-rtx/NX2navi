"""Report the exact placed attachment preparation gate at its destructive fallback."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
from runpy import run_path
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
one = run_path(str(HERE / "compose_placed_lifecycle.py"))["edit"]


def history(text):
    start = text.index("int vk_native_effect_plane_check(")
    end = text.index("\nVkNativeEffectResult vk_native_effect_writer_check", start)
    replacement = """const char *vk_native_effect_plane_decline(RcInterval mapped, RcRegistryPosition output) {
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
"""
    return text[:start] + replacement + text[end:]


def texture_uses(text):
    start = text.index("static int texture_placed_prepare_locked(")
    end = text.index("\nstatic int texture_placed_inline_initialize_locked", start)
    return (text[:start] + """static const char *texture_placed_prepare_checked_locked(const tex_t *texture, const VkTexImage *image,
        uint64_t fence, int whole, int require_effect, VkImagePlaneWrite *out, uint64_t *part) {
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read) || (read.ordinal & 1) || fence != vk_exec_recording_fence()) return "recording-cut";
    const RcRegistryPosition output = {read.scene, read.ordinal | 1};
    if (part) {
        const TextureUseBatch *active = texture_use_active(fence, 0);
        *part = active ? active->id : 0;
    }
    VkNativeMapping mapping;
    if (!vk_native_mapping_capture(texture, &mapping)) return "original-mapping";
    if (require_effect) {
        const char *reason = vk_native_effect_plane_decline(mapping.interval, output);
        if (reason) return reason;
    }
    uint64_t batch = 0;
    VkImagePlane plane;
    VkNativeImageHold *hold = texture_native_use(texture, image->image, &batch, 1, NULL);
    if (part && batch) *part = batch;
    if (!hold) return "carrier-hold";
    if (!vk_native_placed_plane_prepare(hold, texture, image, &plane)) return "placement-receipt";
    RcRegistryNativeAttachment prior;
    if (!whole && !vk_native_plane_attachment_read(hold, image, read,
            (RcRegistryNativeRecording){batch, vk_exec_recording_command()}, &plane, &prior)) return "previous-version";
    if (require_effect && !resource_effects_image_prepare_intervals((uint64_t)(uintptr_t)image->image, &plane.interval, 1))
        return "actual-declaration";
    *out = (VkImagePlaneWrite){.plane = plane, .native = hold, .output = output, .batch = batch, .preserves = !whole};
    return NULL;
}

static int texture_placed_prepare_locked(const tex_t *texture, const VkTexImage *image, uint64_t fence, int whole,
                                         int require_effect, VkImagePlaneWrite *out) {
    return texture_placed_prepare_checked_locked(texture, image, fence, whole, require_effect, out, NULL) == NULL;
}
""" + text[end:])


def texture_draw(text):
    start = text.index("int vk_texture_placed_attachment_written(")
    end = text.index("\nint vk_texture_placed_discard", start)
    return text[:start] + """const char *vk_texture_placed_attachment_written(const tex_t *texture, const VkTexImage *image,
                                                 uint64_t fence, uint64_t *part) {
    VkImagePlaneWrite directed;
    VkPlacedLayout layout;
    lock();
    const char *reason = texture_placed_prepare_checked_locked(texture, image, fence, 1, 1, &directed, part);
    if (!reason) {
        if (!vk_native_placed_layout_current(directed.native, image, &layout)) reason = "established-layout";
        else {
            const int active = layout.at.recording.part == directed.batch &&
                layout.at.recording.command == vk_exec_recording_command();
            if (!active && !layout.completed &&
                !texture_placed_recording_handed(layout.at.recording.part, layout.at.initialized.scene, fence))
                reason = "layout-handoff";
            else reason = vk_native_placed_attachment_issued(&directed, layout);
        }
    }
    unlock();
    return reason;
}
""" + text[end:]


def exec_source(text):
    before = """                const int same = target->tex && attachment_same_plane(target, target->img);
                if (same && vk_texture_placed_attachment_written(target->tex, target->img, ex->fence)) {
                    vk_texture_attachment_storage_written(target->image, target->img->addr);
                    continue;
                }
                vk_native_placed_unknown_write_reason((VkImage)(uintptr_t)t->binding.image,
                    same ? "draw-output-rejected" : "draw-target-shape");"""
    after = """                const int same = target->tex && attachment_same_plane(target, target->img);
                uint64_t part = 0;
                const char *reason = same ?
                    vk_texture_placed_attachment_written(target->tex, target->img, ex->fence, &part) : "draw-target-shape";
                if (!reason) {
                    vk_texture_attachment_storage_written(target->image, target->img->addr);
                    continue;
                }
                vk_native_placed_unknown_draw_write((VkImage)(uintptr_t)t->binding.image, reason, part);"""
    return one(text, before, after)


def plane_memory(text):
    start = text.index("int vk_native_placed_attachment_issued(")
    end = text.index("\n}\n", start) + len("\n}\n")
    issuer = text[start:end]
    issuer = one(issuer, "int vk_native_placed_attachment_issued(", "const char *vk_native_placed_attachment_issued(")
    issuer = one(issuer, "    if (!hold) return 0;", '    if (!hold) return "missing-publication-hold";')
    issuer = one(issuer, "    int published = 0;", '    const char *failure = "changed-publication-receipt";')
    issuer = one(issuer, """        if (rc_registry_placed_image_written(registry, binding, plane->interval, write->output, 0) &&
            (same_output || rc_registry_placed_attachment_advance(registry, binding, plane->birth, write->output, recording,
                                                           plane->initialization.initialized)) &&
            placed_plane_effect_locked(hold, write->output)) {""", """        if (!rc_registry_placed_image_written(registry, binding, plane->interval, write->output, 0))
            failure = "placement-writer-horizon";
        else if (!same_output && !rc_registry_placed_attachment_advance(registry, binding, plane->birth, write->output,
                                                                         recording, plane->initialization.initialized))
            failure = "attachment-advance";
        else if (!placed_plane_effect_locked(hold, write->output))
            failure = "emitted-attachment-extent";
        else {""")
    issuer = one(issuer, "            published = 1;", "            failure = NULL;")
    issuer = one(issuer, """        if (!published) {
            placed_lifecycle_lost(hold, hold, "attachment-advance-rejected", write->output, write->batch);""",
        """        if (failure) {
            placed_lifecycle_lost(hold, hold, failure, write->output, write->batch);""")
    issuer = one(issuer, "    return published;", "    return failure;")
    text = text[:start] + issuer + text[end:]
    old = """void vk_native_placed_unknown_write_reason(VkImage image, const char *reason) {
    if (!image) return;
    native_image_lock();
    const VkNativeImageHold *hold = *native_image_link(image);
    if (hold && hold->pool_placement) placed_unknown_write_locked(hold, reason, (RcRegistryPosition){0}, 0);
    plat_rmutex_unlock(&cmd_lock);
}"""
    return one(text, old, """void vk_native_placed_unknown_draw_write(VkImage image, const char *reason, uint64_t part) {
    if (!image) return;
    native_image_lock();
    const VkNativeImageHold *hold = *native_image_link(image);
    if (hold && hold->pool_placement) placed_unknown_write_locked(hold, reason, (RcRegistryPosition){0}, part);
    plat_rmutex_unlock(&cmd_lock);
}

void vk_native_placed_unknown_write_reason(VkImage image, const char *reason) {
    vk_native_placed_unknown_draw_write(image, reason, 0);
}""")


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    verified = json.loads((args.parent / "verified-build.json").read_bytes())
    archive = args.parent / "source-overlay.zip"
    assert sha256(archive.read_bytes()).hexdigest() == verified["archive_sha256"]
    transforms = {
        "vk_exec.c": exec_source,
        "vk_texture_uses.h": lambda text: texture_draw(texture_uses(text)),
        "vk_native_effect_history.inc": history,
        "vk_native_effects.h": lambda text: one(text,
            "int vk_native_effect_plane_check(RcInterval, RcRegistryPosition);",
            "int vk_native_effect_plane_check(RcInterval, RcRegistryPosition);\n"
            "const char *vk_native_effect_plane_decline(RcInterval, RcRegistryPosition);"),
        "vk_native_image_plane.h": lambda text: one(one(text,
            "int vk_texture_placed_attachment_written(const tex_t *, const VkTexImage *, uint64_t fence);",
            "const char *vk_texture_placed_attachment_written(const tex_t *, const VkTexImage *, uint64_t fence, uint64_t *part);\n"
            "void vk_native_placed_unknown_draw_write(VkImage, const char *reason, uint64_t part);"),
            "int vk_native_placed_attachment_issued(const VkImagePlaneWrite *, VkPlacedLayout);",
            "const char *vk_native_placed_attachment_issued(const VkImagePlaneWrite *, VkPlacedLayout);"),
        "vk_native_image_plane_memory.inc": plane_memory,
    }
    files = {}
    (args.out / "runtime").mkdir(parents=True, exist_ok=True)
    with ZipFile(archive) as bundle:
        for name, transform in transforms.items():
            source = "runtime/" + name
            parent = bundle.read(source)
            data = transform(parent.decode()).encode()
            (args.out / source).write_bytes(data)
            files[source] = {"parent": sha256(parent).hexdigest(), "candidate": sha256(data).hexdigest()}
    manifest = args.out / "composition-manifest.json"
    manifest.write_text(json.dumps({"parent_exe_sha256": verified["sha256"], "files": files}, indent=2) + "\n", encoding="utf8")
    print(manifest, sha256(manifest.read_bytes()).hexdigest())


if __name__ == "__main__":
    main()
