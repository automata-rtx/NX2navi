"""Compose the save-free texture-table driver using only verified parent and staged source inputs."""

import argparse
from hashlib import sha256
import json
from pathlib import Path
import runpy
from zipfile import ZIP_DEFLATED, ZipFile

HERE = Path(__file__).resolve().parent
LEAF = HERE.parent
BUILD = LEAF.parent
RECIPE = runpy.run_path(str(BUILD / "resource-core-hybrid-12b/build_candidate.py"))


def one(source, anchor, insertion):
    if source.count(anchor) != 1:
        raise ValueError(f"Expected one native fixture anchor: {anchor[:100]}")
    return source.replace(anchor, insertion, 1)


def sampler_support():
    # Reuse the exact known Vulkan wait and public NVN command helpers. Caller-specific Stage 08 probes
    # and their observers stay out of the independently linked texture-table derivative.
    support = (BUILD / "resource-core-hybrid-08/focused-native/probe.inc").read_text()

    def section(start, end):
        return support[support.index(start):support.index(end)]

    return ("#include \"hdr_fullscreen_spv.h\"\n#include \"tex.h\"\n\n"
            "enum { FOCUSED_SAMPLER_CELL = 3 };\n" +
            section("void vk_exec_probe_shader(", "enum { SP_OVERFLOW_DRAWS") +
            section("static int sampler_pool_initialize(", "void focused_sampler_before_op(") +
            section("typedef struct {\n    cmd_t cmd;", "static int sampler_report_check("))


def stage(parent, out, syntax, lane):
    out.mkdir(parents=True, exist_ok=False)
    read = RECIPE["read_json"]
    check = RECIPE["check_hash"]
    proof = read(parent / "verified-build.json")
    check(parent / "ocarina.exe", proof["sha256"])
    check(parent / "input-manifest.json", proof["input_manifest_sha256"])
    check(parent / "source-overlay.zip", proof["archive_sha256"])
    manifest = read(parent / "input-manifest.json")
    check(parent / "link.rsp", manifest["link_response_sha256"])
    order = RECIPE["read_response"](parent / "link.rsp")
    all_objects = {**manifest["baseline_link_inputs"], **manifest["recompiled_objects"]}
    selected = {str(obj): all_objects[str(obj)] for obj in order}
    for pins in (selected, manifest["generated_or_external_inputs"], manifest["additional_link_inputs"]):
        RECIPE["check_hashes"](pins)

    virtual = RECIPE["SOURCE"]
    with ZipFile(parent / "source-overlay.zip") as sources:
        inputs = {name: sources.read(name) for name in manifest["source_overlay"]}
    for name, data in inputs.items():
        if sha256(data).hexdigest() != manifest["source_overlay"][name]:
            raise ValueError(f"Parent source does not match its manifest: {name}")
    production = dict(manifest["lane_inputs"])
    if lane is not None:
        if not syntax:
            raise ValueError("A provisional source-only lane cannot link a native candidate")
        candidates = read(lane / "composition-manifest.json")
        if candidates["parent_exe_sha256"] != proof["sha256"]:
            raise ValueError("Provisional source check must use the exact verified parent")
        production = {name: pin["sha256"] for name, pin in candidates["files"].items()}
        for name, digest in production.items():
            path = lane / name
            check(path, digest)
            inputs[name] = path.read_bytes()

    def original(name):
        path = f"runtime/{name}"
        if path in inputs:
            return inputs[path].decode("utf-8")
        check(virtual / path, manifest["effective_source_inputs"][path])
        return (virtual / path).read_text(encoding="utf-8")

    def source(name, code):
        inputs[f"runtime/{name}"] = code.encode("utf-8")

    glue = runpy.run_path(str(HERE / "prepare.py"))
    shader = glue["augment"](out, original, source, one, inputs, standalone=sampler_support())
    roots = []
    for name, data in sorted(inputs.items()):
        path = out / "inputs" / name
        RECIPE["materialize"](path, data)
        roots.append({"type": "file", "name": (virtual / name).as_posix(), "external-contents": path.as_posix()})
    overlay = out / "overlay.json"
    write = RECIPE["write_json"]
    write(overlay, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    hybrid = read(RECIPE["HYBRID"] / "input-manifest.json")
    units = ["nvn_api_cmd.c", "vk_exec.c", "vk_exec_draw.c", "vk_exec_probe.c", "vk_texture.c"]
    if lane is not None:
        units.append("vk_memory.c")
    RECIPE["stage_compile_templates"](hybrid, units, order)
    for name in units:
        template = hybrid["compile"][name]
        original_object, = [path for path in order if path.name == "rt_" + Path(name).stem + ".o"]
        template[template.index("-o") + 1] = str(original_object)
    env = RECIPE["link_environment"](hybrid)
    RECIPE["compile_units"].__globals__["OUT"] = out
    invocations, replacements = RECIPE["compile_units"](hybrid, units, overlay, order, env, syntax)
    receipt = {"parent_exe_sha256": proof["sha256"], "parent_archive_sha256": proof["archive_sha256"],
               "production_sources": production, "shader": shader, "units": units, "compile": invocations}
    if syntax:
        write(out / "source-check.json", receipt)
        print(f"Syntax verified against {proof['sha256'][:8]} with exact graphics, compute, overflow and replay hooks")
        return

    RECIPE["link_candidate"].__globals__["OUT"] = out
    flags = [argument for argument in manifest["link"] if argument not in ("-Wl,--trace", "-Wl,--no-insert-timestamp")]
    exe, command, _, _, libraries = RECIPE["link_candidate"]({**manifest, "link": flags}, order, replacements, env)
    if libraries != manifest["additional_link_inputs"]:
        raise ValueError("Driver introduced new linker inputs")
    final = out / "ocarina.exe"
    exe.replace(final)
    archive = out / "probe-sources.zip"
    with ZipFile(archive, "w", ZIP_DEFLATED, compresslevel=6) as bundle:
        for name, data in sorted(inputs.items()):
            bundle.writestr(name, data)
    receipt.update(sha256=RECIPE["file_hash"](final), source_archive_sha256=RECIPE["file_hash"](archive),
                   executable=str(final), link=command,
                   input_sha256={name: sha256(data).hexdigest() for name, data in inputs.items()})
    write(out / "verified-build.json", receipt)
    RECIPE["check_hashes"](selected)
    print(f"Verified save-free texture driver {receipt['sha256'][:8]}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--parent", type=Path, default=LEAF)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--syntax", action="store_true")
    parser.add_argument("--lane", type=Path)
    args = parser.parse_args()
    stage(args.parent.resolve(strict=True), args.out.resolve(), args.syntax, args.lane)
