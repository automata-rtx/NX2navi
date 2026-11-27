"""Exercise the candidate observation and issue guards with the real material and replay lifetime."""

from pathlib import Path
import os
import re
import subprocess

ROOT = Path(__file__).resolve().parent
BASE = ROOT / "baseline/runtime"
LANE = ROOT / "lane/runtime"
CC = Path(os.environ.get("CC", r"C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe"))


def function(source, name):
    start = re.search(r"^(?:static )?[^\n]*\b" + name + r"\([^;]*?\)\s*\{", source, re.M)
    if not start:
        raise ValueError(name)
    return source[start.start():source.index("\n}", start.end()) + 2]


source = (LANE / "vk_cpu_sample_source.inc").read_text()
draw = (LANE / "vk_cpu_sample_draw.inc").read_text()
reasons = source[source.index("enum { CPU_SAMPLE_BLOCK_BYTES"):source.index("static void cpu_sample_reason")]
extracted = reasons + "\n\n".join(function(source, name) for name in (
    "cpu_sample_shape", "cpu_sample_exact_block", "cpu_sample_attachment_disjoint", "vk_cpu_sample_feedback_disjoint_locked",
    "cpu_sample_range_contains", "cpu_sample_backing",
    "cpu_sample_capture_bytes", "cpu_sample_read_permitted", "cpu_sample_reuse_provider", "cpu_sample_provider",
    "vk_cpu_sample_release_locked", "vk_cpu_sample_recordable_locked",
)) + "\n\n" + function(draw, "cpu_sample_before_draw")

fixture = (ROOT / "cpu_sample_check.c").read_text().replace("/* candidate functions */", extracted)
out = ROOT / "focused"
out.mkdir(exist_ok=True)
compiled = out / "cpu_sample_fixture.c"
compiled.write_text(fixture, encoding="utf-8", newline="\n")
exe = out / "cpu_sample_check.exe"
env = dict(os.environ, PATH=str(CC.parent) + os.pathsep + os.environ.get("PATH", ""))
subprocess.run([str(CC), "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=undefined", "-fsanitize-trap=undefined", "-DRC_REGISTRY_SINGLE_THREADED",
                "-I" + str(LANE), "-I" + str(BASE), str(compiled),
                str(BASE / "resource_core_registry.c"), "-o", str(exe)], check=True, env=env)
subprocess.run([str(exe)], check=True, env=env)
