"""Link bounded mirror-word and named-planning observations against WIP 18."""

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
BASE = HERE.with_name("finite-origin")
ORIGIN = runpy.run_path(str(BASE / "build_candidate.py"))
HELPERS = ORIGIN["HELPERS"]
need, digest, pinned, save_json, link = (HELPERS[key] for key in ("need", "digest", "pinned", "save_json", "link"))
PARENT = "fa1684a8b3737b57cf536d2701a57dfb028c75c5e81a70c5aec4bc97be5c386a"
PINS = {
    "build.json": "4a8d4266ec3564b90d8fab92a6be867bda259d4bda026535116d7a771d9f0e4c",
    "objects/overlay.json": "0e89a7dbf4e2218462c4f4dc5d39e7beb0577a8b2caa061aacfeaad3e55f7ede",
    "objects/link.rsp": "57c43a28b9261fc37a7efacaff35819969be66a56805546e1a734a3b796c5410",
}
CHANGED = {"vk_memory.c", "vk_mirror_origin.inc", "vk_regular_device_memory.inc", "vk_finite_handle_source.inc",
           "vk_finite_handle_shadow.inc", "texture_table_draw.inc", "texture_table_watch.h"}
ADDED = {"vk_mirror_word_trace.h", "vk_mirror_word_trace.inc", "texture_table_cause.inc"}
UNITS = ("vk_memory.c", "vk_exec_draw.c")


