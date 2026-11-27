"""Check real Vulkan WSI on the isolated desktop with bounded memory and no game boot."""

from hashlib import sha256
import json
import os
from pathlib import Path
import re
import subprocess
import sys


HERE = Path(__file__).resolve().parent
PROJECT = HERE.parents[3]
sys.path[:0] = [str(HERE), str(PROJECT / "tools")]
from isolated_desktop import launch
from protected_launch import CommitPressure, require_start_commit, wait_with_commit_guard
import run_game


PROBE_ALLOWANCE_MIB = 256
# The passive 12-second sample observed at most 108 MiB of decline across 3 seconds.
SMALL_PROBE_RESERVE_MIB = 1024
SMALL_PROBE_POLL_SECONDS = 0.05


def main():
    reserve = SMALL_PROBE_RESERVE_MIB
    required_mib = reserve + PROBE_ALLOWANCE_MIB
    required = require_start_commit(required_mib, reserve_mib=reserve)
    out = HERE / "minimal-wsi-selftest"
    out.mkdir(exist_ok=True)
    source = HERE / "minimal_swapchain.c"
    exe = out / "minimal_swapchain.exe"
    toolchain = Path(os.environ["LOCALAPPDATA"]) / "Programs/2NX2Navi/toolchain/msys64/ucrt64"
    clang = toolchain / "bin/clang.exe"
    env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}
    env["PATH"] = str(toolchain / "bin") + os.pathsep + env["PATH"]
    receipt = {"compile_start_available_mib": required, "required_mib": required_mib,
               "probe_allowance_mib": PROBE_ALLOWANCE_MIB, "reserve_mib": reserve,
               "monitor_interval_seconds": SMALL_PROBE_POLL_SECONDS,
               "source_sha256": sha256(source.read_bytes()).hexdigest(), "passed": False}
    run_game.GPU_LOCK = PROJECT / "build/.gpu-run.lock"
    lock = run_game.take_gpu_lock(out)
    child = None
    try:
        command = [str(clang), "-std=c11", "-Wall", "-Wextra", str(source), "-o", str(exe),
                   "-luser32", "-lpsapi", "-lvulkan-1"]
        receipt["compile"] = {"startup_available_mib": require_start_commit(required_mib, reserve_mib=reserve)}
        compile_log = out / "compile.log"
        with compile_log.open("wb") as output:
            with launch(command, cwd=out, env=env, stdout=output) as compiler:
                receipt["compile"]["exit_code"] = wait_with_commit_guard(
                    compiler, 15, receipt["compile"], reserve_mib=reserve, poll_seconds=SMALL_PROBE_POLL_SECONDS)
        receipt["compile"]["isolated_desktop"] = compiler.test_desktop
        if receipt["compile"]["exit_code"]:
            raise RuntimeError(compile_log.read_text(encoding="utf-8", errors="replace").strip())
        receipt["startup_available_mib"] = require_start_commit(required_mib, reserve_mib=reserve)
        receipt["exe_sha256"] = sha256(exe.read_bytes()).hexdigest()
        log = out / "probe.log"
        with log.open("wb") as output:
            with launch([str(exe)], cwd=out, env=env, stdout=output) as child:
                receipt["exit_code"] = wait_with_commit_guard(
                    child, 15, receipt, reserve_mib=reserve, poll_seconds=SMALL_PROBE_POLL_SECONDS)
    except (CommitPressure, OSError, RuntimeError, subprocess.TimeoutExpired) as error:
        receipt["error"] = str(error)
        raise
    finally:
        run_game.release_gpu_lock(lock)
        if child is not None:
            receipt["isolated_desktop"] = child.test_desktop
        (out / "receipt.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8", newline="\n")
    raw = log.read_text(encoding="utf-8", errors="replace")
    receipt["report"] = raw.strip()
    receipt["log_sha256"] = sha256(log.read_bytes()).hexdigest()
    match = re.search(r"private swapchain: (\d+)x(\d+) Vulkan format=(\d+) present=(-?\d+) exact_pixels=(\d+) peak_commit_bytes=(\d+)", raw)
    if match:
        width, height, fmt, result, pixels, peak = map(int, match.groups())
        receipt.update(width=width, height=height, vulkan_format=fmt, present_result=result,
                       exact_pixels=pixels, peak_commit_bytes=peak)
    isolation = receipt["isolated_desktop"]
    receipt["passed"] = (receipt["exit_code"] == 0 and bool(match) and pixels == width * height and
                         peak <= PROBE_ALLOWANCE_MIB * 1024 * 1024 and isolation["window_seen_on_test_desktop"] and
                         not isolation["isolated_desktop_became_input"] and isolation["desktop_handle_closed"] and
                         isolation["job_handle_closed"] and isolation["job_processes_after_cleanup"] == 0 and
                         isolation["input_before"] == isolation["input_after"])
    (out / "receipt.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(raw.strip())
    if not receipt["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
