from pathlib import Path
import subprocess

here = Path(__file__).resolve().parent
stage = here.parent
baseline = stage / "baseline/runtime"
clang = Path.home() / "AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe"
exe = here / "no_fault_check.exe"
subprocess.run([str(clang), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-DRC_REGISTRY_SINGLE_THREADED",
    "-I", str(baseline), "-I", str(stage), str(baseline / "resource_core_registry.c"),
    str(here / "no_fault_check.c"), "-o", str(exe)], check=True)
subprocess.run([str(exe)], check=True)
