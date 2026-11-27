"""Measure named table refresh work in one protected route, restoring the protected stage afterwards."""
from pathlib import Path
import argparse
import json
import os
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import preflight
import run_native_game_aa as runner
import run_game
from correctness_reusable_stage import regular
from reusable_diagnostic_cache import copy_verified

OUT = Path(__file__).resolve().parent


def restore_pinned_executable(candidate):
    stage = runner.STAGE / "ocarina.exe"
    preflight.require(regular(stage, runner.STAGE), "Unexpected shared-stage executable path")
    lock = run_game.take_gpu_lock(runner.STAGE)
    try:
        before = runner.digest(stage)
        if before == preflight.PIN:
            return before
        preflight.require(before == candidate, "Unexpected shared-stage executable; manual inspection needed")
        waiting = runner.STAGE / f"ocarina-restore-{os.getpid()}.tmp"
        preflight.require(regular(waiting, runner.STAGE) and not waiting.exists(), "Unexpected restoration temporary path")
        copy_verified(preflight.BASE / "ocarina.exe", waiting, preflight.PIN)
        waiting.replace(stage)
        preflight.require(runner.digest(stage) == preflight.PIN, "Pinned private stage executable failed restoration")
        return preflight.PIN
    finally:
        run_game.release_gpu_lock(lock)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate_sha256")
    parser.add_argument("timing_scene", choices=["field","kokiri"])
    parser.add_argument("--gpu-output-observer", action="store_true")
    parser.add_argument("--pool-image-domain-observer", action="store_true")
    parser.add_argument("--regular-buffer-decline-trace", action="store_true")
    args = parser.parse_args()
    verified = json.loads((OUT.parent / "verified-build.json").read_text())
    preflight.require(verified["sha256"] == args.candidate_sha256 != preflight.PIN,
                      "The permitted candidate identity differs from the verified candidate")
    working_parent = "2dea1dbe0da3173bdcf58a5355b760e6d81b495abcc35b3e5d631d8eccfe106e"
    parent_path = OUT.parent.with_name("resource-core-hybrid-12f") / "ocarina.exe"
    preflight.require(verified["parent_exe_sha256"] == working_parent and
                      runner.digest(parent_path) == working_parent, "Observer must descend from exact 12f 2dea1dbe")
    preflight.require(runner.digest(OUT.parent / "ocarina.exe") == args.candidate_sha256,
                      "Candidate executable does not match its manifest")
    preflight.require(runner.digest(OUT.parent / "source-overlay.zip") == verified["archive_sha256"],
                      "Candidate source overlay does not match its manifest")
    preflight.require(runner.digest(OUT.parent / "input-manifest.json") == verified["input_manifest_sha256"],
                      "Observer input manifest does not match its receipt")
    readiness = json.loads((OUT / "readiness.json").read_text())
    before = preflight.protected_state()
    preflight.require(before == readiness["protected_state"], "Protected profile or install inputs changed since preflight")
    preflight.require(runner.digest(runner.STAGE / "ocarina.exe") == preflight.PIN, "Protected stage has an unexpected executable")
    run_game.GPU_LOCK = runner.PROJECT / "build/.gpu-run.lock"
    preflight.require(not runner.correctness_competing(), "Another game or build is still active")

    results = {"candidate_executable_sha256": args.candidate_sha256, "routes": {}}
    try:
        for scene in (args.timing_scene,):
            print(f"Starting protected {scene} route", flush=True)
            command = [sys.executable, "-B", str(OUT / "run_native_game_aa.py"), scene,
                       "--no-pipe-prebuild", "--stock-visuals", "--image-producer-trace"]
            if args.gpu_output_observer:
                command.append("--gpu-output-observer")
            if args.pool_image_domain_observer:
                command.append("--pool-image-domain-observer")
            if args.regular_buffer_decline_trace:
                command.append("--regular-buffer-decline-trace")
            result = subprocess.run(command)
            results["routes"][scene] = result.returncode
    finally:
        try:
            results["restored_shared_stage_executable_sha256"] = restore_pinned_executable(args.candidate_sha256)
            results["protected_state_unchanged"] = preflight.protected_state() == before
        finally:
            (OUT / "pair-launch.json").write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    if not results["protected_state_unchanged"] or any(results["routes"].values()):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
