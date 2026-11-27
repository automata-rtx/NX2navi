"""Freeze the volume and raw-copy Vulkan fixture without touching the normal candidate."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
import runpy
from zipfile import ZIP_DEFLATED, ZipFile


HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
ONE = runpy.run_path(str(HERE.parent / "compose_rows.py"))["replace"]


def digest(data):
    return sha256(data).hexdigest()


def prepare(parent, requested, source, output):
    proof = json.loads((parent / "verified-build.json").read_bytes())
    manifest_bytes = (parent / "input-manifest.json").read_bytes()
    manifest = json.loads(manifest_bytes)
    assert proof["sha256"] == requested == manifest["sha256"]
    assert digest(manifest_bytes) == proof["input_manifest_sha256"]
    archive = parent / "source-overlay.zip"
    assert digest(archive.read_bytes()) == proof["archive_sha256"]
    proposal_bytes = (source / "composition-manifest.json").read_bytes()
    delta = json.loads(proposal_bytes)
    assert delta["parent_exe_sha256"] == requested
    recipe = runpy.run_path(str(parent / "build_candidate.py"))
    inherited = manifest["effective_source_inputs"]
    with ZipFile(archive) as bundle:
        payloads = {name: bundle.read(name) for name in manifest["source_overlay"]}
    assert {name: digest(raw) for name, raw in payloads.items()} == manifest["source_overlay"]

    def exact(filename):
        name = "runtime/" + filename
        raw = payloads[name] if name in payloads else (recipe["SOURCE"] / name).read_bytes()
        assert digest(raw) == inherited[name], name
        return raw.decode().replace("\r\n", "\n")

    for name, item in delta["files"].items():
        data = (source / name).read_bytes()
        assert digest(data) == item["sha256"]
        payloads[name] = data
    probe = ONE(exact("vk_exec_probe.c"), "int probe_vkexec(void) {",
        '#include "tex.h"\n#include "focused_buffer_image_probe.inc"\n\nint probe_vkexec(void) {')
    probe = ONE(probe, "    uint64_t first = 0, last = 0;", '''    if (rt_knob("PROBE_BUFFER_IMAGE", "0")) {
        const int bad = focused_buffer_image_copy(b, guest);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
    uint64_t first = 0, last = 0;''')
    payloads["runtime/vk_exec_probe.c"] = probe.encode()
    ex = ONE(exact("vk_exec.c"), "    return ex->recorded - part_start;   // what the last part holds",
        "    extern int focused_image_copy_end(uint64_t, int);\n"
        "    return focused_image_copy_end(ex->fence, ex->recorded - part_start);")
    payloads["runtime/vk_exec.c"] = ex.encode()
    xfer = payloads["runtime/vk_exec_xfer.c"].decode()
    xfer = ONE(xfer, "        vkCmdCopyBufferToImage(ex->cb, source_buffer, s.img->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);",
        "        extern void focused_image_copy_mutate(uint64_t, uint64_t);\n"
        "        focused_image_copy_mutate(p->src, source_part);\n"
        "        vkCmdCopyBufferToImage(ex->cb, source_buffer, s.img->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);")
    payloads["runtime/vk_exec_xfer.c"] = xfer.encode()
    payloads["runtime/focused_buffer_image_probe.inc"] = (HERE / "probe.inc").read_bytes()
    roots = []
    for name, raw in sorted(payloads.items()):
        file = output / "inputs" / name
        recipe["materialize"](file, raw)
        roots.append({"type": "file", "name": (recipe["SOURCE"] / name).as_posix(), "external-contents": file.as_posix()})
    recipe["write_json"](output / "overlay.json", {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    units = ["vk_exec.c", "vk_exec_draw.c", "vk_exec_probe.c", "vk_exec_xfer.c", "vk_texture.c"]
    if "runtime/resource_command_effects.c" in delta["files"]:
        units.insert(0, "resource_command_effects.c")
    recipe["write_json"](output / "prepared.json", {"candidate": requested, "candidate_archive": proof["archive_sha256"],
        "candidate_manifest": proof["input_manifest_sha256"], "production_composition": digest(proposal_bytes),
        "runtime_hashes": {name: digest(raw) for name, raw in payloads.items()},
        "rebuild": units})


def check_and_build(parent, source, output, syntax):
    prepared = json.loads((output / "prepared.json").read_bytes())
    manifest = json.loads((parent / "input-manifest.json").read_bytes())
    recipe = runpy.run_path(str(parent / "build_candidate.py"))
    check = recipe["check_hash"]
    check(parent / "input-manifest.json", prepared["candidate_manifest"])
    check(parent / "ocarina.exe", prepared["candidate"])
    check(source / "composition-manifest.json", prepared["production_composition"])
    check(parent / "link.rsp", manifest["link_response_sha256"])
    check(parent / "source-overlay.zip", prepared["candidate_archive"])
    for name, expected in prepared["runtime_hashes"].items():
        check(output / "inputs" / name, expected)
    ordered = recipe["read_response"](parent / "link.rsp")
    objects = {**manifest["baseline_link_inputs"], **manifest["recompiled_objects"]}
    recipe["check_hashes"]({str(path): objects[str(path)] for path in ordered})
    recipe["check_hashes"](manifest["generated_or_external_inputs"])
    recipe["check_hashes"](manifest["additional_link_inputs"])
    hybrid = recipe["read_json"](recipe["HYBRID"] / "input-manifest.json")
    units = prepared["rebuild"]
    recipe["stage_compile_templates"](hybrid, units, ordered)
    for name in units:
        object_path, = (path for path in ordered if path.name == "rt_" + Path(name).stem + ".o")
        flags = hybrid["compile"][name]
        flags[flags.index("-o") + 1] = str(object_path)
    recipe["compile_units"].__globals__["OUT"] = output
    env = recipe["link_environment"](hybrid)
    commands, replacements = recipe["compile_units"](hybrid, units, output / "overlay.json", ordered, env, syntax)
    prepared["compiler"] = commands
    if syntax:
        recipe["write_json"](output / "source-check.json", prepared)
        return
    assert not (output / "ocarina.exe").exists()
    args = [arg for arg in manifest["link"] if arg not in ("-Wl,--trace", "-Wl,--no-insert-timestamp")]
    exe, link, _, rsp, additional = recipe["link_candidate"]({**manifest, "link": args}, ordered, replacements, env)
    assert additional == manifest["additional_link_inputs"]
    exe.rename(output / "ocarina.exe")
    archive = output / "probe-sources.zip"
    with ZipFile(archive, "w", compression=ZIP_DEFLATED, compresslevel=5) as bundle:
        for name in prepared["runtime_hashes"]:
            bundle.write(output / "inputs" / name, name)
        for path in (HERE / "prepare_probe.py", HERE / "probe.inc", source / "composition-manifest.json"):
            bundle.write(path, "probe/" + path.name)
    hash_file = recipe["file_hash"]
    prepared.update(sha256=hash_file(output / "ocarina.exe"), archive_sha256=hash_file(archive), link=link,
        link_response_sha256=hash_file(rsp), changed_objects={str(path): hash_file(path) for path in replacements.values()})
    recipe["write_json"](output / "verified-build.json", prepared)
    print(prepared["sha256"])


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path)
    parser.add_argument("sha256")
    parser.add_argument("--source", type=Path, default=HERE.parent / "source-projection-on-50ad-final")
    parser.add_argument("--tag", default="-final", choices=("", "-drawless", "-retired", "-final", "-native-readback"))
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--syntax", action="store_true")
    mode.add_argument("--link", action="store_true")
    args = parser.parse_args()
    parent = args.parent.resolve(strict=True)
    source = args.source.resolve(strict=True)
    output = HERE / ("inputs-" + args.sha256[:12] + args.tag)
    prepare(parent, args.sha256, source, output)
    if args.syntax or args.link:
        check_and_build(parent, source, output, args.syntax)
