"""Compile the effective WIP24 and replacement source-selection functions together."""
import ctypes
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[4]
lane = root / "build/triforce-match/ordered-draw"
old = root / "build/triforce-match/replay-streamline/source/runtime/vk_cpu_sample_source.inc"
runtime = lane / "source/runtime"

def function(path, name):
    source = path.read_text(encoding="utf-8")
    start = re.search(rf"(?m)^[A-Za-z_][^\n]*\b{re.escape(name)}\([^;{{]*\{{", source)
    assert start, name
    depth = 1
    for index in range(start.end(), len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if not depth:
                return source[start.start() : index + 1]
    raise ValueError(name)

fixture = (Path(__file__).parent / "feedback_packet.c").read_text(encoding="utf-8")
source = runtime / old.name
draw = runtime / "vk_exec_draw.c"
fixture = fixture.replace("/* BASE */", function(old, "cpu_sample_feedback_slot_locked").replace(
    "cpu_sample_feedback_slot_locked(", "base_feedback("))
fixture = fixture.replace("/* SOURCE */", "\n".join(function(source, name) for name in
    ("cpu_sample_attachment_disjoint", "cpu_sample_feedback_current_locked", "cpu_sample_source_selection_locked",
     "cpu_sample_feedback_slot_locked", "vk_cpu_sample_feedback_select_locked", "vk_cpu_sample_feedback_reuse_locked",
     "vk_cpu_sample_feedback_disjoint_locked")))
fixture = fixture.replace("/* PACKET */", "\n".join(function(draw, name) for name in
    ("ordered_feedback_matches", "ordered_feedback_select_locked", "ordered_feedback_reuse_locked",
     "ordered_feedback_begin", "ordered_local_bindings_disjoint")))
select = function(source, "cpu_sample_prepare_slot_locked")
start = select.index("    VkCpuSampleSelection selected =")
stop = select.index("    VkMemSpan span =", start)
fixture = fixture.replace("/* FINAL_SELECTION */", select[start:stop].replace(
    "        reason = CPU_SAMPLE_ADDRESS_ALIAS;\n        goto compatibility;", "        return 0;"))

manifest = json.loads((root / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json")
                      .read_text(encoding="utf-8"))
clang = next(Path(path) for path in manifest["toolchain"] if Path(path).name == "clang.exe")
env = os.environ.copy()
env["PATH"] = str(clang.parent) + os.pathsep + env["PATH"]
if os.name == "nt":
    ctypes.windll.kernel32.SetErrorMode(0x8003)
with tempfile.TemporaryDirectory(dir=lane) as location:
    temp = Path(location)
    source = temp / "feedback_packet.c"
    target = temp / "feedback_packet.exe"
    source.write_text(fixture, encoding="utf-8")
    subprocess.run([str(clang), "-std=gnu17", "-O2", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                    "-fsanitize-trap=undefined", str(source), "-o", str(target)], env=env, check=True)
    subprocess.run([str(target)], env=env, check=True)
