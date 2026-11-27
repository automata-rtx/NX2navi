"""Reproduce WIP 17 and link the finite-origin shadow measurement."""

from concurrent.futures import ThreadPoolExecutor
import ctypes
import json
import os
from pathlib import Path
import re
import runpy
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
BASE = HERE.with_name("finite-handles")
HELPERS = runpy.run_path(str(BASE / "build_candidate.py"))
need, digest, pinned = (HELPERS[key] for key in ("need", "digest", "pinned"))
save_json, link = (HELPERS[key] for key in ("save_json", "link"))
PARENT = "74a2b4546d2b21c144068b445d91115b77f95788b8e3a04dc20eb6ec1ed3bcc0"
PINNED = {
    "build.json": "e80ace3b0bc49d67af58de567ce4bd5425b9b0dfb5072e15ee679f72a7ab8578",
    "objects/overlay.json": "5ff004d2efa06194b1690d3f411e83b11ef6b8f313c235ee98ec8778a637216f",
    "objects/link.rsp": "ff11c15b1f518aae07153642abdffbaf2c136f0e5aa790cef81791466f6a1f03",
    "objects/parent-objects.json": "e04c4ee3d914a4280235b83471bf35f24da21c6a463afad5c877ab5f4986357d",
}
EXPECTED_SOURCES = {
    "runtime/vk_exec_draw.c",
    "runtime/vk_finite_handle_shadow.inc",
    "runtime/vk_finite_handle_source.inc",
    "runtime/texture_table_draw.inc",
}
NEW_SOURCES = {"runtime/finite_shadow_scope.h"}


def parent_inputs():
    manifests = HELPERS["data_inputs"]()
    for name, expected in PINNED.items():
        pinned(BASE / name, expected)
    pinned(BASE / "ocarina-finite-handles.exe", PARENT)
    parent = json.loads((BASE / "build.json").read_bytes())
    need(parent["sha256"] == PARENT, "WIP 17 receipt differs from binary")

    paths = [Path(line.strip('"')) for line in (BASE / "objects/link.rsp").read_text().splitlines()]
    need(len(paths) == 738 and len(set(paths)) == 738, "Unexpected WIP 17 object response")
    hashes = json.loads((BASE / "objects/parent-objects.json").read_bytes())
    for name, expected in parent["objects"].items():
        hashes[str(BASE / "objects" / ("rt_" + Path(name).stem + ".o"))] = expected
    found = {str(path): hashes[str(path)] for path in paths}
    return manifests, parent, paths, found


def candidate_overlay(manifests, parent, original, destination):
    expected = dict(manifests["partial"]["effective_source_inputs"])
    expected["runtime/resource_core_registry.c"] = manifests["writer-growth"]["registry_source_new_sha256"]
    for lane in ("replay-suite", "texture-reuse", "address-index", "draw-reuse"):
        expected.update(manifests[lane]["sources"])
    expected.update(parent["sources"])

    overlay = json.loads((BASE / "objects/overlay.json").read_bytes())
    entries = {entry["name"]: entry for entry in overlay["roots"]}
    need(len(entries) == len(overlay["roots"]) == 512, "Unexpected WIP 17 overlay")
    for name, entry in entries.items():
        pinned(entry["external-contents"], expected[Path(name).relative_to(original).as_posix()])

    changes = {}
    for path in sorted((HERE / "source/runtime").iterdir()):
        relative = path.relative_to(HERE / "source").as_posix()
        virtual = (original / relative).as_posix()
        need((relative in EXPECTED_SOURCES and virtual in entries) or
             (relative in NEW_SOURCES and virtual not in entries), f"Unexpected WIP 18 source {relative}")
        after = digest(path)
        need(expected.get(relative) != after, f"Unchanged WIP 18 source {relative}")
        changes[relative] = after
        entries[virtual] = {"name": virtual, "type": "file", "external-contents": path.as_posix()}
    need(set(changes) == EXPECTED_SOURCES | NEW_SOURCES, "Incomplete WIP 18 source")
    overlay["roots"] = list(entries.values())
    save_json(destination / "overlay.json", overlay)
    return changes


def compile_objects(manifests, original, destination, env, changes):
    flags = manifests["partial"]["compile"] | manifests["flags"]["compile"]
    units = [Path(relative).name for relative in changes if relative.endswith(".c")]
    objects = {}
    found_dependencies = set()
    for unit in units:
        args = list(flags[unit])
        obj = destination / ("rt_" + Path(unit).stem + ".o")
        deps = obj.with_suffix(".d")
        args[-1] = str(original / "runtime" / unit)
        for flag, path in (("-o", obj), ("-MF", deps), ("-ivfsoverlay", destination / "overlay.json")):
            args[args.index(flag) + 1] = str(path)
        subprocess.run(args, env=env, check=True)
        text = deps.read_text().replace("\\ ", " ").replace("\\", "/")
        all_inputs = {*changes, "runtime/finite_handle_eval.h"}
        found_dependencies.update(relative for relative in all_inputs if (original / relative).as_posix() in text)
        objects[unit] = obj
    missing = {*changes, "runtime/finite_handle_eval.h"} - found_dependencies
    need(not missing, "Uncompiled WIP 18 source: " + ", ".join(sorted(missing)))
    return objects


