"""Run the accepted native swapchain pixel probe on the isolated test desktop."""

from hashlib import file_digest
import json
import os
from pathlib import Path
import re
import subprocess
import sys


HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
PROJECT = HERE.parents[3]
sys.path[:0] = [str(HERE), str(PROJECT / "tools")]
from isolated_desktop import launch
from protected_launch import COMMIT_RESERVE_MIB, require_start_commit, wait_with_commit_guard
import run_game


PIN = "8d5af794bcc21546fa9420e57172f14c98c11f27e6423f227bce75e3f47e068a"


def sha(path):
    with path.open("rb") as value:
        return file_digest(value, "sha256").hexdigest()


def main():
    start = require_start_commit(COMMIT_RESERVE_MIB + 2 * 1024)
    stage = BUILD / "resource-core-hybrid-direct-sampled-on-volume"
    exe = stage / "ocarina.exe"
    assert sha(exe) == PIN
    closure = json.loads((stage / "gameplay/resource-path-game-stage.json").read_bytes())
    d3d = Path(closure["stage"])
    for name, expected in closure["file_sha256"].items():
        if re.fullmatch(r"sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll", name):
            assert sha(d3d / name) == expected

    out = HERE / "swapchain-selftest"
    out.mkdir()
    profile = out / "profile"
    profile.mkdir()
    settings = {
        "BACKGROUND_WINDOW": "1", "FULLSCREEN": "0", "INPUT": "none", "ASSUME_FOCUS": "1",
        "WINDOW_SIZE": "3440x1440", "VK_VALIDATION": "1", "PIPE_BINARIES": "0", "PIPE_SYNC": "1",
        "PIPELINE_CACHE": str(out / "pipeline-cache.bin"), "SHADER_CACHE": str(out / "shader-cache"),
    }
    env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}
    env.update({f"NX2NAVI_{name}": value for name, value in settings.items()})
    env["PATH"] = str(d3d) + os.pathsep + env["PATH"]
    args = [str(exe), "--profile", str(profile), "--probe-vkexec"]
    receipt = {"executable_sha256": PIN, "startup_available_commit_mib": start}
    log = out / "probe.log"
    run_game.GPU_LOCK = PROJECT / "build/.gpu-run.lock"
    lock = run_game.take_gpu_lock(out)
    try:
        with log.open("wb") as output:
            with launch(args, cwd=out, env=env, stdout=output, stderr=subprocess.STDOUT) as child:
                receipt["exit_code"] = wait_with_commit_guard(child, 55, receipt)
        receipt["isolation"] = child.test_desktop
    finally:
        run_game.release_gpu_lock(lock)

    lines = log.read_text(encoding="utf-8", errors="replace").splitlines()
    receipt["probe_log_sha256"] = sha(log)
    receipt["present_evidence"] = [line for line in lines if re.search(r"swapchain|presented pixel|present part|captured|validation layer|validation errors", line, re.I)]
    receipt["probe_summaries"] = [line for line in lines if line.startswith("probe-vkexec:")]
    receipt["passed"] = (receipt["exit_code"] == 0 and receipt["isolation"]["window_seen_on_test_desktop"] and
                         not receipt["isolation"]["isolated_desktop_became_input"] and
                         receipt["isolation"]["input_before"] == receipt["isolation"]["input_after"])
    (out / "receipt.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(*receipt["present_evidence"], *receipt["probe_summaries"], sep="\n")
    if not receipt["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
