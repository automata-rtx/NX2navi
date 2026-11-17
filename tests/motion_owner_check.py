"""Build and run the production ownership walk against synthetic actor, model and equipment slots."""
import os
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[1]
out = root / "build/test/motion-owner"
out.mkdir(parents=True, exist_ok=True)
(out / "layout.h").write_text(
    "#pragma once\nextern uint64_t fixture_main_base;\n#define MOD_MAIN_BASE fixture_main_base\n",
    encoding="utf-8",
)
exe = out / ("motion-owner.exe" if os.name == "nt" else "motion-owner")
subprocess.run([os.environ.get("CC", "clang"), "-std=gnu11", "-O2", "-I", str(out),
                "-I", str(root / "runtime"), str(root / "tests/motion_owner_check.c"), "-o", str(exe)], check=True)
subprocess.run([str(exe)], check=True)
