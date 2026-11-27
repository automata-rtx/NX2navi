"""Build and run the bounded capture fixture without opening a Vulkan device."""

import ctypes
import os
from pathlib import Path
import runpy
import subprocess
from tempfile import TemporaryDirectory


HERE = Path(__file__).resolve().parent


def main():
    if os.name == "nt":
        ctypes.windll.kernel32.SetErrorMode(0x8003)
    tools = runpy.run_path(str(HERE.parent / "build_candidate.py"))["TOOLS"]["TOOLS"]
    clang = Path(tools["data_inputs"]()["flags"]["compile"]["vk_exec_draw.c"][0])
    env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"]}
    with TemporaryDirectory(prefix="capture-fixture-", dir=HERE) as folder:
        out = Path(folder)
        env.update(TEMP=str(out), TMP=str(out))
        # The fixture supplies the host clocks and counters used by the real recorder.
        (out / "host.h").write_text("", encoding="utf-8")
        exe = out / "player-cadence-fixture.exe"
        subprocess.run([str(clang), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=undefined", "-fsanitize-trap=all", "-I", str(out), str(HERE / "player_cadence_capture.c"),
                        "-o", str(exe)], env=env, check=True)
        for mode in ("rich", "player"):
            subprocess.run([str(exe), mode, str(out / f"{mode}.bin")], env=env, check=True)
    print("Both native capture modes preserved the app, delivery, and skip records.")


if __name__ == "__main__":
    main()
