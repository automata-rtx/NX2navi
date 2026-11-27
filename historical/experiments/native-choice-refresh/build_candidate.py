"""Build the native choice refresh from the exact WIP 16 renderer."""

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
TOOLS = runpy.run_path(str(HERE.with_name("finite-handles") / "build_candidate.py"))
BASE = TOOLS["BASE"]
PARENT = TOOLS["PARENT"]
RESPONSE = TOOLS["RESPONSE"]
need, digest, pinned, save_json, link, imports = (
    TOOLS[name] for name in ("need", "digest", "pinned", "save_json", "link", "imports")
)
PARENT_OBJECTS = HERE.with_name("finite-handles") / "objects/parent-objects.json"
PARENT_OBJECTS_SHA = "e04c4ee3d914a4280235b83471bf35f24da21c6a463afad5c877ab5f4986357d"
STEM = "ocarina-native-choice-refresh"
UNITS = {
    "vk_exec_draw.c": ("texture_table_draw.inc", "texture_table_watch.h", "vk_texture_table.h", "resource_core_registry.h"),
    "vk_texture.c": ("texture_table_sample.inc", "vk_texture_table.h"),
    "resource_core_registry.c": ("resource_core_registry.h",),
}
FORBIDDEN_PROBES = (
    b"NX2NAVI_FINITE_HANDLES_SHADOW",
    b"finite handle shadow:",
    b"named table causes",
    b"vk_mem_mirror_word_trace",
)


def validate_inputs():
    manifests = TOOLS["data_inputs"]()
    flags = manifests["flags"]
    original = Path(flags["compile"]["vk_exec_draw.c"][-1]).parents[1]
    expected = dict(manifests["partial"]["effective_source_inputs"])
    expected["runtime/resource_core_registry.c"] = manifests["writer-growth"]["registry_source_new_sha256"]
    for lane in ("replay-suite", "texture-reuse", "address-index", "draw-reuse"):
        expected.update(manifests[lane]["sources"])
    overlay = manifests["parent-overlay"]
    roots = {entry["name"]: entry for entry in overlay["roots"]}
    need(len(roots) == len(overlay["roots"]) == 507, "Unexpected WIP 16 overlay inventory")
    for virtual, entry in roots.items():
        relative = Path(virtual).relative_to(original).as_posix()
        pinned(Path(entry["external-contents"]), expected[relative])
    pinned(PARENT_OBJECTS, PARENT_OBJECTS_SHA)
    object_hashes = json.loads(PARENT_OBJECTS.read_bytes())
    objects = [Path(line.strip('"')) for line in RESPONSE.read_text().splitlines()]
    need(len(objects) == len(set(objects)) == len(object_hashes) == 736, "Unexpected WIP 16 object inventory")
    with ThreadPoolExecutor(max_workers=4) as workers:
        list(workers.map(lambda path: pinned(path, object_hashes[str(path)]), objects))
    return manifests, original, roots, expected, objects


