"""Compile the revised bounded selector and verify its WIP31 capture call sites."""
import ctypes
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[1]
BASE = MATCH / "submission-fixture"
SOURCE = HERE.parent / "source/runtime"


def check():
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    parent = runpy.run_path(str(BASE / "build_candidate.py"))
    previous = parent
    for _ in range(4):
        previous = previous["PREV"]
    _, manifests, original, _, _, _, _, _ = previous["inputs"]()
    paths = json.loads((BASE / "build.json").read_bytes())
    parent["pinned"](BASE / "ocarina-submission-fixture.exe", paths["sha256"])
    vfs = BASE / "objects/overlay.json"
    parent["pinned"](vfs, paths["overlay_sha256"])
    overlay = json.loads(vfs.read_bytes())
    rows = {row["name"]: row for row in overlay["roots"]}
    for path in SOURCE.iterdir():
        virtual = (original / "runtime" / path.name).as_posix()
        rows[virtual] = {"type": "file", "name": virtual, "external-contents": path.as_posix()}
    commands = manifests["partial"]["compile"] | manifests["flags"]["compile"]
    clang = Path(commands["vk_exec.c"][0])
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"])
    with tempfile.TemporaryDirectory(dir=HERE) as temp:
        env.update(TEMP=temp, TMP=temp)
        tmp = Path(temp)
        over = tmp / "overlay.json"
        over.write_text(json.dumps(dict(overlay, roots=list(rows.values()))), encoding="utf-8")
        for name in ("nvn_api_core.c", "vk_usnap.c"):
            args = list(commands.get(name, commands["vk_exec.c"]))
            args[args.index("-ivfsoverlay") + 1] = str(over)
            args[-1] = str(original / "runtime" / name)
            for flag in ("-o", "-MF", "-MT"):
                if flag in args:
                    index = args.index(flag)
                    del args[index:index + 2]
            args = [arg for arg in args if arg not in ("-MMD", "-MD", "-MP", "-c")]
            subprocess.run([*args, "-fsyntax-only"], env=env, check=True)
        exe = tmp / "check.exe"
        crypto = original / "runtime/third_party/monocypher/monocypher.c"
        subprocess.run([clang, "-std=gnu17", "-Werror", "-Wall", "-Wextra", "-O2", "-fsanitize=undefined",
                        "-fsanitize-trap=undefined", "-ivfsoverlay", over, "-I", SOURCE, "-I", original / "runtime",
                        HERE / "check.c", crypto, "-o", exe], env=env, check=True)
        subprocess.run([exe], env=env, check=True)
        print("WIP31 call sites, wider bounded capture and independent issue gate passed", flush=True)


if __name__ == "__main__":
    check()
