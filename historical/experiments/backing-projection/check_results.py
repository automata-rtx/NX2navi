"""Project exact WIP26 and WIP27 intervals over the same live backing store."""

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
ROOT = MATCH.parents[1]
ORIGINAL = MATCH / "writer-growth/source/runtime"


def excerpt(path):
    text = path.read_text()
    return text[text.index("enum { BACKING_PROJECT_RECEIPTS"):text.index("int mem_backing_current_range")]


if __name__ == "__main__":
    old = excerpt(ORIGINAL / "mem_import_backing.inc")
    for name in ("BACKING_PROJECT_RECEIPTS", "BACKING_PROJECT_INTERVALS", "BackingProjectReceipt",
                 "backing_projects", "mem_backing_project"):
        old = re.sub(rf"\b{name}\b", "base_" + name, old)
    fixture = (HERE / "projection_cases.c").read_text()
    fixture = fixture.replace("/* BASE */", old).replace(
        "/* CANDIDATE */", excerpt(HERE / "source/runtime/mem_import_backing.inc"))
    manifest = json.loads((ROOT / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/"
                           "input-manifest.json").read_bytes())
    clang = next(Path(path) for path in manifest["toolchain"] if Path(path).name == "clang.exe")
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"])
    with tempfile.TemporaryDirectory(dir=HERE) as directory:
        cn = Path(directory) / "backing_projection.c"
        exe = cn.with_suffix(".exe")
        cn.write_text(fixture)
        subprocess.run([str(clang), "-std=gnu17", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=undefined", "-fsanitize-trap=undefined", "-DRC_BACKING_SINGLE_THREADED",
                        "-I", str(ORIGINAL), str(ORIGINAL / "resource_core_backing.c"), str(cn), "-o", str(exe)],
                       env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True)

        parent = MATCH / "ordered-successor"
        builder = runpy.run_path(str(parent / "build_candidate.py"))
        _, manifests, original, _, _, _, _, _ = builder["PREV"]["PREV"]["inputs"]()
        receipt = json.loads((parent / "build.json").read_bytes())
        parent_overlay = parent / "objects/overlay.json"
        builder["pinned"](parent_overlay, receipt["overlay_sha256"])
        payload = json.loads(parent_overlay.read_bytes())
        virtual = (original / "runtime/mem_import_backing.inc").as_posix()
        entry, = (row for row in payload["roots"] if row["name"] == virtual)
        entry["external-contents"] = (HERE / "source/runtime/mem_import_backing.inc").as_posix()
        overlay = Path(directory) / "overlay.json"
        overlay.write_text(json.dumps(payload))
        commands = manifests["partial"]["compile"] | manifests["flags"]["compile"]
        args = list(commands["memory.c"])
        dep = Path(directory) / "memory.d"
        for flag, output in (("-ivfsoverlay", overlay), ("-MF", dep), ("-o", Path(directory) / "memory.o")):
            args[args.index(flag) + 1] = str(output)
        subprocess.run(args, env=env, check=True)
        assert virtual in dep.read_text().replace("\\ ", " ").replace("\\", "/")
        print("WIP26 memory translation unit compiled with the projection override.")
