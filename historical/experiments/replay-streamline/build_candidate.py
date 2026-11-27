"""Build the replay changes on the exact WIP 22 renderer and recorder."""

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
BASE = MATCH / "player-cadence"
PLAYER = runpy.run_path(str(BASE / "build_candidate.py"))
TOOLS = PLAYER["TOOLS"]
need, digest, pinned, save_json, link, imports = (
    TOOLS[name] for name in ("need", "digest", "pinned", "save_json", "link", "imports")
)
PARENT = "af29f06bf413c586a31e3f0ce76d3b264b0fbac01bed89d1b623681a9955060e"
RECEIPT = "77118206fb35eb63b227059d39ec4375a7f1e84d96436ceab311f38c6323c0cf"
STEM = "ocarina-replay-streamline"
UNITS = ("resource_core_registry.c", "vk_exec_draw.c", "vk_memory.c", "vk_texture.c")
REQUIRED = {
    "resource_core_registry.c", "resource_core_registry.h", "texture_table_watch.h",
    "vk_memory.c", "vk.h", "vk_texture.c", "vk_cpu_sample_source.inc",
    "vk_texture_uses.h", "vk_texture_material.h", "vk_texture_lifetime.h", "vk_native_custody_memory.inc",
}
ADDRESS = {"texture_table_members.inc", "texture_table_sample.inc", "texture_table_address_census.h"}


def inputs():
    manifests, original, _, expected, _ = TOOLS["validate_inputs"]()
    _, hashes = PLAYER["verify_parent"]("native-choice-refresh", expected)
    receipt = BASE / "build.json"
    pinned(receipt, RECEIPT)
    parent = json.loads(receipt.read_bytes())
    need(parent["sha256"] == PARENT and parent["parent_lane"] == "native-choice-refresh", "Unexpected parent")
    pinned(BASE / "ocarina-player-cadence.exe", PARENT)
    response = BASE / "objects/link.rsp"
    vfs = BASE / "objects/overlay.json"
    pinned(response, parent["response_sha256"])
    pinned(vfs, parent["overlay_sha256"])
    expected.update(parent["sources"])
    overlay = json.loads(vfs.read_bytes())
    roots = {entry["name"]: entry for entry in overlay["roots"]}
    need(len(roots) == len(overlay["roots"]) == 507, "Unexpected parent overlay")
    for virtual, entry in roots.items():
        relative = Path(virtual).relative_to(original).as_posix()
        pinned(Path(entry["external-contents"]), expected[relative])
    for name, hash_ in parent["objects"].items():
        hashes[str(BASE / "objects" / ("rt_" + Path(name).stem + ".o"))] = hash_
    objects = [Path(line.strip('"')) for line in response.read_text().splitlines()]
    need(len(objects) == len(set(objects)) == 736, "Unexpected parent objects")
    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(lambda path: pinned(path, hashes[str(path)]), objects))
    return parent, manifests, original, expected, roots, overlay, response, objects


def build():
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
        check = Path(folder) / "ocarina-player-cadence-link-output.exe"
        link(flags["link"], env, response, check)
        pinned(check, PARENT)
    print("Verified byte-identical WIP 22 from 736 pinned objects.", flush=True)

    source = HERE / "source/runtime"
    files = {path.name for path in source.iterdir()}
    need(REQUIRED <= files <= REQUIRED | ADDRESS, "Unexpected WIP 23 source inventory")
    changes = {}
    for name in sorted(files):
        relative = "runtime/" + name
        path = source / name
        hash_ = digest(path)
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

    compiled = {}
    dependencies = set()
    with ThreadPoolExecutor(max_workers=2) as pool:
        for unit, (obj, seen) in zip(UNITS, pool.map(compile_unit, UNITS), strict=True):
            (index,) = (i for i, path in enumerate(objects) if path.name == obj.name)
            objects[index] = obj
            compiled[unit] = obj
            dependencies.update(seen)
    need(dependencies == set(changes), "Sources missing from compiled dependencies: " + ", ".join(set(changes) - dependencies))

    objdump = clang.with_name("objdump.exe")
    for unit, call in (
        ("vk_texture.c", "vk_native_image_retirement_serial"),
        ("vk_texture.c", "vk_mem_reuse_clean_texture_snapshot"),
        ("vk_exec_draw.c", "vk_texture_publication_has_retired"),
        ("vk_exec_draw.c", "rc_registry_journal_window_begin"),
        ("vk_exec_draw.c", "rc_registry_journal_window_finish"),
    ):
        output = subprocess.check_output([str(objdump), "-r", str(compiled[unit])], env=env, text=True)
        need(re.search(rf"\bIMAGE_REL_AMD64_REL32\s+{call}\s*$", output, re.M), f"Missing caller: {call}")

    response = out / "link.rsp"
    response.write_text("\n".join(f'"{path.as_posix()}"' for path in objects) + "\n", encoding="utf-8")
    pending = out / (STEM + "-link-output.exe")
    link(flags["link"], env, response, pending)
    executable_imports = imports(pending, objdump, env)
    need(executable_imports == parent["imports"], "Executable imports changed")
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
    save_json(HERE / "build.json", dict(version=version, parent=PARENT, sha256=sha256,
              parent_receipt_sha256=RECEIPT, parent_link_reproduced=True, parent_objects_count=len(objects),
              unchanged_objects=len(objects)-len(compiled), sources=changes, units=list(compiled),
              objects={unit: digest(obj) for unit, obj in compiled.items()}, imports=executable_imports,
              overlay_sha256=digest(vfs), response_sha256=digest(response), staged_path=str(staged),
              staged_hard_link=True, game_run=False))
    print(version, sha256, flush=True)


if __name__ == "__main__":
    build()
