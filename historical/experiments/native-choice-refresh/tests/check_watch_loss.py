"""Compare the original and instrumented watch against the same event stream."""

import ctypes
import os
from pathlib import Path
import re
import runpy
import subprocess
import sys


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[1]
sys.path.insert(0, str(MATCH / "address-index/tests"))
from check_selection import definition, generated


def main():
    lane = HERE.parent
    tools = runpy.run_path(str(lane / "build_candidate.py"))["TOOLS"]
    clang = Path(tools["data_inputs"]()["flags"]["compile"]["vk_exec_draw.c"][0])
    original = (MATCH / "address-index/source/runtime/texture_table_watch.h").read_text()
    inputs = lane / "source/runtime"
    header = (inputs / "resource_core_registry.h").read_text()
    registry = (inputs / "resource_core_registry.c").read_text()
    watch = (inputs / "texture_table_watch.h").read_text()
    out = HERE / "compiled"
    out.mkdir(exist_ok=True)
    schedule_codes = re.search(r"enum \{\s*RC_REGISTRY_SCHEDULE_LOST_HISTORY.*?\};", header, re.S).group()
    watch_codes = re.search(r"enum \{\s*TABLE_WATCH_CPU_MAP_LOSS.*?\};", watch, re.S).group()
    generated(out / "watch_loss_impl.h", "\n".join((
        schedule_codes, watch_codes,
        definition(registry, "rc_registry_schedule_changes_with_loss"),
        definition(registry, "rc_registry_schedule_changes"),
        definition(original, "texture_table_watch_changes").replace("texture_table_watch_changes", "base_watch", 1),
        definition(watch, "texture_table_watch_report_loss"),
        definition(watch, "texture_table_watch_changes"),
    )))
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"],
           "TEMP": str(out), "TMP": str(out)}
    exe = out / "watch_loss.exe"
    subprocess.run([str(clang), "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                    "-fsanitize=undefined", "-fsanitize-trap=all", "-I", str(out),
                    str(HERE / "watch_loss.c"), "-o", str(exe)], check=True, env=env)
    subprocess.run([str(exe)], check=True, env=env)


if __name__ == "__main__":
    main()
