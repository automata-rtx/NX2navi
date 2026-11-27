"""Build the declaration check against the functions that will be linked into the candidate."""
from pathlib import Path
import json
import os
import subprocess

tests = Path(__file__).resolve().parent
suite = tests.parent
base = suite.with_name("writer-growth") / "source/runtime"
src = suite / "source/runtime"
flags = suite.parents[2] / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"
cc = Path(json.loads(flags.read_bytes())["compile"]["vk_exec.c"][0])
env = {**os.environ, "PATH": str(cc.parent) + os.pathsep + os.environ["PATH"]}
draw = (src / "vk_exec.c").read_text()
start = draw.index("// Sample the owner that performs declarations.")
end = draw.index("static void resource_group_append(", start)
(tests / "state-declare-integration.inc").write_text(draw[start:end])
exe = tests / "state-declarations.exe"
registry = src / "resource_core_registry.c"
subprocess.run([str(cc), "-std=gnu11", "-O2", "-fsanitize=undefined", "-fsanitize-trap=all",
                "-DRC_REGISTRY_SINGLE_THREADED", "-I", str(src), "-I", str(base),
                str(tests / "state-declarations.c"), str(registry if registry.exists() else base / registry.name),
                "-o", str(exe)], env=env, check=True)
subprocess.run([str(exe)], env=env, check=True)
