"""Compare every emitted registry event for the ordered-writer lookup against WIP 15."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[1]
ROOT = MATCH.parents[1]
BASE = MATCH / "texture-reuse/source/runtime/resource_core_registry.c"
CANDIDATE = HERE.parent / "declaration/resource_core_registry.c"
MANIFEST = ROOT / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"


def main():
    candidate = Path(sys.argv[1]) if len(sys.argv) == 2 else CANDIDATE
    compiler = Path(json.loads(MANIFEST.read_bytes())["compile"]["vk_exec.c"][0])
    env = {**os.environ, "PATH": str(compiler.parent) + os.pathsep + os.environ["PATH"]}
    includes = [BASE.parent, MATCH / "writer-growth/source/runtime"]
    args = [str(compiler), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
            "-fsanitize-trap=all", "-DRC_REGISTRY_SINGLE_THREADED", *(f"-I{path}" for path in includes)]
    fixture = HERE / "schedule-overlap.c"
    with tempfile.TemporaryDirectory(prefix="schedule-overlap-", dir=HERE) as directory:
        outputs = []
        for label, source in (("before", BASE), ("after", candidate)):
            executable = Path(directory) / f"{label}.exe"
            subprocess.run([*args, str(fixture), str(source), "-o", str(executable)], env=env, check=True)
            outputs.append(subprocess.check_output([str(executable)], env=env, text=True).splitlines())
    before, after = outputs
    assert before[0] == after[0], (before, after)
    counts = [int(out[1].split()[1]) for out in outputs]
    assert 0 < counts[1] < counts[0] // 10, counts
    print(f"Identical ordered schedule history {after[0].split()[1]}. Registration tree visits {counts[0]} to {counts[1]}.")


if __name__ == "__main__":
    main()
