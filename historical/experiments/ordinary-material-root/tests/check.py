"""Run the ordinary material receipt fixture and its exact WIP29 production syntax check."""
import ctypes
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[1]
BASE = MATCH / "cpu-sample-fast"
SOURCE = HERE.parent / "source/runtime"


def check():
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    current = runpy.run_path(str(BASE / "build_candidate.py"))
    ancestor = current
    for _ in range(5):
        ancestor = ancestor["PREV"]
    _, manifests, original, _, _, _, _, _ = ancestor["inputs"]()
    commands = manifests["partial"]["compile"] | manifests["flags"]["compile"]
    clang = Path(commands["vk_exec_draw.c"][0])
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"])
    with tempfile.TemporaryDirectory(dir=HERE) as folder:
        env.update(TEMP=folder, TMP=folder)
        tmp = Path(folder)
        exe = tmp / "check_source.exe"
        subprocess.run([clang, "-std=gnu17", "-Werror", "-Wall", "-Wextra", "-O2", "-fsanitize=undefined",
                        "-fsanitize-trap=undefined", "-I", SOURCE, HERE / "check_source.c", "-o", exe],
                       env=env, check=True)
        subprocess.run([exe], env=env, check=True)
        print("Ordinary material receipt predicate and fallback checks passed", flush=True)
        overlay_path = BASE / "objects/overlay.json"
        parent = json.loads((BASE / "build.json").read_bytes())
        current["pinned"](overlay_path, parent["overlay_sha256"])
        current["pinned"](BASE / "ocarina-cpu-sample-fast.exe", parent["sha256"])
        overlay = json.loads(overlay_path.read_bytes())
        rows = {row["name"]: row for row in overlay["roots"]}
        changed = {}
        for p in sorted(SOURCE.iterdir()):
            key = "runtime/" + p.name
            virtual = (original / key).as_posix()
            rows[virtual] = {"type": "file", "name": virtual, "external-contents": p.as_posix()}
            changed[key] = current["digest"](p)
        overlay["roots"] = list(rows.values())
        path = tmp / "overlay.json"
        path.write_text(json.dumps(overlay), encoding="utf-8")
        objects = [Path(s.strip('"')) for s in (BASE / "objects/link.rsp").read_text().splitlines()]
        sources = {Path(name).relative_to(original).as_posix(): Path(row["external-contents"])
                   for name, row in rows.items()}
        units = current["affected_units"](sources, changed, objects)
        for unit in units:
            args = list(commands.get(Path(unit).name, commands["vk_exec.c"]))
            args[args.index("-ivfsoverlay") + 1] = str(path)
            args[-1] = str(original / unit)
            for flag in ("-o", "-MF", "-MT"):
                if flag in args:
                    i = args.index(flag)
                    del args[i:i + 2]
            args = [arg for arg in args if arg not in ("-MMD", "-MD", "-MP", "-c")]
            subprocess.run([*args, "-fsyntax-only"], env=env, check=True)
        print("Exact WIP29 parent syntax passed for", ", ".join(units), flush=True)


if __name__ == "__main__":
    check()
