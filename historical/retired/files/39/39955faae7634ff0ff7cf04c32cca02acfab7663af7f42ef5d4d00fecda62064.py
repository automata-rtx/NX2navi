"""Build only the save-free sampler derivative from the exact pinned stage or control."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import importlib.util
from pathlib import Path
import re
import subprocess
from zipfile import ZipFile


FOCUS = Path(__file__).resolve().parent
STAGE = FOCUS.parent
REPO = STAGE.parents[1]
PROJECT = REPO.parents[1]


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    result = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(result)
    return result


build = module("sampler_build", STAGE / "build_candidate.py")
shader = module("sampler_shader", FOCUS / "make_sampler_probe.py")


def replace(source, old, new):
    build.require(source.count(old) == 1, f"Sampler probe source seam changed: {old[:80]}")
    return source.replace(old, new, 1)


def stage(parent, out, syntax):
    out.mkdir(exist_ok=True)
    proof = build.read_json(parent / "verified-build.json")
    build.check_hash(parent / "ocarina.exe", proof["sha256"])
    build.check_hash(parent / "input-manifest.json", proof["input_manifest_sha256"])
    build.check_hash(parent / "source-overlay.zip", proof["archive_sha256"])
    manifest = build.read_json(parent / "input-manifest.json")
    build.check_hash(parent / "link.rsp", manifest["link_response_sha256"])
    inherited = {**manifest["baseline_link_inputs"], **manifest["recompiled_objects"]}
    ordered = build.read_response(parent / "link.rsp")
    selected = {str(path): inherited[str(path)] for path in ordered}
    build.check_hashes(selected)
    build.check_hashes(manifest["generated_or_external_inputs"])
    build.check_hashes(manifest["additional_link_inputs"])

    source = build.SOURCE
    with ZipFile(parent / "source-overlay.zip") as bundle:
        overrides = {name: bundle.read(name) for name in manifest["source_overlay"]}
    for name, raw in overrides.items():
        build.require(sha256(raw).hexdigest() == manifest["effective_source_inputs"][name], name)

    def original(unit):
        name = "runtime/" + unit
        if name in overrides:
            return overrides[name].decode("utf-8")
        path = source / name
        build.check_hash(path, manifest["effective_source_inputs"][name])
        return path.read_text(encoding="utf-8")

    original_probe = original("vk_exec_probe.c")
    original_probe = replace(original_probe, "int probe_vkexec(void) {",
                             '#include "focused_sampler_probe.inc"\n\nint probe_vkexec(void) {')
    probe = replace(original_probe, "    uint64_t first = 0, last = 0;", """    if (getenv("NX2NAVI_PROBE_SAMPLER_PUBLICATION")) {
        const int bad = focused_sampler_test(b, guest);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
    uint64_t first = 0, last = 0;""")
    overrides["runtime/vk_exec_probe.c"] = probe.encode()

    execute = replace(original("vk_exec.c"), "    return ex->recorded - part_start;   // what the last part holds",
        "    extern int focused_sampler_finish_recording(int, uint64_t);\n"
        "    return focused_sampler_finish_recording(ex->recorded - part_start, ex->fence);")
    overrides["runtime/vk_exec.c"] = execute.encode()

    draw = replace(original("vk_exec_draw.c"), '#include "vk_sampler_pool_observer_draw.inc"',
        '#include "focused_sampler_issue.inc"\n#include "vk_sampler_pool_observer_draw.inc"')
    has_core = "runtime/vk_sampler_publication.h" in overrides
    if has_core:
        anchor = "    SamplerSelection wanted = sampler_publication_capture(ex, info);"
        draw = replace(draw, anchor, "    extern void focused_sampler_before_op(unsigned);\n"
                       "    focused_sampler_before_op(OP_DRAW);\n" + anchor)
        name = "runtime/vk_sampler_publication_draw.inc"
        descriptor = "        vkUpdateDescriptorSets(vk_ctx()->device, 1, &write, 0, NULL);"
        observed = "\n        focused_sampler_descriptor_written(index, descriptors[FOCUSED_SAMPLER_CELL].sampler);"
        overrides[name] = replace(original("vk_sampler_publication_draw.inc"), descriptor, descriptor + observed).encode()
    overrides["runtime/vk_exec_draw.c"] = draw.encode()
    observer = original("vk_sampler_pool_observer_draw.inc")
    for tail, action in (("rotate(int index)", "focused_sampler_set_rotate(index)"),
                         ("bind(const VkExec *ex, int index, VkDescriptorSet set)", "focused_sampler_set_bind(ex, index, set)"),
                         ("issued(const VkExec *ex)", "focused_sampler_set_issued(ex)")):
        anchor = "static void sampler_pool_observer_" + tail + " {"
        observer = replace(observer, anchor, f"{anchor}\n    {action};")
    overrides["runtime/vk_sampler_pool_observer_draw.inc"] = observer.encode()

    generated = out / "focused_sampler_fraction_spv.h"
    shader_proof = shader.generate(generated, REPO)
    overrides["runtime/focused_sampler_fraction_spv.h"] = generated.read_bytes()
    for name, file in (("focused_sampler_probe.inc", "probe.inc"), ("focused_sampler_issue.inc", "issue.inc"),
                       ("focused_sampler_issue.h", "issue.h")):
        overrides["runtime/" + name] = (FOCUS / file).read_bytes()

    roots = []
    for name, data in sorted(overrides.items()):
        target = out / "inputs" / name
        build.materialize(target, data)
        roots.append({"type": "file", "name": (source / name).as_posix(), "external-contents": target.as_posix()})
    overlay = out / "overlay.json"
    build.write_json(overlay, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    objects = out / "objects"
    if not syntax:
        objects.mkdir(exist_ok=True)
    commands, replacements = {}, {}
    template = build.read_json(build.HYBRID / "input-manifest.json")["compile"]["vk_texture.c"]
    env = build.link_environment(manifest)
    for unit in ("vk_exec_probe", "vk_exec", "vk_exec_draw"):
        original_object, = [path for path in ordered if path.name == ("rt_" + unit + ".o")]
        command = template.copy()
        command[1:1] = [f"-DFOCUSED_SAMPLER_CORE={int(has_core)}"]
        command[command.index("-ivfsoverlay") + 1] = str(overlay)
        command[command.index("-o") + 1] = str(objects / original_object.name)
        command[-1] = str(source / "runtime" / (unit + ".c"))
        if syntax:
            at = command.index("-o")
            command[at:at + 2] = ["-fsyntax-only"]
            command.remove("-c")
        commands[unit] = command
        replacements[original_object] = objects / original_object.name
    with ThreadPoolExecutor(max_workers=2) as workers:
        list(workers.map(lambda command: subprocess.run(command, cwd=out, env=env, check=True), commands.values()))
    if syntax:
        print(f"Sampler probe source verified against {proof['sha256'][:8]}", flush=True)
        return

    build.OUT = out
    link_flags = [arg for arg in manifest["link"] if arg not in ("-Wl,--trace", "-Wl,--no-insert-timestamp")]
    exe, link, map_file, rsp, libs = build.link_candidate({**manifest, "link": link_flags}, ordered, replacements, env)
    build.require(libs == manifest["additional_link_inputs"], "Sampler fixture added linker dependencies")
    final = out / "ocarina.exe"
    exe.replace(final)
    build.check_hashes(selected)
    build.check_hash(parent / "ocarina.exe", proof["sha256"])
    result = {"exe_sha256": build.file_hash(final), "parent_exe_sha256": proof["sha256"],
              "parent_archive_sha256": proof["archive_sha256"], "compile": commands, "link": link,
              "source_overlay": {name: sha256(raw).hexdigest() for name, raw in overrides.items()},
              "shader": shader_proof, "reused_objects": selected,
              "rebuilt_objects": {str(path): build.file_hash(path) for path in replacements.values()},
              "response_sha256": build.file_hash(rsp), "link_map_sha256": build.file_hash(map_file)}
    build.write_json(out / "verified-probe.json", result)
    print(f"Built sampler fixture {result['exe_sha256']} from {proof['sha256']}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--parent-control", action="store_true")
    parser.add_argument("--syntax", action="store_true")
    parser.add_argument("--label", default="candidate")
    args = parser.parse_args()
    build.require(re.fullmatch(r"[a-z0-9][a-z0-9-]*", args.label), "Invalid private sampler label")
    stage(build.PREVIOUS if args.parent_control else STAGE, FOCUS / args.label, args.syntax)
