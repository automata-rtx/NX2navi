"""Preflight or run the frozen full Field replay diagnostic once."""

import argparse
from hashlib import file_digest
import json
from pathlib import Path
import subprocess
import sys


STAGE = Path(__file__).resolve().parent
BUILD = STAGE.parent
REPO = BUILD.parent
PROJECT = REPO.parents[1]
HARNESS = BUILD / "resource-core-hybrid-combined-on-cadence/gameplay"
ROUTE = PROJECT / "build/benchmark-saves/field-route.txt"
ROUTE_SHA = "c9788c6571f9ec7c157a01b4a3d29d767d662667cea6979eadb5e29892f1e501"
DIAGNOSTIC_SHA = "8448e2b36b679601d3d3c2214841cd486033ac0a1cbb6f1c1705e2147abab4eb"
PARENT_SHA = "f570764f978ea9c2f9b73d18c09ea05792a3e5e0a7c581e545ed81b2e29ff006"
START_COMMIT_MIB = 28089


def sha(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def verify_inputs():
    receipt = json.loads((STAGE / "verified-build.json").read_bytes())
    require(receipt["sha256"] == receipt["exe_sha256"] == DIAGNOSTIC_SHA == sha(STAGE / "ocarina.exe") and
            receipt["parent_exe_sha256"] == PARENT_SHA and receipt["input_manifest_sha256"] == sha(STAGE / "input-manifest.json") and
            receipt["archive_sha256"] == sha(STAGE / "source-overlay.zip"), "diagnostic build artifacts changed")
    require(sha(ROUTE) == ROUTE_SHA, "full Field route changed")
    route = ROUTE.read_text().splitlines()
    require([line for line in route if "MARK " in line] == ["@5000 MARK movement-start", "@70000 MARK movement-end"] and
            route[-1] == "@70000 LSTICK 0 0 100", "full Field movement bounds changed")


def preflight_only():
    sys.path.insert(0, str(HARNESS))
    sys.path.insert(0, str(REPO / "tools/protected_harness"))
    import preflight
    from protected_launch import available_commit_mib

    preflight.main()
    readout = json.loads((HARNESS / "readiness.json").read_bytes())
    headroom = available_commit_mib()
    require(readout["routes"]["field"]["route_sha256"] == ROUTE_SHA, "preflight did not verify the frozen Field route")
    print(f"Diagnostic {DIAGNOSTIC_SHA}, frozen Field route {ROUTE_SHA}.")
    print(f"Current headroom {headroom:,} MiB, protected startup requires {START_COMMIT_MIB:,} MiB.")
    if headroom < START_COMMIT_MIB or not readout["gpu_lease_available"] or readout["current_competing_processes"]:
        print("Launch-time preflight would refuse with the desktop in its current state.")
    print("No executable was staged or launched.")


def run_once():
    run_root = STAGE / "gameplay/basics"
    old = set(run_root.glob("*"))
    subprocess.run([sys.executable, "-B", str(HARNESS / "check_basics.py"), str(STAGE), DIAGNOSTIC_SHA,
                    "--save", "field", "--foreground", "--table-delta", "1", "--full-field", "--field-replay"],
                   cwd=REPO, check=True)
    fresh = set(run_root.glob("field-foreground-table-delta-1-full-replay-attribution*")) - old
    require(len(fresh) == 1, "expected one unambiguous fresh Field run")
    run = fresh.pop()
    result = json.loads((run / "run.json").read_bytes())
    require(result["executable_sha256"] == DIAGNOSTIC_SHA and result["route_sha256"] == ROUTE_SHA and
            result["commit_headroom"]["requested_mib"] == START_COMMIT_MIB, "actual run differs from prepared diagnostics")
    subprocess.run([sys.executable, "-B", str(STAGE / "summarize_field_replay.py"), str(run)],
                   cwd=REPO, check=True)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    mode = cli.add_mutually_exclusive_group(required=True)
    mode.add_argument("--preflight", action="store_true", help="check files, saved-route identity and current memory without launching")
    mode.add_argument("--run", action="store_true", help="run once after explicit foreground authorization")
    args = cli.parse_args()
    verify_inputs()
    if args.preflight:
        preflight_only()
    else:
        run_once()


if __name__ == "__main__":
    main()
