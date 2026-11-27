"""Build a save-free bound-image replay derivative with original draw and copy commands."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path, PurePosixPath
import runpy
from zipfile import ZIP_DEFLATED, ZipFile

HERE = Path(__file__).resolve().parent
STAGE = HERE.parent
BUILD = STAGE.parent
CHECK = runpy.run_path(str(STAGE / "check_source.py"))
FIXTURES = BUILD / "resource-core-hybrid-placed/focused-native"
ATTACHMENTS = BUILD / "resource-core-hybrid-11d/focused-native/attachment.inc"
UNITS = set(CHECK["UNITS"]) | {"vk_exec_probe.c"}


def one(source, before, after):
    if source.count(before) != 1:
        raise ValueError(f"Expected one focused Vulkan seam: {before[:95]}")
    return source.replace(before, after, 1)


def fixture(out, original, payloads):
    pinned = FIXTURES / "driver-r2"
    exact = json.loads((pinned / "verified-build.json").read_bytes())
    assert CHECK["sha"](pinned / "probe-sources.zip") == exact["source_archive_sha256"]
    with ZipFile(pinned / "probe-sources.zip") as bundle:
        payloads["runtime/focused_transfer_probe.inc"] = bundle.read("runtime/focused_transfer_probe.inc")
    attachment = ATTACHMENTS.read_text(encoding="utf-8")
    geometry, end = attachment.index("enum {"), attachment.index("static int xi_check(")
    start = attachment.index("static uint8_t *xi_readback(")
    last = attachment.index("\n}\n", start) + 3
    helper = (attachment[geometry:end] + attachment[start:last]).replace("XI_WIDTH = 37, XI_HEIGHT = 23", "XI_WIDTH = 256, XI_HEIGHT = 64")
    helper += '''
static int c0_map(const GfxBackend *b, pool_t *window, const pool_t *physical) {
    const nvn_mapping_t mapping = {(const NVNmemoryPool *)(const void *)physical, 0, 0, 0x100000, 0, 0};
    return b->pool_map_virtual(window, 1, &mapping);
}
void vk_exec_probe_shader(const uint8_t *, const GfxShader *);
uint64_t vk_sync_handed_final_fence(void);
'''
    payloads["runtime/focused_placed_geometry.inc"] = helper.encode()
    payloads["runtime/focused_placed_attachment.inc"] = (HERE / "attachment_transfer.inc").read_bytes()
    words, digests = runpy.run_path(str(HERE / "shader.py"))["generate"](out)
    payloads["runtime/focused_placed_spv.h"] = words
    probe = original("vk_exec_probe.c")
    anchor = "int probe_vkexec(void) {"
    probe = one(probe, anchor, '''#include "vk_texture_lifetime.h"
#include "focused_placed_geometry.inc"
#include "focused_transfer_probe.inc"
#include "focused_placed_attachment.inc"

''' + anchor)
    anchor = "    uint8_t *guest = (uint8_t *)(uintptr_t)heap;"
    probe = one(probe, anchor, anchor + '''
    const char *placed = getenv("NX2NAVI_PLACED_PROBE");
    if (placed) {
        const int bad = !strcmp(placed, "draw") ? fp_rendered_depth(b, guest, 1, 0) :
            !strcmp(placed, "waited") ? fp_rendered_depth(b, guest, 0, 0) :
            !strcmp(placed, "opaque") ? fp_rendered_depth(b, guest, 0, 1) : focused_transfer(b, guest, (unsigned)atoi(placed));
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
''')
    payloads["runtime/vk_exec_probe.c"] = probe.encode()
    exec = original("vk_exec.c")
    anchor = "    return ex->recorded - part_start;   // what the last part holds"
    exec = one(exec, anchor, "    extern int focused_transfer_disposition(uint64_t, int);\n"
        "    return focused_transfer_disposition(ex->fence, ex->recorded - part_start);")
    payloads["runtime/vk_exec.c"] = exec.encode()
    xfer = original("vk_exec_xfer.c")
    xfer = one(xfer, '!rt_knob("NATIVE_TRANSFER_TRACE", "0") || frame_step_world_us() < 0', '!rt_knob("NATIVE_TRANSFER_TRACE", "0")')
    anchor = "    if (!sub_resolve(p->tex, &p->view, p->has_view, &p->r, 1, to_image, &s)) return;"
    xfer = one(xfer, anchor, anchor + '''
    extern int focused_placed_opaque_copy_target(uintptr_t);
    if (!to_image && focused_placed_opaque_copy_target((uintptr_t)p->tex->mem)) {
        const RcRegistryPosition at = vk_exec_resource_position();
        VkImagePlane bound;
        RcRegistryNativeAttachment version;
        uint64_t part = 0;
        const VkTexImage *direct = vk_texture_attachment_load(p->tex, s.img, at, ex->fence, &bound, &version, &part);
        const VkTexImage *canonical = vk_texture_plane_load(p->tex, NULL, 0, VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
            at, ex->fence, s.img->image, NULL, NULL);
        rt_log("focused-placed-opacity: scene=%llu actual=%d canonical=%d defined=%d part=%llu",
            (unsigned long long)at.scene, direct && direct->image == s.img->image, !!canonical,
            direct && rc_registry_position_valid(version.initialized), (unsigned long long)part);
    }
''')
    fill = "        vkCmdFillBuffer(ex->cb, d.buffer, d.offset, n, p->value);"
    xfer = one(xfer, fill, fill + '''
        if (n == 256 && d.alloc && nvn_gpu_only(dst)) {
            VkMemSpan actual;
            const int exact = vk_mem_lookup(dst, n, &actual) && actual.alloc == d.alloc && actual.buffer == d.buffer &&
                actual.alloc_offset == d.alloc_offset;
            rt_log("focused-placement-fill: scene=%llu bytes=%llu address=%#llx buffer=%p actual=%d",
                (unsigned long long)ex->fence, (unsigned long long)n, (unsigned long long)dst, (void *)d.buffer, exact);
        }
''')
    payloads["runtime/vk_exec_xfer.c"] = xfer.encode()
    uses = original("vk_texture_uses.h")
    anchor = "static int texture_placed_inline_initialize_locked(Tex *e, int cleared) {"
    uses = one(uses, anchor, anchor + '''
    extern int focused_placed_forget_seed(uintptr_t);
    if (focused_placed_forget_seed(e->pub.addr)) cleared = 0;  // Withhold only the test seed certificate.
''')
    payloads["runtime/vk_texture_uses.h"] = uses.encode()
    return exact["sha256"], digests


def build(parent, source, out, syntax):
    assert out.parent == HERE and not (out / "verified-build.json").exists()
    out.mkdir(exist_ok=True)
    pins, manifest = CHECK["PINS"]["pin"](parent, CHECK["PINS"]["PARENTS"][parent.name.removeprefix("resource-core-hybrid-")])
    source_path = source / "composition-manifest.json"
    composition = CHECK["read"](source_path)
    assert composition["parent_exe_sha256"] == pins["sha256"]
    recipe = runpy.run_path(str(parent / "build_candidate.py"))
    check = recipe["check_hash"]
    check(parent / "link.rsp", manifest["link_response_sha256"])
    ordered = recipe["read_response"](parent / "link.rsp")
    available = {**manifest["baseline_link_inputs"], **manifest["recompiled_objects"]}
    recipe["check_hashes"]({str(path): available[str(path)] for path in ordered})
    recipe["check_hashes"](manifest["generated_or_external_inputs"])
    recipe["check_hashes"](manifest["additional_link_inputs"])
    with ZipFile(parent / "source-overlay.zip") as bundle:
        payloads = {name: bundle.read(name) for name in manifest["source_overlay"]}
    assert {name: sha256(raw).hexdigest() for name, raw in payloads.items()} == manifest["source_overlay"]
    for name, item in composition["files"].items():
        assert item["parent_input_sha256"] == manifest["effective_source_inputs"][name]
        data = (source / name).read_bytes()
        assert sha256(data).hexdigest() == item["sha256"]
        payloads[name] = data

    def original(name):
        key = "runtime/" + name
        if key in payloads:
            return payloads[key].decode()
        path = recipe["SOURCE"] / key
        check(path, manifest["effective_source_inputs"][key])
        return path.read_text(encoding="utf-8")

    fixture_parent, shaders = fixture(out, original, payloads)
    overlay = out / "overlay.json"
    roots = []
    for name, raw in sorted(payloads.items()):
        local = out / "inputs" / name
        recipe["materialize"](local, raw)
        roots.append({"type": "file", "name": (recipe["SOURCE"] / name).as_posix(), "external-contents": local.as_posix()})
    recipe["write_json"](overlay, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    hybrid = recipe["read_json"](recipe["HYBRID"] / "input-manifest.json")
    recipe["stage_compile_templates"](hybrid, sorted(UNITS), ordered)
    for name in UNITS:
        template = hybrid["compile"][name]
        obj, = (path for path in ordered if path.name == "rt_" + PurePosixPath(name).stem + ".o")
        template[template.index("-o") + 1] = str(obj)
    recipe["compile_units"].__globals__["OUT"] = out
    env = recipe["link_environment"](hybrid)
    commands, replacements = recipe["compile_units"](hybrid, sorted(UNITS), overlay, ordered, env, syntax)
    if syntax:
        return
    args = [arg for arg in manifest["link"] if arg not in ("-Wl,--trace", "-Wl,--no-insert-timestamp")]
    binary, link, _, response, libraries = recipe["link_candidate"]({**manifest, "link": args}, ordered, replacements, env)
    assert libraries == manifest["additional_link_inputs"]
    exe = out / "ocarina.exe"
    binary.rename(exe)
    archive = out / "probe-sources.zip"
    with ZipFile(archive, "w", compression=ZIP_DEFLATED, compresslevel=5) as bundle:
        for name, raw in sorted(payloads.items()):
            bundle.writestr(name, raw)
        for name in ("stage.py", "shader.py", "placed.vert", "placed.frag", "attachment_transfer.inc"):
            bundle.write(HERE / name, "probe/" + name)
        bundle.write(source_path, "composition-manifest.json")
    sha = CHECK["sha"]
    proof = {"sha256": sha(exe), "pinned_candidate_sha256": pins["sha256"], "pinned_candidate_source_sha256": pins["archive_sha256"],
             "placement_receipt_sha256": sha(source_path), "source_archive_sha256": sha(archive),
             "link_response_sha256": sha(response), "fixture_predecessor_sha256": fixture_parent, "synthetic_shaders": shaders,
             "changed_objects": {str(path): sha(path) for path in replacements.values()}, "compile": commands, "link": link}
    recipe["write_json"](out / "verified-build.json", proof)
    print(proof["sha256"])


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path)
    parser.add_argument("source", type=Path)
    parser.add_argument("name")
    parser.add_argument("--syntax", action="store_true")
    args = parser.parse_args()
    build(args.parent.resolve(strict=True), args.source.resolve(strict=True), (HERE / args.name).resolve(), args.syntax)
