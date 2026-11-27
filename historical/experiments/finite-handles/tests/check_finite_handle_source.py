"""Run the headless source fixture and check the include against the pinned draw runtime."""

import ctypes
import json
import os
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parents[3]
MATCH = HERE.parents[1]
SOURCE = HERE.parent / "source/runtime"
MANIFEST = PROJECT / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"
sys.path.insert(0, str(PROJECT / "tools"))
from check_content import GENERATED_MARKER


def check_runtime(command, env, out):
    overlay = json.loads((MATCH / "draw-reuse/objects/overlay.json").read_bytes())
    entry, = (item for item in overlay["roots"] if item["name"].endswith("/runtime/vk_exec_draw.c"))
    original = Path(entry["external-contents"]).read_text(encoding="utf-8")
    anchor = '#include "vk_pool_image_domain_observer.inc"'
    assert original.count(anchor) == 1
    source = out / "draw-source-check.c"
    added = '#include "' + (SOURCE / "vk_finite_handle_source.inc").as_posix() + '"'
    source.write_text("// " + GENERATED_MARKER + "\n" + original.replace(anchor, anchor + "\n" + added), encoding="utf-8")
    entry["external-contents"] = source.as_posix()
    vfs = out / "draw-source-overlay.json"
    vfs.write_text(json.dumps(overlay), encoding="utf-8")
    args = list(command)
    args[args.index("-ivfsoverlay") + 1] = str(vfs)
    for flag in ("-o", "-MF", "-MT"):
        if flag in args:
            pos = args.index(flag)
            del args[pos:pos + 2]
    args = [arg for arg in args if arg not in ("-c", "-MMD", "-MD")]
    args.insert(1, "-fsyntax-only")
    subprocess.run(args, env=env, check=True)
    print("Pinned draw runtime accepts finite handle source include")


def main():
    if os.name == "nt":
        ctypes.windll.kernel32.SetErrorMode(0x8003)
    record = json.loads(MANIFEST.read_bytes())
    command = record["compile"]["vk_exec_draw.c"]
    clang = Path(command[0])
    env = dict(os.environ)
    env["PATH"] = str(clang.parent) + os.pathsep + env["PATH"]
    out = HERE / "compiled"
    out.mkdir(exist_ok=True)
    exe = out / "finite-handle-source.exe"
    subprocess.run([str(clang), "-std=gnu17", "-O2", "-I" + str(SOURCE),
                    str(HERE / "finite_handle_source.c"), "-o", str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)
    check_runtime(command, env, out)


if __name__ == "__main__":
    main()
