"""Build the authority-watch change against the verified WIP 20 executable."""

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
BASE = HERE.with_name("native-choice-refresh")
TOOLS = runpy.run_path(str(BASE / "build_candidate.py"))
need, digest, pinned, save_json, link, imports = (
    TOOLS[name] for name in ("need", "digest", "pinned", "save_json", "link", "imports")
)
PARENT = "869c073dae563d9c090e0407249fe3228dbad730f6afef39268acd618bb387b9"
PARENT_RECEIPT = "76e1eb16ec1b2ed92c50448710de4e1f96c53445c5edf27e7bf494718bffe6b0"
STEM = "ocarina-authority-watch"
UNITS = {
    "vk_exec_draw.c": ("texture_table_watch.h", "resource_core_registry.h"),
    "resource_core_registry.c": ("resource_core_registry.h",),
}


def build():
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    manifests, original, _, source_hashes, _ = TOOLS["validate_inputs"]()
    receipt = BASE / "build.json"
    pinned(receipt, PARENT_RECEIPT)
    parent = json.loads(receipt.read_bytes())
    parent_stem = TOOLS["STEM"]
    parent_exe = BASE / (parent_stem + ".exe")
    pinned(parent_exe, PARENT)
    need(parent["sha256"] == PARENT, "Unexpected WIP 20 receipt")
    response = BASE / "objects/link.rsp"
    vfs = BASE / "objects/overlay.json"
    pinned(response, parent["response_sha256"])
    pinned(vfs, parent["overlay_sha256"])
    source_hashes.update(parent["sources"])
    overlay = json.loads(vfs.read_bytes())
    roots = {entry["name"]: entry for entry in overlay["roots"]}
    need(len(roots) == len(overlay["roots"]) == 507, "Unexpected WIP 20 overlay")
    for virtual, entry in roots.items():
        relative = Path(virtual).relative_to(original).as_posix()
        pinned(Path(entry["external-contents"]), source_hashes[relative])
    objects = [Path(line.strip('"')) for line in response.read_text().splitlines()]
    parent_hashes = json.loads(TOOLS["PARENT_OBJECTS"].read_bytes())
    for unit, hash_ in parent["objects"].items():
        parent_hashes[str(BASE / "objects" / ("rt_" + Path(unit).stem + ".o"))] = hash_
    need(len(objects) == len(set(objects)) == 736, "Unexpected WIP 20 object count")
    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(lambda path: pinned(path, parent_hashes[str(path)]), objects))

    flags = manifests["flags"]
    commands = manifests["partial"]["compile"] | flags["compile"]
    clang = Path(commands["vk_exec_draw.c"][0])
    out = HERE / "objects"
    out.mkdir(exist_ok=True)
    env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"],
           "TEMP": str(out), "TMP": str(out)}
    with tempfile.TemporaryDirectory(prefix="wip20-control-", dir=out) as folder:
        check = Path(folder) / (parent_stem + "-link-output.exe")
        link(flags["link"], env, response, check)
        pinned(check, PARENT)
    print("Verified byte-identical WIP 20 from 736 pinned objects.", flush=True)

    changes = {}
    source = HERE / "source/runtime"
    files = {"resource_core_registry.c"} | {name for dependencies in UNITS.values() for name in dependencies}
    need({path.name for path in source.iterdir()} == files, "Unexpected WIP 21 source inventory")
    for name in sorted(files):
        relative = "runtime/" + name
        path = source / name
        hash_ = digest(path)
        need(hash_ != source_hashes[relative], f"Unchanged replacement: {relative}")
        virtual = (original / relative).as_posix()
        roots[virtual] = {"type": "file", "name": virtual, "external-contents": path.as_posix()}
        changes[relative] = hash_
    overlay["roots"] = list(roots.values())
    vfs = out / "overlay.json"
    save_json(vfs, overlay)
    compiled = {}
    for unit, includes in UNITS.items():
        args = list(commands[unit])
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
    callers = ("rc_registry_recent_authority_changes", "vk_texture_table_selection_unchanged_locked")
    relocations = subprocess.check_output([str(objdump), "-r", str(compiled["vk_exec_draw.c"])], env=env, text=True)
    for name in callers:
        need(re.search(rf"\bIMAGE_REL_AMD64_REL32\s+{name}\s*$", relocations, re.M), f"Missing caller: {name}")
    response = out / "link.rsp"
    response.write_text("\n".join(f'"{path.as_posix()}"' for path in objects) + "\n", encoding="utf-8")
    pending = out / (STEM + "-link-output.exe")
    link(flags["link"], env, response, pending)
    dependencies = imports(pending, objdump, env)
    need(dependencies == parent["imports"], "Executable imports changed")
    for relative, hash_ in changes.items():
        pinned(HERE / "source" / relative, hash_)
    exe = HERE / (STEM + ".exe")
    os.replace(pending, exe)
    staged = HERE.parent / "2nx2navi" / exe.name
    with tempfile.TemporaryDirectory(prefix="stage-", dir=out) as folder:
        hardlink = Path(folder) / exe.name
        os.link(exe, hardlink)
        os.replace(hardlink, staged)
    need(os.path.samefile(exe, staged), "Staged executable is not a hard link")
    sha256 = digest(exe)
    pinned(staged, sha256)
    version = (HERE / "VERSION").read_text().strip()
    save_json(HERE / "build.json", dict(version=version, parent=PARENT, sha256=sha256,
              parent_receipt_sha256=PARENT_RECEIPT, parent_link_reproduced=True, parent_objects_count=len(objects),
              unchanged_objects=len(objects)-len(compiled), sources=changes, units=list(compiled),
              objects={unit: digest(obj) for unit, obj in compiled.items()}, imports=dependencies,
              overlay_sha256=digest(vfs), response_sha256=digest(response), linked_calls=callers,
              staged_path=str(staged), staged_hard_link=True, game_run=False))
    print(version, sha256, flush=True)


if __name__ == "__main__":
    build()
