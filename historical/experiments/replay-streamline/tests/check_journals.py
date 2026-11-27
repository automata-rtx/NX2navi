"""Exercise the combined journal reader with actual concurrent registry writes and a freshness index."""
import ctypes
import json
import os
from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[1]
sys.path.insert(0, str(MATCH / "address-index/tests"))
from check_selection import MANIFEST, definition, generated

def main():
    out = HERE / "compiled"
    out.mkdir(exist_ok=True)
    source = HERE.parent / "source/runtime"
    index = MATCH / "address-index/source/runtime"
    base = MATCH / "writer-growth/source/runtime"
    watch = (source / "texture_table_watch.h").read_text()
    prior = (MATCH / "authority-watch/tests/authority_watch.c").read_text()
    stubs = prior[:prior.index("void rt_log(")]
    enums = re.search(r"enum \{\s*TABLE_WATCH_CPU_MAP_LOSS.*?\};", watch, re.S).group()
    check = definition(watch, "texture_table_watch_changes").replace(
        "rc_registry_runtime()", "registry_under_test()").replace(
        "rc_registry_journal_window_begin(", "begin_with_mutation(")
    generated(out / "journal_impl.h", "\n".join([enums, *(definition(watch, name) for name in
        ("texture_table_watch_range", "texture_table_watch_census", "texture_table_watch_report_loss")), check]))
    generated(out / "journal_test.c", stubs + (HERE / "journal_cases.inc").read_text())
    clang = Path(json.loads(MANIFEST.read_bytes())["compile"]["vk_exec.c"][0])
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"], TMP=str(out), TEMP=str(out))
    exe = out / "journal-test.exe"
    subprocess.run([str(clang), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-variable", "-fsanitize=undefined", "-fsanitize-trap=all",
                    "-I", str(source), "-I", str(index), "-I", str(base),
                    str(out / "journal_test.c"), str(index / "fresh_deps.c"), "-o", str(exe)], check=True, env=env)
    subprocess.run([str(exe)], check=True, env=env)

if __name__ == "__main__":
    main()