def build():
    # Suppress missing compiler dependency dialogs in every child process.
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    manifests, original, roots, expected, objects = validate_inputs()
    flags = manifests["flags"]
    clang = Path(flags["compile"]["vk_exec_draw.c"][0])
    out = HERE / "objects"
    out.mkdir(exist_ok=True)
    env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"],
           "TEMP": str(out), "TMP": str(out)}
    changes = {}
    source = HERE / "source/runtime"
    changed_files = {"resource_core_registry.c"} | {name for dependencies in UNITS.values() for name in dependencies}
    need({path.name for path in source.iterdir()} == changed_files, "Unexpected WIP 20 source inventory")
    for name in sorted(changed_files):
        relative = "runtime/" + name
        virtual = (original / relative).as_posix()
        path = source / name
        changes[relative] = digest(path)
        need(virtual in roots and changes[relative] != expected[relative], f"Unchanged source replacement: {relative}")
        roots[virtual] = {"type": "file", "name": virtual, "external-contents": path.as_posix()}
    overlay = manifests["parent-overlay"]
    overlay["roots"] = list(roots.values())
    vfs = out / "overlay.json"
    save_json(vfs, overlay)

    with tempfile.TemporaryDirectory(prefix="wip16-control-", dir=out) as folder:
        control = Path(folder) / "link-output.exe"
        link(flags["link"], env, RESPONSE, control)
        pinned(control, PARENT)
    print("Verified byte-identical WIP 16 link from 736 pinned objects.", flush=True)

    commands = manifests["partial"]["compile"] | flags["compile"]
    compiled = {}
    for unit, includes in UNITS.items():
        args = list(commands[unit])
        obj = out / ("rt_" + Path(unit).stem + ".o")
        dep = obj.with_suffix(".d")
        for flag, path in (("-o", obj), ("-MF", dep), ("-ivfsoverlay", vfs)):
            args[args.index(flag) + 1] = str(path)
        subprocess.run(args, env=env, check=True)
        deps = dep.read_text().replace("\\ ", " ").replace("\\", "/")
        for name in (unit, *includes):
            need((original / "runtime" / name).as_posix() in deps, f"Missing compiled dependency: {unit}: {name}")
        (index,) = (i for i, path in enumerate(objects) if path.name == obj.name)
        objects[index] = obj
        compiled[unit] = obj
    objdump = clang.with_name("objdump.exe")
    caller_relocations = subprocess.check_output([str(objdump), "-r", str(compiled["vk_exec_draw.c"])],
                                                 env=env, text=True)
    callers = ("vk_texture_table_selection_unchanged_locked", "rc_registry_schedule_changes_with_loss")
    for symbol in callers:
        need(re.search(rf"\bIMAGE_REL_AMD64_REL32\s+{symbol}\s*$", caller_relocations, re.M),
             f"Renderer does not reference {symbol}")

    response = out / "link.rsp"
    response.write_text("\n".join(f'"{path.as_posix()}"' for path in objects) + "\n", encoding="utf-8")
    pending = out / (STEM + "-link-output.exe")
    link(flags["link"], env, response, pending)
    exe = HERE / (STEM + ".exe")
    dependencies = imports(pending, objdump, env)
    need(dependencies == imports(BASE / "ocarina-draw-reuse.exe", objdump, env), "Executable imports changed")
    with pending.open("rb") as file:
        data = file.read()
        need(not any(marker in data for marker in FORBIDDEN_PROBES), "Diagnostic probe linked into WIP 20")
    for relative, expected_hash in changes.items():
        pinned(HERE / "source" / relative, expected_hash)
    os.replace(pending, exe)
    staged = HERE.parent / "2nx2navi" / exe.name
    with tempfile.TemporaryDirectory(prefix="stage-", dir=out) as folder:
        staging = Path(folder) / exe.name
        os.link(exe, staging)
        os.replace(staging, staged)
    need(os.path.samefile(exe, staged), "Staged executable is not a hard link")
    sha256 = digest(exe)
    pinned(staged, sha256)
    version = (HERE / "VERSION").read_text().strip()
    save_json(HERE / "build.json", dict(
        version=version, parent=PARENT, sha256=sha256, parent_link_reproduced=True,
        parent_objects_count=len(objects), unchanged_objects=len(objects)-len(compiled),
        parent_manifest_pins={name: expected for name, (_, expected) in TOOLS["MANIFESTS"].items()},
        parent_object_manifest_sha256=PARENT_OBJECTS_SHA, parent_response_sha256=TOOLS["RESPONSE_HASH"],
        overlay_sha256=digest(vfs), response_sha256=digest(response), sources=changes,
        units=list(compiled), objects={unit: digest(obj) for unit, obj in compiled.items()},
        imports=dependencies, linked_calls=callers, shadow_probes_present=False,
        staged_path=str(staged), staged_hard_link=True, game_run=False))
    print(version, sha256, flush=True)


if __name__ == "__main__":
    build()
