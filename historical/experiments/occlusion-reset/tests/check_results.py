"""Run the effective WIP25 and reset-only resolution paths against one query ring."""
import ctypes
import json
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[4]
match = root / "build/triforce-match"
lane = match / "occlusion-reset"
old = match / "writer-growth/source/runtime/vk_exec_xfer.c"
new = lane / "source/runtime/vk_exec_xfer.c"
fixture = Path(__file__).with_name("reset_results.c").read_text(encoding="utf-8")
manifest = json.loads((root / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json").read_bytes())
clang = next(Path(n) for n in manifest["toolchain"] if Path(n).name == "clang.exe")
env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"])
if os.name == "nt":
    ctypes.windll.kernel32.SetErrorMode(0x8003)

rows = []
with tempfile.TemporaryDirectory(dir=lane) as location:
    directory = Path(location)
    env.update(TEMP=location, TMP=location)
    for n, runtime in enumerate((old, new)):
        data = runtime.read_text(encoding="utf-8")
        block = data[data.index("#define OQ_BATCH 256"):data.index("// Hands the segment to the completion thread")]
        flags = "-DCANDIDATE=" + str(n)
        source = directory / f"case_{n}.c"
        target = source.with_suffix(".exe")
        source.write_text(fixture.replace("/* OQ_RUNTIME */", block), encoding="utf-8")
        subprocess.run([str(clang), flags, "-std=gnu17", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=undefined", "-fsanitize-trap=undefined", str(source), "-o", str(target)],
                       env=env, check=True)
        rows.append(subprocess.check_output([str(target)], env=env, text=True).splitlines())
assert rows[0][0] == rows[1][0], rows
assert int(rows[1][1]) == 0 and int(rows[0][1]) > 0, rows
assert int(rows[1][2]) <= int(rows[0][2]), rows
print(f"Occlusion result differential passed. Cold reset-only API calls {rows[0][1]} to {rows[1][1]}, "
      f"whole fixture query-result calls {rows[0][2]} to {rows[1][2]}.")
