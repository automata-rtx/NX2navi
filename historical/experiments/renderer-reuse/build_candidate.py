"""Link frozen renderer reuse changes against the exact WIP 23 executable."""

import argparse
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
MATCH = HERE.parent
BASE = MATCH / "replay-streamline"
PREVIOUS = runpy.run_path(str(BASE / "build_candidate.py"))
PLAYER = PREVIOUS["PLAYER"]
TOOLS = PREVIOUS["TOOLS"]
need, digest, pinned, save_json, link, imports = (
    TOOLS[name] for name in ("need", "digest", "pinned", "save_json", "link", "imports")
)
PARENT = "3db6cc633daea5ddede42c63a55acb75eb2bcf34af7e5119c28259e4631f36f4"
RECEIPT = "cb7570efbae79ec9ca4e731c86e5eb069592dd086ce43a8472f1ed55c902706c"
STEM = "ocarina-renderer-reuse"
UNITS = ("fresh_deps.c", "memory.c", "vk_exec_draw.c", "vk_memory.c", "vk_texture.c", "vk_usnap.c")
LANES = {
    "attachment-span": (
        {"vk_memory.c", "vk_native_custody_memory.inc", "vk_native_image_plane_memory.inc"}, set()),
    "root-reuse": (
        {"fresh_deps.c", "fresh_deps.h", "texture_table_draw.inc", "texture_table_watch.h",
         "texture_table_sample.inc", "vk_texture_table.h", "texture_table_groups.inc"}, set()),
    "ubo-reuse": ({"ubo_capture_shadow.inc", "vk_regular_buffer_draw.inc"}, set()),
    "mixed-live": ({"vk_exec_draw.c", "vk_regular_buffer_draw.inc", "vk_usnap.c", "vk_mixed_uniform_snapshot.h"}, set()),
    "cpu-result": ({"memory.c"}, set()),
}


def inputs():
    parent22, manifests, original, expected, _, _, _, _ = PREVIOUS["inputs"]()
    _, object_hashes = PLAYER["verify_parent"]("native-choice-refresh", {})
    receipt = BASE / "build.json"
    pinned(receipt, RECEIPT)
    parent = json.loads(receipt.read_bytes())
    need(parent["sha256"] == PARENT and parent["parent"] == parent22["sha256"], "Unexpected parent")
    pinned(BASE / "ocarina-replay-streamline.exe", PARENT)
    response = BASE / "objects/link.rsp"
    vfs = BASE / "objects/overlay.json"
    pinned(response, parent["response_sha256"])
    pinned(vfs, parent["overlay_sha256"])
    expected.update(parent["sources"])
    overlay = json.loads(vfs.read_bytes())
    roots = {entry["name"]: entry for entry in overlay["roots"]}
    need(len(roots) == len(overlay["roots"]) == 508, "Unexpected parent overlay")
    for virtual, entry in roots.items():
        relative = Path(virtual).relative_to(original).as_posix()
        pinned(Path(entry["external-contents"]), expected[relative])
    for lane, data in ((MATCH / "player-cadence", parent22), (BASE, parent)):
        for name, hash_ in data["objects"].items():
            object_hashes[str(lane / "objects" / ("rt_" + Path(name).stem + ".o"))] = hash_
    objects = [Path(line.strip('"')) for line in response.read_text().splitlines()]
    need(len(objects) == len(set(objects)) == 736, "Unexpected parent objects")
    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(lambda path: pinned(path, object_hashes[str(path)]), objects))
    return parent, manifests, original, expected, roots, overlay, response, objects


def freeze_sources():
    overrides = {}
    pins = {}
    for lane, (required, allowed) in LANES.items():
        source = MATCH / lane / "source/runtime"
        need(source.is_dir(), f"Missing source lane: {lane}")
        files = {path.name for path in source.iterdir() if path.is_file()}
        need(required <= files <= required | allowed,
             f"Unexpected {lane} inventory, missing {sorted(required - files)}, extra {sorted(files - required - allowed)}")
        for name in sorted(files):
            path = source / name
            relative = "runtime/" + name
            # Mixed live bindings are based on the already tested UBO observation variant.
            if relative in overrides:
                need(name == "vk_regular_buffer_draw.inc" and lane == "mixed-live",
                     f"Unresolved source collision: {relative}")
                need(b'#include "ubo_capture_shadow.inc"' in path.read_bytes(), "Mixed bindings lost the UBO observation")
            overrides[relative] = path
            pins[path.relative_to(MATCH).as_posix()] = digest(path)
    return overrides, pins


