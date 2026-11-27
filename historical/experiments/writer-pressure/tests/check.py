"""Verify the pressure policy against the effective WIP26 source map."""

import json
import os
from pathlib import Path
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[1]
ROOT = MATCH.parents[1]
MANIFEST = ROOT / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"
PARENT_OVERLAY = MATCH / "ordered-successor/objects/overlay.json"
SOURCES = HERE.parent / "source/runtime"


def main():
    args = json.loads(MANIFEST.read_bytes())["compile"]["vk_exec.c"]
    compiler = Path(args[0])
    runtime = Path(args[-1]).parent
    env = {**os.environ, "PATH": str(compiler.parent) + os.pathsep + os.environ["PATH"]}
    overlay = json.loads(PARENT_OVERLAY.read_bytes())
    rows = {row["name"]: row for row in overlay["roots"]}
    for file in SOURCES.iterdir():
        name = (runtime / file.name).as_posix()
        rows[name] = dict(type="file", name=name, **{"external-contents": file.as_posix()})
    with tempfile.TemporaryDirectory(dir=HERE) as temporary:
        build = Path(temporary)
        env.update(TEMP=temporary, TMP=temporary)
        vfs = build / "overlay.json"
        vfs.write_text(json.dumps(dict(overlay, roots=list(rows.values()))))
        standard_flags = ["-std=gnu11", "-O2", "-ivfsoverlay", str(vfs), f"-I{runtime}"]
        syntax = [str(compiler), *standard_flags, "-fsyntax-only", "-w", *(a for a in args if a.startswith("-I"))]
        for unit in ("resource_core_registry.c", "vk_sync.c", "vk_exec.c"):
            subprocess.run([*syntax, str(runtime / unit)], env=env, check=True)
        test = build / "writer-pressure.exe"
        subprocess.run([str(compiler), *standard_flags, "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                        "-fsanitize-trap=all", str(HERE / "writer-pressure.c"), "-o", str(test)], env=env, check=True)
        subprocess.run([str(test)], env=env, check=True)


if __name__ == "__main__":
    main()
