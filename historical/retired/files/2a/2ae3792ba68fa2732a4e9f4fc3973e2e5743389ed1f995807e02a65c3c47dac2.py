"""Attach the issue-level volume witness to an exact archived drawing unit."""
import argparse
from hashlib import sha256
import json
from pathlib import Path


HERE = Path(__file__).resolve().parent


def replace(text, old, new):
    assert text.count(old) == 1, old
    return text.replace(old, new)


def compose(source):
    text = replace(source, "    int flat3d_pool_ready;",
        """    struct VolumeSampleObserved {
        VkImage image, source;
        VkImageView view;
        uint64_t address;
        uint32_t width, height, depth, layers, levels;
        VkFormat format;
        int derived;
    } volume_candidates[8], volume_selected[2];
    RcRegistryPosition volume_position;
    unsigned volume_cursor;
    int volume_pooled;
    int flat3d_pool_ready;""")
    text = replace(text, "static _Thread_local int flat3d_pool_consuming;",
        'typedef struct VolumeSampleObserved VolumeSampleObserved;\n'
        '#include "volume_observer.inc"\n\nstatic _Thread_local int flat3d_pool_consuming;')
    text = replace(text, "    VkImageViewType vt = res_view_type(rtype);\n    int ms",
        "    const VkTexImage *volume_source = img;\n    VkImageViewType vt = res_view_type(rtype);\n    int ms")
    text = replace(text,
        """    if (found) return found;
    VkImageViewCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img->image, .viewType = vt,""",
        """    if (found) {
        if (!storage && vt == VK_IMAGE_VIEW_TYPE_3D) volume_observer_note(ex, volume_source, img, found, vf);
        return found;
    }
    VkImageViewCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img->image, .viewType = vt,""")
    text = replace(text, "    if (vkCreateImageView(vk_ctx()->device, &ci, NULL, &view) != VK_SUCCESS) return VK_NULL_HANDLE;\n"
        "    // Captured instances",
        "    if (vkCreateImageView(vk_ctx()->device, &ci, NULL, &view) != VK_SUCCESS) return VK_NULL_HANDLE;\n"
        "    if (!storage && vt == VK_IMAGE_VIEW_TYPE_3D) volume_observer_note(ex, volume_source, img, view, vf);\n"
        "    // Captured instances")
    text = replace(text, "    plane_sample_issued(ex);\n    DrawCtx *cx = ex->dc;",
        "    plane_sample_issued(ex);\n    volume_observer_issued(ex);\n    DrawCtx *cx = ex->dc;")
    return replace(text, "        cx->RS.volatile_ = 1;   // the pools may change under an equal draw: build the next one again\n"
        "        PC_TIME(cx, PCT_POOL, prep_pool_start);\n    }\n    if (skip) {",
        "        cx->RS.volatile_ = 1;   // the pools may change under an equal draw: build the next one again\n"
        "        PC_TIME(cx, PCT_POOL, prep_pool_start);\n    }\n    volume_observer_bound(ex, d, nd, info->pool);\n    if (skip) {")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("parent_runtime", type=Path)
    args = parser.parse_args()
    out = HERE / "lane"
    runtime = out / "runtime"
    runtime.mkdir(parents=True, exist_ok=True)
    name = "vk_exec_draw.c"
    source = (args.parent_runtime / name).read_bytes()
    changed = compose(source.decode("utf-8")).encode("utf-8")
    (runtime / name).write_bytes(changed)
    observer = (HERE / "volume_observer.inc").read_bytes()
    (runtime / "volume_observer.inc").write_bytes(observer)
    manifest = {"files": {
        f"runtime/{name}": {"parent": sha256(source).hexdigest(), "candidate": sha256(changed).hexdigest()},
        "runtime/volume_observer.inc": {"candidate": sha256(observer).hexdigest()},
    }, "rebuild_units": [name]}
    (out / "composition-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
