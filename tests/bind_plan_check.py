"""Build and run synthetic binding-plan tests; no GPU, game data or dependency downloads.

Use CC for the compiler and BIND_PLAN_INCLUDE_DIRS (os.pathsep separated) for locally installed Vulkan/VMA headers.
"""
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
MSYS = Path(r"C:\msys64\ucrt64\bin")


def main():
    env = dict(os.environ)
    cc = env.get("CC") or (str(MSYS / "clang.exe") if (MSYS / "clang.exe").is_file() else shutil.which("clang"))
    if not cc:
        raise SystemExit("bind_plan: clang is required")
    cc_path = Path(shutil.which(cc) or cc).resolve()
    if os.name == "nt":
        env["PATH"] = str(cc_path.parent) + os.pathsep + env.get("PATH", "")
    includes = [Path(p) for p in env.get("BIND_PLAN_INCLUDE_DIRS", "").split(os.pathsep) if p]
    includes += [ROOT / "toolchain/vulkan-headers/include", ROOT / "toolchain/vma",
                 cc_path.parent.parent / "include/vma"]
    if env.get("VULKAN_SDK"):
        includes.append(Path(env["VULKAN_SDK"]) / "Include")
    flags = [arg for p in includes if p.is_dir() for arg in ("-I", str(p))]
    work = ROOT / "build/test/bind_plan"
    work.mkdir(parents=True, exist_ok=True)
    exe = work / ("bind_plan_check.exe" if os.name == "nt" else "bind_plan_check")
    subprocess.check_call([cc, "-std=gnu11", "-O1", "-Wall", "-Wextra", *flags, "-I", str(ROOT / "runtime"),
                           str(ROOT / "tests/bind_plan_check.c"), str(ROOT / "runtime/vk_bind_plan.c"),
                           "-o", str(exe)], env=env)
    subprocess.check_call([str(exe)], env=env)


if __name__ == "__main__":
    main()
