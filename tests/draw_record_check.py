"""Build the synthetic draw-record check and validate its output when spirv-val is installed. No GPU/game data."""
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
MSYS = Path(r"C:\msys64\ucrt64\bin")


def main():
    work = ROOT / "build" / "test" / "draw_record"
    work.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    if os.name == "nt" and MSYS.is_dir():
        env["PATH"] = str(MSYS) + os.pathsep + env.get("PATH", "")
    cc = env.get("CC") or (str(MSYS / "clang.exe") if (MSYS / "clang.exe").is_file() else shutil.which("clang"))
    if not cc:
        raise SystemExit("draw_record: clang is required")
    exe = work / ("draw_record_check.exe" if os.name == "nt" else "draw_record_check")
    stages = (work / "synthetic.vert.spv", work / "synthetic.frag.spv")
    subprocess.check_call([cc, "-std=gnu11", "-O1", "-Wall", "-Wextra", "-I", str(ROOT / "runtime"),
                           str(ROOT / "tests" / "draw_record_check.c"), str(ROOT / "runtime" / "vk_draw_record.c"),
                           "-o", str(exe)], env=env)
    subprocess.check_call([str(exe), *(str(spv) for spv in stages)], env=env)
    validator = shutil.which("spirv-val", path=env["PATH"])
    if not validator and env.get("VULKAN_SDK"):
        candidate = Path(env["VULKAN_SDK"]) / "Bin" / "spirv-val.exe"
        if candidate.is_file():
            validator = str(candidate)
    if validator:
        for spv in stages:
            subprocess.check_call([validator, "--target-env", "vulkan1.3", str(spv)], env=env)
        print("draw_record: vertex and fragment spirv-val passed")
    else:
        print("draw_record: spirv-val unavailable; structural/address checks passed")


if __name__ == "__main__":
    main()