def replace_objects(paths, objects):
    selected = list(paths)
    for obj in objects.values():
        (index,) = (i for i, old in enumerate(paths) if old.name == obj.name)
        selected[index] = obj
    return selected


def caller_gate(exe, objdump, env):
    pending = ["bind_resources"]
    visited = set()
    while pending:
        function = pending.pop()
        if function in visited:
            continue
        visited.add(function)
        output = subprocess.check_output([str(objdump), f"--disassemble={function}", str(exe)], env=env, text=True)
        calls = set(re.findall(r"\bcall\s+\w+\s+<([a-zA-Z_][a-zA-Z_0-9.]*)>", output))
        if "fh_evaluate" in calls:
            return
        pending.extend(sorted(name for name in calls if name.startswith("finite_shadow_") and name not in visited))
    raise RuntimeError("Draw binding does not reach the shadow evaluator")


def build():
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    manifests, parent, existing, hashes = parent_inputs()
    flags = manifests["flags"]
    clang = Path(flags["compile"]["vk_exec_draw.c"][0])
    original = Path(flags["compile"]["vk_exec_draw.c"][-1]).parents[1]
    destination = HERE / "objects"
    destination.mkdir(exist_ok=True)
    env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"],
           "TMP": str(destination), "TEMP": str(destination)}
    changes = candidate_overlay(manifests, parent, original, destination)
    runpy.run_path(str(HERE / "check_caller.py"))["check"]()

    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(lambda path: pinned(path, hashes[str(path)]), existing))
    with tempfile.TemporaryDirectory(prefix="parent-link-", dir=destination) as directory:
        control = Path(directory) / "finite-link-output.exe"
        link(flags["link"], env, BASE / "objects/link.rsp", control)
        pinned(control, PARENT)
    print("Verified byte-identical WIP 17 link from 738 inherited objects.", flush=True)

    compiled = compile_objects(manifests, original, destination, env, changes)
    paths = replace_objects(existing, compiled)
    response = destination / "link.rsp"
    response.write_text("\n".join(f'"{path.as_posix()}"' for path in paths) + "\n", encoding="utf-8")
    pending = destination / "origin-link-output.exe"
    link(flags["link"], env, response, pending)
    objdump = clang.with_name("objdump.exe")
    imports = HELPERS["imports"](pending, objdump, env)
    need(imports == parent["imports"], "Executable imports changed")
    symbols = HELPERS["symbols"](pending, clang.with_name("nm.exe"), env)
    HELPERS["verify_close_hook"](pending, objdump, env)
    caller_gate(pending, objdump, env)
    flag = parent["opt_in_flag"]
    need(flag.encode() + b"\0" in compiled["vk_exec_draw.c"].read_bytes(), "Shadow flag absent from the new caller")
    for name, expected in changes.items():
        pinned(HERE / "source" / name, expected)

    exe = HERE / "ocarina-finite-origin.exe"
    os.replace(pending, exe)
    target = HERE.parent / "2nx2navi" / exe.name
    with tempfile.TemporaryDirectory(prefix="stage-", dir=destination) as directory:
        staging = Path(directory) / exe.name
        os.link(exe, staging)
        os.replace(staging, target)
    need(os.path.samefile(exe, target), "Staged binary is not a hardlink")
    sha256 = digest(exe)
    pinned(target, sha256)
    receipt = dict(version=(HERE / "VERSION").read_text().strip(), parent=PARENT, sha256=sha256,
                   parent_link_reproduced=True, parent_objects_count=len(existing), unchanged_objects=len(existing)-len(compiled),
                   parent_pins=PINNED, overlay_sha256=digest(destination / "overlay.json"), response_sha256=digest(response),
                   sources=changes, units=list(compiled), objects={name: digest(obj) for name, obj in compiled.items()},
                   imports=imports, linked_symbols=symbols, linked_close_hook=True, linked_draw_caller=True,
                   source_draw_output_unchanged=True,
                   opt_in_flag=flag, staged_path=str(target), staged_hard_link=True, game_run=False)
    save_json(HERE / "build.json", receipt)
    print(receipt["version"], sha256, flush=True)


if __name__ == "__main__":
    build()
