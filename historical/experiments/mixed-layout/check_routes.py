"""Run or rescore one warm, matched mixed-layout diagnostic."""
import argparse
from collections import Counter
import gzip
import json
from pathlib import Path
import re
import runpy
from threading import Event, Thread

HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
shared = runpy.run_path(str(MATCH / "submission-fixture/check_routes.py"))
run, verify_runtime, inspect, movement, need = (
    shared[key] for key in ("run", "verify_runtime", "inspect", "movement", "need")
)

def layout_cost(folder, mode, metrics):
    first, last = metrics["first_present"], metrics["last_present"]
    windows = set(range(((first + 59) // 60 + 1) * 60, (last // 60 + 1) * 60, 60))
    keys = ("attempts", "indexed", "complete", "ops", "members", "templates", "sampled", "mixed_samples", "ns")
    totals = Counter()
    seen = set()
    with gzip.open(folder / "game.log.gz", "rt", errors="replace") as log:
        for line in log:
            if "mixed layout frame=" not in line:
                continue
            row = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", line)}
            frame = row["frame"]
            if frame not in windows:
                continue
            need(frame not in seen and set(keys) <= row.keys(), "Invalid mixed-layout row")
            need(row["indexed"] == (row["attempts"] if mode == "on" else 0), "Wrong draw path")
            need(row["mixed_samples"] <= row["sampled"] <= row["complete"] <= row["attempts"], "Invalid sampling")
            seen.add(frame)
            totals.update({k: row[k] for k in keys})
    return dict(reported_windows=len(seen), full_route_windows=len(windows), **{k: totals[k] for k in keys})


def check(scene, mode, record):
    exe = verify_runtime("nx", mixed_layout=True)
    build = json.loads((HERE / "build.json").read_bytes())
    reference = inspect(shared["RUNS"] / shared["PARENT"] / f"nx-{scene}")
    need(reference["status"] == "measured" and reference["exe"] == shared["WIP27"], "Invalid reference")
    for attempt in range(1, 9):
        label = f"diagnostic-replay-prebuild-mixed-layout-{build['sha256'][:10]}-{mode}-{attempt:02d}"
        folder = shared["RUNS"] / label / f"nx-{scene}"
        exclusion = folder / "excluded.txt"
        if exclusion.exists():
            continue
        if not folder.exists():
            need(record, "No captured arm available")
            stop = Event()
            watcher = Thread(target=shared["watch_attempt"], args=(folder, exe, stop), daemon=True)
            watcher.start()
            try:
                run(scene, "nx", label, field_prebuild=True, finish_prebuild=True,
                    player_cadence="rich", mixed_layout=mode)
            finally:
                stop.set()
                watcher.join()
        result = inspect(folder)
        status = result["status"]
        if status == shared["COMPILE_HITCH"] or status.startswith("unresolved_compile"):
            need(record, status)
            with exclusion.open("x", encoding="utf-8") as out:
                print(status, file=out)
            continue
        need(status == "measured" and result["exe"] == build["sha256"], str(result))
        data = json.loads((folder / "run.json").read_bytes())
        need(data["control_environment"]["NX2NAVI_MIXED_LAYOUT"] == ("1" if mode == "on" else "0"),
             "Mixed layout selector differs")
        matched = movement(reference, result)
        need(matched["matched"], str(matched))
        need(all((folder / shot).exists() for shot in shared["SHOTS"]), "Route screenshots missing")
        scores = result["distributions"]["successful_host_call"]
        metrics = data["metrics"]
        timings = metrics["diagnostics"]["work_total_exclusive_ns"]
        delivered = metrics["successful_calls"]
        summary = dict(build=build["sha256"], scene=scene, mode=mode, cache=result["cache"], delivered=delivered,
            fps={k: round(scores[k], 2) for k in ("average_fps", "median_fps", "p5_low_fps", "p1_low_fps")},
            ms_per_delivery={k.removesuffix("_ns"): round(timings[k] / (1e6 * delivered), 3) for k in
              ("draw_prepare_excluding_named_ns", "named_plan_ns", "named_install_ns", "declare_ns")},
            layout=layout_cost(folder, mode, metrics), path_separation_m=round(matched["max_separation_m"], 2),
            files=shared["hashes"](folder, shared["ARCHIVES"] + shared["SHOTS"]))
        target = folder / "mixed-layout-receipt.json"
        if target.exists():
            need(summary == json.loads(target.read_bytes()), "Existing evidence differs")
        else:
            shared["write_new"](target, summary)
        print(folder, summary["fps"], summary["ms_per_delivery"], "cache", result["cache"], flush=True)
        return
    raise ValueError("Repeated compile hitches")


if __name__ == "__main__":
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument("--scene", choices=("field", "kokiri"), required=True)
    args.add_argument("--mode", choices=("off", "on"), required=True)
    args.add_argument("--record", action="store_true")
    options = args.parse_args()
    check(options.scene, options.mode, options.record)