def build():
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    manifests, pre_parent, _, prior_hashes = ORIGIN["parent_inputs"]()
    for path, expected in PINS.items():
        pinned(BASE / path, expected)
    parent_exe = BASE / "ocarina-finite-origin.exe"
    pinned(parent_exe, PARENT)
    parent = json.loads((BASE / "build.json").read_bytes())
    need(parent["sha256"] == PARENT, "Unexpected WIP 18 receipt")
    flags = manifests["flags"]
    original = Path(flags["compile"]["vk_exec_draw.c"][-1]).parents[1]
    clang = Path(flags["compile"]["vk_exec_draw.c"][0])
    out = HERE / "objects"
    out.mkdir(exist_ok=True)
    env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"], "TMP": str(out), "TEMP": str(out)}

    base_rsp = BASE / "objects/link.rsp"
    objects = [Path(line.strip('"')) for line in base_rsp.read_text().splitlines()]
    need(len(objects) == len(set(objects)) == 738, "Unexpected WIP 18 object inventory")
    for name, hash_ in parent["objects"].items():
        prior_hashes[str(BASE / "objects" / ("rt_" + Path(name).stem + ".o"))] = hash_
    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(lambda path: pinned(path, prior_hashes[str(path)]), objects))

    expected = dict(manifests["partial"]["effective_source_inputs"])
    expected["runtime/resource_core_registry.c"] = manifests["writer-growth"]["registry_source_new_sha256"]
    for receipt in (*(manifests[lane] for lane in ("replay-suite", "texture-reuse", "address-index", "draw-reuse")),
                    pre_parent, parent):
        expected.update(receipt["sources"])
    overlay = json.loads((BASE / "objects/overlay.json").read_bytes())
    roots = {entry["name"]: entry for entry in overlay["roots"]}
    need(len(roots) == len(overlay["roots"]) == 513, "Unexpected WIP 18 overlay")
    changes = {}
    replacement_drift = {}
    for virtual, entry in roots.items():
        relative = Path(virtual).relative_to(original).as_posix()
        current = digest(entry["external-contents"])
        if current != expected[relative] and relative == "runtime/vk_finite_handle_source.inc":
            replacement_drift[relative] = {"wip18_build": expected[relative], "current_wip18_source": current}
        else:
            need(current == expected[relative], f"Inherited source changed: {relative}")
    runtime = HERE / "source/runtime"
    need({path.name for path in runtime.iterdir()} == CHANGED | ADDED, "Unexpected or incomplete WIP 19 source")
    for name in sorted(CHANGED | ADDED):
        relative = "runtime/" + name
        virtual = (original / relative).as_posix()
        need((virtual in roots) == (name in CHANGED), f"Unexpected overlay status: {relative}")
        path = runtime / name
        changes[relative] = digest(path)
        need(changes[relative] != expected.get(relative), f"Unchanged replacement: {relative}")
        roots[virtual] = {"type": "file", "name": virtual, "external-contents": path.as_posix()}
    overlay["roots"] = list(roots.values())
    vfs = out / "overlay.json"
    save_json(vfs, overlay)

    with tempfile.TemporaryDirectory(prefix="wip18-control-", dir=out) as directory:
        control = Path(directory) / "origin-link-output.exe"
        link(flags["link"], env, base_rsp, control)
        pinned(control, PARENT)
    print("Verified byte-identical WIP 18 from 738 pinned objects.", flush=True)

    commands = manifests["partial"]["compile"] | flags["compile"]
    compiled = {}
    dependencies = set()
    for unit in UNITS:
        args = list(commands[unit])
        obj = out / ("rt_" + Path(unit).stem + ".o")
        dep = obj.with_suffix(".d")
        for command_flag, path in (("-o", obj), ("-MF", dep), ("-ivfsoverlay", vfs)):
            args[args.index(command_flag) + 1] = str(path)
        subprocess.run(args, env=env, check=True)
        symbols = dep.read_text().replace("\\ ", " ").replace("\\", "/")
        dependencies |= {name for name in changes if (original / name).as_posix() in symbols}
        compiled[unit] = obj
    need(dependencies == set(changes), "Missing compiled dependencies: " + ", ".join(sorted(set(changes) - dependencies)))
    response = out / "link.rsp"
    selected = ORIGIN["replace_objects"](objects, compiled)
    response.write_text("\n".join(f'"{path.as_posix()}"' for path in selected) + "\n")
    exe = HERE / "ocarina-finite-mirror.exe"
    pending = out / "mirror-link-output.exe"
    link(flags["link"], env, response, pending)
    objdump = clang.with_name("objdump.exe")
    imports = HELPERS["imports"](pending, objdump, env)
    need(imports == parent["imports"], "Executable imports changed")
    symbols = HELPERS["symbols"](pending, clang.with_name("nm.exe"), env)
    HELPERS["verify_close_hook"](pending, objdump, env)
    ORIGIN["caller_gate"](pending, objdump, env)
    relocs = subprocess.check_output([str(objdump), "-r", str(compiled["vk_exec_draw.c"])], env=env, text=True)
    for name in ("vk_mem_mirror_word_trace", "vk_mem_mirror_word_trace_result"):
        need(re.search(rf"\bIMAGE_REL_AMD64_REL32\s+{name}\s*$", relocs, re.M), f"Missing diagnostic caller {name}")
    for path, hash_ in changes.items():
        pinned(HERE / "source" / path, hash_)
    os.replace(pending, exe)
    staged = HERE.parent / "2nx2navi" / exe.name
    with tempfile.TemporaryDirectory(prefix="stage-", dir=out) as directory:
        hardlink = Path(directory) / exe.name
        os.link(exe, hardlink)
        os.replace(hardlink, staged)
    need(os.path.samefile(exe, staged), "Staged executable is not a hardlink")
    sha256 = digest(exe)
    save_json(HERE / "build.json", dict(version=(HERE / "VERSION").read_text().strip(), parent=PARENT,
              sha256=sha256, parent_pins=PINS, parent_link_reproduced=True, parent_objects_count=len(objects),
              unchanged_objects=len(objects)-len(compiled), replaced_parent_source_drift=replacement_drift,
              overlay_sha256=digest(vfs), response_sha256=digest(response), sources=changes, units=list(compiled),
              objects={unit: digest(obj) for unit, obj in compiled.items()}, imports=imports, linked_symbols=symbols,
              linked_mirror_observe_and_report=True, linked_close_hook=True, opt_in_flag=parent["opt_in_flag"],
              staged_path=str(staged), staged_hard_link=True, game_run=False))
    print((HERE / "VERSION").read_text().strip(), sha256, flush=True)


if __name__ == "__main__":
    build()
