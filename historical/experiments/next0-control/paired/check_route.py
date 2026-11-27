"""Verify that a paired guest-work trace came from the protected Kokiri route."""
import argparse
import json
from pathlib import Path
import sys

CONTROL = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(CONTROL))
import qualify as q


def check(folder, reference):
    run = q.read_json(folder / "run.json")
    baseline = q.read_json(reference / "run.json")
    log = q.read_log(folder)
    reference_log = q.read_log(reference)
    (first, start), (last, end) = q.marker_bounds(log)
    _, _, delivery = q.captures(folder, first, last)
    path = q.recorded_path(folder, log)
    original = q.recorded_path(reference, reference_log)
    route = q.compare_path(path["shape"], original["shape"]) if (
        path["bracketed"] and original["bracketed"]) else {"consistent": False}
    graphics = q.graphics(log, run)
    startup = q.startup(log)
    base_hash = q.PINS[run["arm"]]
    checks = {
        "base": run.get("base_exe_sha256") == baseline["exe_sha256"] == base_hash,
        "inputs": all(run[k] == baseline[k] for k in ("settings_sha256", "route_sha256", "save_sha256")),
        "route": route["consistent"] and abs(start-5) < .2 and abs(end-20) < .2,
        "graphics": all(graphics["checks"].values()) and graphics["driver"] == q.graphics(reference_log,baseline)["driver"],
        "prebuild": startup["completed_without_failed_or_outstanding"] and bool((startup["driver_cache_hits"] or [0])[0]),
        "delivery": bool(delivery["scores"] and not delivery["failed"]),
        "foreground": run["foreground"] and run.get("exit_code") == 0 and not run.get("error"),
        "protected_files": run["personal_files_unchanged"] and run["saves_verified"],
        "timing_window_clear": not any(delivery["qpc_ns"][0] <= t <= delivery["qpc_ns"][1]
                                       for t, _ in run["competitors"]),
    }
    return {"checks": checks, "visual_review": "separate entry and movement images",
            "original_frame_window": [first,last], "world_seconds": [start,end],
            "path": route, "delivered": delivery["scores"], "missing_host_returns": delivery["missing"],
            "instrumented_exe_sha256": run["exe_sha256"], "base_exe_sha256": base_hash,
            "purpose": "Instrumented diagnostic. Route checks do not establish draw or output equivalence."}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("reference", type=Path)
    args = parser.parse_args()
    result = check(args.folder, args.reference)
    (args.folder / "paired-route.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result["checks"]))
    sys.exit(0 if all(result["checks"].values()) else 1)
