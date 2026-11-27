"""Build the player cadence recorder on a pinned renderer candidate."""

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
TOOLS = runpy.run_path(str(MATCH / "native-choice-refresh/build_candidate.py"))
need, digest, pinned, save_json, link, imports = (
    TOOLS[name] for name in ("need", "digest", "pinned", "save_json", "link", "imports")
)
PARENTS = {
    "native-choice-refresh": "76e1eb16ec1b2ed92c50448710de4e1f96c53445c5edf27e7bf494718bffe6b0",
    "authority-watch": "a302cee1e3fb39cb07369a91e40c5c5f9f25482af1c0811022c300498ba65028",
}
UNITS = {
    "perf.c": ("route_cadence.h", "route_cadence.inc"),
    "vk_backend.c": ("route_cadence.h",),
    "vk_dlaa.c": ("route_cadence.h",),
}
STEM = "ocarina-player-cadence"


def verify_parent(name, expected_sources):
    object_hashes = json.loads(TOOLS["PARENT_OBJECTS"].read_bytes())
    for lane, hash_ in PARENTS.items():
        directory = MATCH / lane
        receipt = directory / "build.json"
        pinned(receipt, hash_)
        parent = json.loads(receipt.read_bytes())
        expected_sources.update(parent["sources"])
        for unit, hash_ in parent["objects"].items():
            object_hashes[str(directory / "objects" / ("rt_" + Path(unit).stem + ".o"))] = hash_
        if lane == name:
            return parent, object_hashes
    raise ValueError(f"Unknown parent {name}")


def build(parent_name):
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    manifests, original, _, expected_sources, _ = TOOLS["validate_inputs"]()
    parent, object_hashes = verify_parent(parent_name, expected_sources)
    base = MATCH / parent_name
    parent_stem = "ocarina-" + parent_name
    parent_exe = base / (parent_stem + ".exe")
    pinned(parent_exe, parent["sha256"])
    response = base / "objects/link.rsp"
    vfs = base / "objects/overlay.json"
    pinned(response, parent["response_sha256"])
    pinned(vfs, parent["overlay_sha256"])
    overlay = json.loads(vfs.read_bytes())
    roots = {entry["name"]: entry for entry in overlay["roots"]}
    need(len(roots) == len(overlay["roots"]) == 507, "Unexpected parent overlay")
    for virtual, entry in roots.items():
        relative = Path(virtual).relative_to(original).as_posix()
        pinned(Path(entry["external-contents"]), expected_sources[relative])
    objects = [Path(line.strip('"')) for line in response.read_text().splitlines()]
    need(len(objects) == len(set(objects)) == 736, "Unexpected parent object count")
    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(lambda path: pinned(path, object_hashes[str(path)]), objects))

    flags = manifests["flags"]
    commands = manifests["partial"]["compile"] | flags["compile"]
    clang = Path(commands["vk_exec_draw.c"][0])
    out = HERE / "objects"
    out.mkdir(exist_ok=True)
    env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"],
           "TEMP": str(out), "TMP": str(out)}
    with tempfile.TemporaryDirectory(prefix="parent-control-", dir=out) as folder:
        check = Path(folder) / (parent_stem + "-link-output.exe")
        link(flags["link"], env, response, check)
        pinned(check, parent["sha256"])
    print(f"Verified byte-identical {parent['version']} from 736 pinned objects.", flush=True)

    changes = {}
    source = HERE / "source/runtime"
    files = set(UNITS) | {name for dependencies in UNITS.values() for name in dependencies}
    need({path.name for path in source.iterdir()} == files, "Unexpected WIP 22 source inventory")
    for name in sorted(files):
        relative = "runtime/" + name
        path = source / name
        hash_ = digest(path)
        need(hash_ != expected_sources[relative], f"Unchanged replacement: {relative}")
        virtual = (original / relative).as_posix()
        roots[virtual] = {"type": "file", "name": virtual, "external-contents": path.as_posix()}
        changes[relative] = hash_
    overlay["roots"] = list(roots.values())
    vfs = out / "overlay.json"
    save_json(vfs, overlay)
    compiled = {}
    for unit, includes in UNITS.items():
        # The pinned overlay builder used the common renderer flags for units without an individual command.
        args = list(commands.get(unit, commands["vk_exec.c"]))
        args[-1] = str(original / "runtime" / unit)
        obj = out / ("rt_" + Path(unit).stem + ".o")
        dep = obj.with_suffix(".d")
        for flag, path in (("-o", obj), ("-MF", dep), ("-ivfsoverlay", vfs)):
            args[args.index(flag) + 1] = str(path)
        subprocess.run(args, env=env, check=True)
        found = dep.read_text().replace("\\ ", " ").replace("\\", "/")
        for name in (unit, *includes):
            need((original / "runtime" / name).as_posix() in found, f"Missing dependency: {unit}: {name}")
        (index,) = (i for i, path in enumerate(objects) if path.name == obj.name)
        objects[index] = obj
        compiled[unit] = obj

    objdump = clang.with_name("objdump.exe")
    gate = "route_player_cadence_on"
    for unit in ("vk_backend.c", "vk_dlaa.c"):
        relocation = subprocess.check_output([str(objdump), "-r", str(compiled[unit])], env=env, text=True)
        need(re.search(rf"\bIMAGE_REL_AMD64_REL32\s+(?:\.refptr\.)?{gate}\s*$", relocation, re.M),
             f"Missing player cadence gate in {unit}")
    response = out / "link.rsp"
    response.write_text("\n".join(f'"{path.as_posix()}"' for path in objects) + "\n", encoding="utf-8")
    pending = out / (STEM + "-link-output.exe")
    link(flags["link"], env, response, pending)
    dependencies = imports(pending, objdump, env)
    need(dependencies == parent["imports"], "Executable imports changed")
    flag = b"NX2NAVI_PLAYER_CADENCE\0"
    perf = compiled["perf.c"].read_bytes()
    need(flag in perf and b"NX2NAVI_ROUTE_CADENCE\0" in perf, "Both cadence settings must remain available")
    for relative, hash_ in changes.items():
        pinned(HERE / "source" / relative, hash_)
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
    save_json(HERE / "build.json", dict(version=version, parent=parent["sha256"], parent_lane=parent_name, sha256=sha256,
              parent_receipt_sha256=PARENTS[parent_name], parent_link_reproduced=True, parent_objects_count=len(objects),
              unchanged_objects=len(objects)-len(compiled), sources=changes, units=list(compiled),
              objects={unit: digest(obj) for unit, obj in compiled.items()}, imports=dependencies,
              overlay_sha256=digest(vfs), response_sha256=digest(response), player_cadence_flag=flag[:-1].decode(),
              staged_path=str(staged), staged_hard_link=True, game_run=False))
    print(version, sha256, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--parent", choices=PARENTS, default="authority-watch")
    build(parser.parse_args().parent)
