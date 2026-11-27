"""Compose or build a private derivative of the archived native image witness."""

import argparse
import ast
from concurrent.futures import ThreadPoolExecutor
import importlib.util
import os
from pathlib import Path
import runpy
import subprocess


FOCUS = Path(__file__).resolve().parent
BUILD = FOCUS.parents[1]
OUT = FOCUS / os.environ.get('NX2NAVI_HELD_FIXTURE_BUILD', 'independent')
REPO = BUILD.parent
PROJECT = REPO.parents[1]
CHECKPOINT = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-original-indirect-image-continuation")
FROZEN = CHECKPOINT / "worktree-frozen"
WITNESS = Path("D:/NX2NaviPrivateDiagnostics/resource-path-canonical/indirect-rmw-image-producer-v1")
PARENT = WITNESS / "fixture/compiled-cancel-witness"
PARENT_MANIFEST = "c87b397c978497946cfbb5130b95dce235a82be95d19db4893f5bc9c121785ec"
PARENT_EXE = "5e1e91fd932c3a97337041bfeee09d98082fc445dd3514e0bc16146d27a8592d"
WRITER_FINAL = "1356066c0138e06f94c38520398c4a442f9adb4e24dbedd5f09018d190f52947"
READER_FINAL = "6128e8a21f988ecdf43c5e52af6d89b350991b7c5b807b43298dfdbbd8d1172d"


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    result = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(result)
    return result


build = module("build_candidate", BUILD / "resource-core-hybrid-03/build_candidate.py")
shader = module("make_compute_reader", FOCUS / "make_compute_reader.py")


def replace_once(text, earlier, later):
    build.require(text.count(earlier) == 1, f"Archived fixture anchor changed: {earlier[:100]}")
    return text.replace(earlier, later, 1)


def source_overlay(parent):
    build.check_hash(PARENT / "overlay.json", parent["vfs_sha"])
    manifest = build.read_json(PARENT / "overlay.json")
    sources = {Path(item["name"]).relative_to(FROZEN).as_posix(): Path(item["external-contents"])
               for item in manifest["roots"]}
    build.require(set(sources) == parent["source_input_sha"].keys(), "Historical test source inventory changed")
    for name, path in sources.items():
        build.check_hash(path, parent["source_input_sha"][name])
    build.check_hash(WITNESS / "spirv/p99-final.spv", WRITER_FINAL)
    build.check_hash(WITNESS / "spirv/p102-final.spv", READER_FINAL)

    assembler = REPO / "tools/make_dlaa_mask.py"
    marker = runpy.run_path(str(REPO / "tools/check_content.py"))["GENERATED_MARKER"]
    spv = OUT / "generated/focused_compute_reader_spv.h"
    spv.parent.mkdir(exist_ok=True)
    shader.generate(spv, assembler, sources["runtime/indirect_image_probe_spv.h"], marker)

    probe = sources["runtime/vk_exec_probe.c"].read_text(encoding="utf-8")
    probe = replace_once(probe, '#include "vk_exec_indirect_image_rmw_probe.inc"',
                         '#include "vk_exec_indirect_image_rmw_probe.inc"\n#include "focused_compute_probe.inc"')
    probe = replace_once(probe,
        '    } else if (indirect_image_case >= 1 && indirect_image_case <= 3) {\n'
        '        bad = test_indirect_image_rmw(b, guest, indirect_image_case == 2, indirect_image_case == 3);',
        '    } else if (indirect_image_case == 1 || indirect_image_case == 3) {\n'
        '        bad = focused_compute_test(b, guest, indirect_image_case == 3);\n'
        '    } else if (indirect_image_case == 2) {\n'
        '        bad = test_indirect_image_rmw(b, guest, 1, 0);')
    draw = sources["runtime/vk_exec_draw.c"].read_text(encoding="utf-8")
    draw = replace_once(draw, "static void dispatch_direct_emit(VkExec *ex,", '#include "focused_compute_issue.inc"\n\n'
                        'static void dispatch_direct_emit(VkExec *ex,')
    for call, opcode in (("vkCmdDispatch(ex->cb, (uint32_t)d->x, (uint32_t)d->y, (uint32_t)d->z);", "OP_DISPATCH"),
                         ("vkCmdDispatchIndirect(ex->cb, ip.buffer, ip.offset);", "OP_DISPATCH_IND")):
        draw = replace_once(draw, f"    {call}", f"    focused_compute_issue_record(ex, info, {opcode}, retained_storage);\n    {call}")

    overlay = {**sources, "runtime/focused_compute_reader_spv.h": spv,
               "runtime/focused_compute_probe.inc": FOCUS / "compute_probe.inc",
               "runtime/focused_compute_reader.inc": FOCUS / "compute_reader.inc",
               "runtime/focused_compute_issue.inc": FOCUS / "issue.inc", "runtime/focused_compute_issue.h": FOCUS / "issue.h"}
    for name, text in (("runtime/vk_exec_probe.c", probe), ("runtime/vk_exec_draw.c", draw)):
        target = OUT / "inputs" / name
        build.materialize(target, text.encode())
        overlay[name] = target
    build.write_json(OUT / "overlay.json", {"version": 0, "case-sensitive": False, "use-external-names": False,
        "roots": [{"type": "file", "name": (FROZEN / name).as_posix(), "external-contents": path.as_posix()}
                  for name, path in sorted(overlay.items())]})
    return {str(path): build.file_hash(path) for path in [*overlay.values(), assembler]}


