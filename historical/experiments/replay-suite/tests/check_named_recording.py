"""Run the production Vulkan packet path with headless command-buffer callbacks."""
import json
import os
from pathlib import Path
import subprocess

tests = Path(__file__).resolve().parent
suite = tests.parent
root = suite.parents[2]
runtime = suite / "source/runtime"
base = suite.with_name("writer-growth") / "source/runtime"
manifest = root / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"
compile_command = json.loads(manifest.read_bytes())["compile"]["vk_exec.c"]
clang = Path(compile_command[0])
env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"]}
for driver in (False, True):
    exe = tests / ("named-recording-vulkan.exe" if driver else "named-recording.exe")
    extra = ["-DNAMED_VULKAN_DRIVER_SMOKE"] if driver else []
    subprocess.run([
        str(clang), "-std=gnu11", "-O2", "-ffunction-sections", "-fdata-sections",
        "-fsanitize=undefined", "-fsanitize-trap=all", "-Wl,--gc-sections", *extra,
        "-I", str(runtime), "-I", str(base), *[flag for flag in compile_command if flag.startswith("-I")],
        str(tests / "named-recording.c"), str(runtime / "vk_rec.c"), "-lvulkan-1", "-o", str(exe),
    ], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)
