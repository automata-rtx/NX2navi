"""Verify the current watch with real registry updates and the freshness index."""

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
    tools = runpy.run_path(str(lane / "build_candidate.py"))["TOOLS"]["TOOLS"]
    clang = Path(tools["data_inputs"]()["flags"]["compile"]["vk_exec_draw.c"][0])
    candidate = lane / "source/runtime"
    original = (MATCH / "native-choice-refresh/source/runtime/texture_table_watch.h").read_text()
    watch = (candidate / "texture_table_watch.h").read_text()
    out = HERE / "compiled"
    out.mkdir(exist_ok=True)
    codes = re.search(r"enum \{\s*TABLE_WATCH_CPU_MAP_LOSS.*?\};", watch, re.S).group()
    base_changes = definition(original, "texture_table_watch_changes")
    def with_fixture_registry(function):
        return function.replace("rc_registry_change_position(", "observe_content_position(").replace(
            "rc_registry_runtime()", "registry_under_test()")

    generated(out / "authority_watch_impl.h", "\n".join((
        codes, definition(watch, "texture_table_watch_range"), definition(watch, "texture_table_watch_census"),
        definition(watch, "texture_table_watch_report_loss"),
        definition(watch, "texture_table_watch_repair_authority").replace(
            "rc_registry_recent_authority_changes(", "observe_authority_history("),
        with_fixture_registry(base_changes.replace("texture_table_watch_changes", "base_watch", 1)),
        with_fixture_registry(definition(watch, "texture_table_watch_changes")),
    )))
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"],
           "TEMP": str(out), "TMP": str(out)}
    index = MATCH / "address-index/source/runtime"
    base = MATCH / "writer-growth/source/runtime"
    common = [str(clang), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O2", "-fsanitize=undefined",
              "-fsanitize-trap=all", "-I", str(out), "-I", str(candidate), "-I", str(index), "-I", str(base)]
    exe = out / "authority-watch.exe"
    subprocess.run([*common, str(HERE / "authority_watch.c"), str(index / "fresh_deps.c"), "-o", str(exe)],
                   check=True, env=env)
    subprocess.run([str(exe)], check=True, env=env)
    suite = out / "registry-suite.exe"
    suite_source = (MATCH / "writer-growth/source/tests/registry-suite.c").read_text()
    generated(out / "registry-suite.c", suite_source.replace('"../runtime/', '"'))
    subprocess.run([*common, str(out / "registry-suite.c"), "-o", str(suite)], check=True, env=env)
    subprocess.run([str(suite)], check=True, env=env)


if __name__ == "__main__":
    main()
