"""Run the standalone differential for the binding receipt with the pinned compiler."""
import ctypes
import json
import os
from pathlib import Path
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
MANIFEST = ROOT / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"


if __name__ == "__main__":
    data = json.loads(MANIFEST.read_bytes())
    clang = next(Path(p) for p in data["toolchain"] if Path(p).name == "clang.exe")
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"])
    with tempfile.TemporaryDirectory(dir=HERE) as scratch:
        exe = Path(scratch) / "test.exe"
        env.update(TEMP=scratch, TMP=scratch)
        subprocess.run([clang, "-std=c17", "-O2", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                        "-fsanitize-trap=undefined", "-I", HERE.parent / "source/runtime", HERE / "check_model.c",
                        "-o", exe], env=env, check=True)
        subprocess.run([exe], env=env, check=True)
    print("Binding shadow model passed")
