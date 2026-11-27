"""Compare the real result-page observer to its parent for changing native mappings."""
import ctypes
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[1]
sys.path.insert(0, str(MATCH / "address-index/tests"))
from check_selection import MANIFEST, generated


def section(source):
    return source[source.index("typedef struct {\n    uint64_t lo, hi, mapping, protection;"):
                  source.index("// A result recorded against an old mapping")]


if __name__ == "__main__":
    candidate = section((HERE.parent / "source/runtime/memory.c").read_text())
    parent = section((MATCH / "writer-growth/source/runtime/memory.c").read_text())
    for name in ("CpuResultWritableRun", "cpu_result_writable", "cpu_result_native_writable"):
        parent = parent.replace(name, "reference_" + name)
    compiler = Path(json.loads(MANIFEST.read_bytes())["compile"]["vk_exec.c"][0])
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    env = dict(os.environ, PATH=str(compiler.parent) + os.pathsep + os.environ["PATH"])
    with tempfile.TemporaryDirectory(dir=HERE) as work:
        tmp = Path(work)
        generated(tmp / "observer.h", parent + "\n" + candidate)
        exe = tmp / "test.exe"
        subprocess.run([str(compiler), "-O2", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=undefined", "-fsanitize-trap=all", "-I", str(tmp),
                        str(HERE / "result_pages.c"), "-o", str(exe)], env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True)
