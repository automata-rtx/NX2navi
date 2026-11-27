"""Retain an opaque native version after an exact same-image attachment clear."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
BASE = HERE.parent / "resource-core-hybrid-canonical-frontier-on-inline"
BASE_SHA = "8ef0d12d0bdfb90e189056aaa3c9ac21d662f7ddf6a0df53d6fef7684568ead5"
ACTIVE = HERE.parent / "resource-core-hybrid-finite-mirror-ordered"
ACTIVE_SHA = "56a6df9d698f723a84829f8c4737978e36fd55be247936ff085c55a49ae6cf98"


def splice(text, before, after):
    if text.count(before) != 1:
        raise ValueError(f"Expected one exact anchor: {before!r}")
    return text.replace(before, after, 1)


def replay(text):
    text = splice(text, "vk_texture_placed_attachment_written(target->tex, target->img, ex->fence)) {",
        "vk_texture_placed_attachment_written(target->tex, target->img, ex->fence, 1)) {")
    return splice(text, '''    if (!vk_texture_plane_issued(&retained, bit & 0x100 ? OP_CLEAR_DS : OP_CLEAR_COLOR)) {
        if (target->img && target->img->bound) vk_native_placed_unknown_write(target->image);
        vk_native_plane_revoke(target->image);
    }
''', '''    if (!vk_texture_plane_issued(&retained, bit & 0x100 ? OP_CLEAR_DS : OP_CLEAR_COLOR)) {
        const int placed = target->img && target->img->bound;
        const int same_plane = placed && target->tex && a->aspectMask == target->aspect &&
                               attachment_same_plane(target, target->img);
        // A clear of this attachment still writes its native representation when preceding defined texels
        // cannot be certified. The exact native output keeps the existing layout cut and drops the seed claim.
        if (same_plane && vk_texture_placed_attachment_written(target->tex, target->img, ex->fence, 0)) {
            vk_texture_attachment_storage_written(target->image, target->img->addr);
        } else {
            if (placed) vk_native_placed_unknown_write(target->image);
            vk_native_plane_revoke(target->image);
        }
    }
''')


def header(text):
    text = splice(text, "int vk_native_placed_attachment_issued(const VkImagePlaneWrite *, VkPlacedLayout);",
        "int vk_native_placed_attachment_issued(const VkImagePlaneWrite *, VkPlacedLayout, int preserve_seed);")
    return splice(text, "int vk_texture_placed_attachment_written(const tex_t *, const VkTexImage *, uint64_t fence);",
        "int vk_texture_placed_attachment_written(const tex_t *, const VkTexImage *, uint64_t fence, int preserve_seed);")


def uses(text):
    text = splice(text, "int vk_texture_placed_attachment_written(const tex_t *texture, const VkTexImage *image, uint64_t fence) {",
        "int vk_texture_placed_attachment_written(const tex_t *texture, const VkTexImage *image, uint64_t fence,\n"
        "                                         int preserve_seed) {")
    return splice(text, "published = vk_native_placed_attachment_issued(&directed, layout);",
        "published = vk_native_placed_attachment_issued(&directed, layout, preserve_seed);")


def memory(text):
    text = splice(text, "int vk_native_placed_attachment_issued(const VkImagePlaneWrite *write, VkPlacedLayout established) {",
        "int vk_native_placed_attachment_issued(const VkImagePlaneWrite *write, VkPlacedLayout established, int preserve_seed) {")
    text = splice(text, '''        if (rc_registry_placed_image_written(registry, binding, plane->interval, write->output, 0) &&
            (same_output || rc_registry_placed_attachment_advance(registry, binding, plane->birth, write->output, recording,
                                                           plane->initialization.initialized)) &&
            placed_plane_effect_locked(hold, write->output)) {
            placed_overlap_written(hold, 0);
''', '''        const RcRegistryNativeImageOrder seed = preserve_seed ? plane->initialization : (RcRegistryNativeImageOrder){0};
        if (!preserve_seed && same_output) rc_registry_native_attachment_discard(registry, binding);
        if (rc_registry_placed_image_written(registry, binding, plane->interval, write->output, 0) &&
            ((preserve_seed && same_output) || rc_registry_placed_attachment_advance(registry, binding, plane->birth,
                                                         write->output, recording, seed.initialized)) &&
            placed_plane_effect_locked(hold, write->output)) {
            placed_overlap_written(hold, 0);
            plane->initialization = seed;
            if (!preserve_seed) hold->placed_frontier = (RcRegistryOpaqueFrontier){0};
''')
    return text


def digest(raw):
    return sha256(raw).hexdigest()


def compose(output, base, expected_parent):
    parent = json.loads((base / "verified-build.json").read_bytes())
    inputs = (base / "input-manifest.json").read_bytes()
    archive = base / "source-overlay.zip"
    assert parent["sha256"] == expected_parent and digest(inputs) == parent["input_manifest_sha256"]
    assert digest(archive.read_bytes()) == parent["archive_sha256"]
    source = base / "inputs" / "runtime"
    effective = json.loads(inputs)["effective_source_inputs"]
    spec = {"parent_exe_sha256": expected_parent, "layout_changes": False, "files": {}}
    with ZipFile(archive) as verified_overlay:
        for name, transform in {"vk_exec.c": replay, "vk_native_image_plane.h": header,
                                "vk_texture_uses.h": uses, "vk_native_image_plane_memory.inc": memory}.items():
            member = "runtime/" + name
            raw = (source / name).read_bytes()
            assert digest(raw) == effective[member]
            assert raw == verified_overlay.read(member)
            result = transform(raw.decode("utf-8").replace("\r\n", "\n")).encode()
            file = output / member
            file.parent.mkdir(parents=True, exist_ok=True)
            if file.exists() and file.read_bytes() != result:
                raise ValueError(f"Conflicting existing composition: {file}")
            file.write_bytes(result)
            spec["files"][member] = {"sha256": digest(result), "parent_input_sha256": digest(raw)}
    (output / "composition-manifest.json").write_text(json.dumps(spec, indent=2) + "\n", encoding="utf-8")
    print(output)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--frontier", action="store_true", help="reconstruct the original queue-frontier source draft")
    args = parser.parse_args()
    root, expected = (BASE, BASE_SHA) if args.frontier else (ACTIVE, ACTIVE_SHA)
    compose(args.out or (HERE / ("attachment-source" if args.frontier else "attachment-on-56a6")), root, expected)
