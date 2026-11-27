"""Run the named table sampling fixture with the renderer's pinned Clang."""
import ctypes
import json
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[4]
lane = root / "build/triforce-match/named-table-cost"
build = root / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production"
manifest = json.loads((build / "input-manifest.json").read_bytes())
clang = next(Path(n) for n in manifest["toolchain"] if Path(n).name == "clang.exe")
env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"])
if os.name == "nt":
    ctypes.windll.kernel32.SetErrorMode(0x8003)

with tempfile.TemporaryDirectory(dir=lane) as location:
    env.update(TEMP=location, TMP=location)
    source = lane / "tests/cost_timer.c"
    target = Path(location) / "cost_timer.exe"
    subprocess.run([str(clang), "-std=gnu17", "-O2", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                    "-fsanitize-trap=undefined", str(source), "-o", str(target)], env=env, check=True)
    subprocess.run([str(target)], env=env, check=True)