def build(verify_only):
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    parent, manifests, original, expected, roots, overlay, response, objects = inputs()
    flags = manifests["flags"]
    commands = manifests["partial"]["compile"] | flags["compile"]
    clang = Path(commands["vk_exec_draw.c"][0])
    out = HERE / "objects"
    out.mkdir(exist_ok=True)
    env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"],
           "TEMP": str(out), "TMP": str(out)}
    with tempfile.TemporaryDirectory(prefix="parent-control-", dir=out) as folder:
        check = Path(folder) / "ocarina-replay-streamline-link-output.exe"
        link(flags["link"], env, response, check)
        pinned(check, PARENT)
    print("Verified byte-identical WIP 23 from 736 pinned objects.", flush=True)
    if verify_only:
        return

    overrides, lane_pins = freeze_sources()
    changes = {}
    for relative, path in overrides.items():
        hash_ = lane_pins[path.relative_to(MATCH).as_posix()]
        need(hash_ != expected.get(relative), f"Unchanged replacement: {relative}")
        virtual = (original / relative).as_posix()
        roots[virtual] = {"type": "file", "name": virtual, "external-contents": path.as_posix()}
        changes[relative] = hash_
    overlay["roots"] = list(roots.values())
    vfs = out / "overlay.json"
    save_json(vfs, overlay)

    def compile_unit(unit):
        args = list(commands.get(unit, commands["vk_exec.c"]))
        args[-1] = str(original / "runtime" / unit)
        obj = out / ("rt_" + Path(unit).stem + ".o")
        dep = obj.with_suffix(".d")
        for flag, path in (("-o", obj), ("-MF", dep), ("-ivfsoverlay", vfs)):
            args[args.index(flag) + 1] = str(path)
        subprocess.run(args, env=env, check=True)
        found = dep.read_text().replace("\\ ", " ").replace("\\", "/")
        need((original / "runtime" / unit).as_posix() in found, f"Missing compiled source: {unit}")
        return obj, {relative for relative in changes if (original / relative).as_posix() in found}

    compiled, seen = {}, set()
    with ThreadPoolExecutor(max_workers=2) as pool:
        for unit, (obj, dependencies) in zip(UNITS, pool.map(compile_unit, UNITS), strict=True):
            (index,) = (i for i, path in enumerate(objects) if path.name == obj.name)
            objects[index] = obj
            compiled[unit] = obj
            seen.update(dependencies)
    need(seen == set(changes), "Sources missing from compiled dependencies: " + ", ".join(set(changes) - seen))

    objdump = clang.with_name("objdump.exe")
    calls = {
        "vk_exec_draw.c": ("vk_texture_table_selection_unchanged_locked", "rc_registry_journal_window_begin",
                           "rc_registry_journal_window_finish", "vk_usnap_find_lease", "vk_usnap_find_lease_hinted",
                           "fresh_deps_exclude_start", "fresh_deps_mark_start_node_if",
                           "vk_texture_table_native_group_prove_locked"),
        "vk_texture.c": ("vk_native_placed_attachment_issued", "vk_mem_reuse_clean_texture_snapshot",
                         "vk_native_image_retirement_serial"),
        "vk_exec_xfer.c": ("mem_cpu_result_write_hold",),
    }
    for unit, names in calls.items():
        if unit in compiled:
            obj = compiled[unit]
        else:
            obj, = (path for path in objects if path.name == "rt_" + Path(unit).stem + ".o")
        output = subprocess.check_output([str(objdump), "-r", str(obj)], env=env, text=True)
        for name in names:
            need(re.search(rf"\bIMAGE_REL_AMD64_REL32\s+{name}\s*$", output, re.M), f"Missing caller: {unit} to {name}")

    markers = {
        "vk_memory.c": (b"resource-core placed peers frame=", b"self_checks="),
        "vk_exec_draw.c": (b"resource-core UBO capture shadow frame=",),
        "vk_usnap.c": (b"mixed uniform search: sampled ",),
        "memory.c": (b"CPU result pages frame=",),
    }
    for unit, names in markers.items():
        data = compiled[unit].read_bytes()
        for name in names:
            need(name in data, f"Missing compiled marker: {unit} {name!r}")

    response = out / "link.rsp"
    response.write_text("\n".join(f'"{path.as_posix()}"' for path in objects) + "\n", encoding="utf-8")
    pending = out / (STEM + "-link-output.exe")
    link(flags["link"], env, response, pending)
    dependencies = imports(pending, objdump, env)
    need(dependencies == parent["imports"], "Executable imports changed")
    for relative, hash_ in lane_pins.items():
        pinned(MATCH / relative, hash_)
    exe = HERE / (STEM + ".exe")
    os.replace(pending, exe)
    staged = MATCH / "2nx2navi" / exe.name
    with tempfile.TemporaryDirectory(prefix="stage-", dir=out) as folder:
        hardlink = Path(folder) / exe.name
        os.link(exe, hardlink)
        os.replace(hardlink, staged)
    need(os.path.samefile(exe, staged), "Staged executable is not a hard link")
    sha256 = digest(exe)
    pinned(staged, sha256)
    version = (HERE / "VERSION").read_text().strip()
    save_json(HERE / "build.json", dict(
        version=version, sha256=sha256, parent=PARENT, parent_receipt_sha256=RECEIPT, parent_link_reproduced=True,
        parent_objects_count=len(objects), unchanged_objects=len(objects)-len(compiled), lane_pins=lane_pins,
        sources=changes, overlay_sources={relative: path.relative_to(MATCH).as_posix() for relative, path in overrides.items()},
        units=list(compiled), objects={unit: digest(obj) for unit, obj in compiled.items()}, imports=dependencies,
        linked_calls=calls, overlay_sha256=digest(vfs), response_sha256=digest(response),
        staged_path=str(staged), staged_hard_link=True, game_run=False))
    print(version, sha256, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verify-parent", action="store_true")
    build(parser.parse_args().verify_parent)
