"""Differential of the effective WIP23 live and retained UBO source paths."""

import ctypes
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[4]
MATCH = ROOT / "build/triforce-match"
CANDIDATE = MATCH / "mixed-live/source/runtime"


def function(path, name):
    source = path.read_text(encoding="utf-8")
    start = re.search(rf"(?m)^[a-zA-Z_][^\n]*\b{re.escape(name)}\([^;{{]*\{{", source)
    assert start, name
    depth = 1
    for end in range(start.end(), len(source)):
        if source[end] == "{":
            depth += 1
        elif source[end] == "}":
            depth -= 1
            if depth == 0:
                return source[start.start() : end + 1]
    raise ValueError(name)


fixture = (Path(__file__).parent / "mixed_live.c").read_text(encoding="utf-8")
snapshot = MATCH / "writer-growth/source/runtime/vk_usnap.c"
prior_read = MATCH / "writer-growth/source/runtime/vk_regular_buffer_draw.inc"
draw = MATCH / "replay-suite/source/runtime/vk_exec_draw.c"
for marker, code in [
    ("BASE_LOOKUP", function(snapshot, "vk_usnap_find_lease").replace("vk_usnap_find_lease", "base_find")),
    ("CANDIDATE_LOOKUP", "\n".join(function(CANDIDATE / "vk_usnap.c", name) for name in
        ("hint_contains", "usnap_find_lease", "vk_usnap_find_lease", "vk_usnap_find_lease_hinted"))),
    ("SEARCH", function(snapshot, "first_above").replace("    int lo", "    ++searches;\n    int lo")),
    ("BASE_SUBMIT", function(prior_read, "regular_submit_snapshot").replace("regular_submit_snapshot", "base_submit")),
    ("CANDIDATE_SUBMIT", function(CANDIDATE / prior_read.name, "regular_submit_snapshot")),
    ("BASE_UBO", function(draw, "ubo_info").replace("ubo_info(", "base_ubo_info(")
        .replace("vk_usnap_find_lease(", "base_find(").replace("regular_submit_snapshot(", "base_submit(")),
    ("CANDIDATE_UBO", function(CANDIDATE / draw.name, "ubo_info_with_hint")),
]:
    fixture = fixture.replace(f"/* {marker} */", code)

manifest = json.loads((ROOT / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json")
                      .read_text(encoding="utf-8"))
tool_path = next(Path(path) for path in manifest["toolchain"] if Path(path).name == "clang.exe")
env = os.environ.copy()
env["PATH"] = str(tool_path.parent) + os.pathsep + env["PATH"]
if os.name == "nt":
    ctypes.windll.kernel32.SetErrorMode(0x8003)

with tempfile.TemporaryDirectory(dir=CANDIDATE.parent.parent) as location:
    source = Path(location) / "mixed_live.c"
    target = Path(location) / "mixed_live.exe"
    source.write_text(fixture, encoding="utf-8")
    subprocess.run([str(tool_path), "-std=gnu17", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", "-fsanitize-trap=undefined",
                    str(source), "-o", str(target)], env=env, check=True)
    subprocess.run([str(target)], env=env, check=True)