def link(parent, inputs, syntax_only):
    build.check_hash(PARENT / "link.rsp", parent["response_sha"])
    ordered = build.read_response(PARENT / "link.rsp")
    pinned = {Path(name): digest for name, digest in parent["original_objects"].items()}
    for name, entry in parent["staged_objects"].items():
        pinned[PARENT / f"rt_{Path(name).stem}.o"] = entry["replacement_sha"]
    selected = {str(path): pinned[path] for path in ordered}
    build.check_hashes(selected)
    baseline = build.read_json(CHECKPOINT / "verified-build.json")
    compiler = Path(baseline["compiler"])
    reference = build.read_json(BUILD / "resource-core-hybrid-03/input-manifest.json")
    build.check_hash(compiler, reference["toolchain"][str(compiler)])
    tooling = build.read_json(build.HYBRID / "input-manifest.json")
    env = build.link_environment(tooling)
    generated = PROJECT / "build/save-thumbnail-test"
    game = Path("F:/Games/2X2Navi/build-cache")
    includes = [FROZEN / "runtime", generated, generated / "ui", FROZEN / "runtime/third_party/imgui", game / "lift",
                game / "gen", compiler.parent.parent / "include/vma"]
    command = [str(compiler), "-std=gnu11", "-O2", "-fno-strict-aliasing", "-w", "-ivfsoverlay", str(OUT / "overlay.json"),
               *[f"-I{path}" for path in includes]]
    objects = OUT / "objects"
    objects.mkdir(exist_ok=True)
    replacements = {PARENT / f"rt_{unit}.o": objects / f"rt_{unit}.o" for unit in ("vk_exec_draw", "vk_exec_probe")}
    commands = []
    for original, target in replacements.items():
        build.require(original in ordered, f"Pinned witness lacks the expected probe object: {original}")
        unit = FROZEN / "runtime" / f"{original.stem.removeprefix('rt_')}.c"
        options = ["-fsyntax-only"] if syntax_only else ["-c", "-o", str(target)]
        commands.append([*command, *options, str(unit)])
    with ThreadPoolExecutor(max_workers=2) as pool:
        list(pool.map(lambda args: subprocess.run(args, cwd=OUT, env=env, check=True), commands))
    build.check_hashes(inputs)
    if syntax_only:
        print("Both private Vulkan fixture translation units passed syntax checks", flush=True)
        return

    kit = ast.parse((FROZEN / "tools/make_game.py").read_text(encoding="utf-8"))
    libraries, = [ast.literal_eval(node.value) for node in ast.walk(kit) if isinstance(node, ast.Assign) and
                  any(isinstance(var, ast.Name) and var.id == "LINK_LIBS" for var in node.targets) and
                  "-lvulkan-1" in ast.literal_eval(node.value)]
    build.OUT = OUT
    recipe = {"link": [str(compiler.with_name("clang++.exe")), "-Wl,--stack,16777216", "-Wl,-Map,fixture.map",
                       "-o", "fixture.exe", "@fixture.rsp", "-L", str(compiler.parent.parent / "lib"), *libraries]}
    if compiler.with_name("ld.lld.exe").is_file():
        recipe["link"].insert(1, "-fuse-ld=lld")
    binary, args, link_map, response, external = build.link_candidate(recipe, ordered, replacements, env)
    final = OUT / "ocarina.exe"
    binary.replace(final)
    build.check_hashes(selected)
    build.check_hashes(inputs)
    build.check_hash(PARENT / "ocarina.exe", PARENT_EXE)
    manifest = {"exe_sha256": build.file_hash(final), "parent_exe_sha256": PARENT_EXE,
                "parent_input_manifest_sha256": PARENT_MANIFEST, "archived_writer_spirv_sha256": WRITER_FINAL,
                "archived_reader_spirv_sha256": READER_FINAL, "fixture_inputs": inputs, "compile": commands, "link": args,
                "linked_objects": selected, "recompiled_objects": {str(path): build.file_hash(path) for path in replacements.values()},
                "link_map_sha256": build.file_hash(link_map), "response_sha256": build.file_hash(response),
                "toolchain_link_inputs": external, "gpu_launched": False}
    build.write_json(OUT / "verified-probe.json", manifest)
    print(f"Built held-image native fixture {manifest['exe_sha256']}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    options = parser.add_mutually_exclusive_group()
    options.add_argument("--syntax", action="store_true")
    options.add_argument("--build", action="store_true")
    args = parser.parse_args()
    OUT.mkdir(exist_ok=True)
    build.check_hash(PARENT / "verified-build.json", PARENT_MANIFEST)
    build.check_hash(PARENT / "ocarina.exe", PARENT_EXE)
    parent = build.read_json(PARENT / "verified-build.json")
    build.check_hash(CHECKPOINT / "source-checkpoint.zip", parent["base_archive_sha"])
    inputs = source_overlay(parent)
    build.write_json(OUT / "source-receipt.json", {"fixture_inputs": inputs, "parent_exe_sha256": PARENT_EXE,
                                                 "parent_input_manifest_sha256": PARENT_MANIFEST})
    print("Staged exact parent witness and private compute fixture inputs", flush=True)
    if args.syntax or args.build:
        link(parent, inputs, args.syntax)


if __name__ == "__main__":
    main()
