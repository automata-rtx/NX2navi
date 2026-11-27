"""Syntax-check the draw preparation units against the measured replay overlay."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess

SUITE = Path(__file__).resolve().parents[1]
PROJECT = SUITE.parents[2]
LANES = PROJECT / ".worktrees/resource-path/build"
VERIFIED = json.loads((SUITE.parent / "replay-candidate/objects/overlay.json").read_bytes())
COMPILE = {}
for lane in ("resource-core-hybrid-player-fourfold-production", "resource-core-hybrid-player-partial-prefix"):
    COMPILE.update(json.loads((LANES / lane / "input-manifest.json").read_bytes())["compile"])


def check(diagnostics):
    roots = VERIFIED["roots"]
    original = Path(roots[0]["name"]).parent.parent
    replacements = {row["name"]: row for row in roots}
    for source in (SUITE / "source/runtime").iterdir():
        if source.is_file():
            name = (original / "runtime" / source.name).as_posix()
            replacements[name] = {"type": "file", "name": name, "external-contents": source.as_posix()}
    overlay = SUITE / "tests/draw-units-overlay.json"
    overlay.write_text(json.dumps({**VERIFIED, "roots": list(replacements.values())}))

    def compile_unit(unit):
        command = list(COMPILE.get(unit, COMPILE["vk_exec_draw.c"]))
        command[-1] = str(original / "runtime" / unit)
        command[command.index("-ivfsoverlay") + 1] = str(overlay)
        for flag in ("-MF", "-MT", "-o"):
            if flag in command:
                i = command.index(flag)
                del command[i:i + 2]
        for flag in ("-MD", "-MMD", "-c"):
            if flag in command:
                command.remove(flag)
        flags = ["-fsyntax-only"]
        if diagnostics:
            flags += ["-DNX2NAVI_REPLAY_WORK=1", "-DNX2NAVI_REPLAY_WORK_DESCRIPTORS=1"]
        env = {**os.environ, "PATH": str(Path(command[0]).parent) + os.pathsep + os.environ["PATH"]}
        result = subprocess.run(command[:-1] + flags + command[-1:], env=env, capture_output=True, text=True)
        print(unit, result.returncode, result.stdout, result.stderr)
        return result.returncode

    with ThreadPoolExecutor(max_workers=3) as pool:
        codes = list(pool.map(compile_unit, ("vk_bind_recipe.c", "vk_exec_draw.c", "vk_texture.c")))
    return any(codes)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--diagnostics", action="store_true")
    raise SystemExit(check(parser.parse_args().diagnostics))
