"""Read the three matched Field captures. No game launch."""
import gzip
import json
import math
from pathlib import Path
import re
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from match_stutter import inspect_stutter
from aggregate_match import path_samples, shape

RUNS = HERE.parent / "runs"
PATTERN = re.compile(r"reuse totals frame=(\d+) address_callbacks=(\d+) address_reused=(\d+) "
                     r"source_reads=(\d+) source_leases_reused=(\d+)")


def summarize(folder):
    receipt = json.loads((folder / "run.json").read_bytes())
    metrics = receipt["metrics"]
    with gzip.open(folder / "game.log.gz", "rt", errors="replace") as handle:
        log = handle.read()
    frames = metrics["first_present"], metrics["last_present"]
    stutter = inspect_stutter(receipt["scene"], "nx", folder, log, metrics)
    route = shape(path_samples("nx",folder,log,metrics))
    work = metrics["diagnostics"]["work_total_exclusive_ns"]
    delivered = metrics["fps_distributions"]["successful_host_call"]
    result = dict(exe=receipt["exe_sha256"], save=receipt["save_sha256"], route=receipt["route_sha256"],
                  frames=frames, route_seconds=metrics["route_wall_ns"] / 1e9,
                  delivered=delivered, application=metrics["fps_distributions"]["application"],
                  stutter={k: stutter[k] for k in ("state","observed_count","slow_intervals","slow_intervals_with_joined_diagnostics")},
                  extents=metrics["diagnostics"]["observed_scene_gbuffer_candidates"],
                  position=receipt["position_review"], path=route, foreground=bool(receipt["verified_foreground"]),
                  competing=receipt["overlapping_processes"], fixtures=receipt["protected_fixtures_verified_after"],
                  settings_unchanged=receipt["personal_profiles_and_settings_unchanged"],
                  work_per_delivery={k: work[k] / delivered["frames"] / (1e6 if k.endswith("_ns") else 1)
                                     for k in ("dirty_address","all_prepared_cells","material_lookups","named_plan_ns",
                                               "named_install_ns","draw_prepare_excluding_named_ns","declare_ns")})
    totals = [tuple(map(int, m.groups())) for m in PATTERN.finditer(log) if frames[0] <= int(m[1]) <= frames[1]]
    if totals:
        assert len(totals) >= 2 and all(all(x <= y for x, y in zip(a,b)) for a,b in zip(totals,totals[1:]))
        result["reuse"] = dict(zip(("address_callbacks","address_reused","source_reads","source_leases_reused"),
                                   (y-x for x,y in zip(totals[0][1:],totals[-1][1:]))))
        result["reuse"]["frames"] = [totals[0][0],totals[-1][0]]
    return result


if __name__ == "__main__":
    captures = {k: next(RUNS.glob("diagnostic-replay-prebuild-" + label + "-01/nx-field"))
                for k,label in (("parent","2430819e2e"),("prior_probe","binding-1f83e7470d"),
                                ("candidate","texture-b04bcb81db"))}
    results = {k:summarize(folder) for k,folder in captures.items()}
    assert all((r["save"],r["route"]) == (results["parent"]["save"],results["parent"]["route"])
               for r in results.values())
    assert "reuse" in results["candidate"]
    a, b = (results[k]["path"] for k in ("parent","candidate"))
    separation = max(math.dist(x,y) for x,y in zip(a["waypoints"],b["waypoints"]))
    envelope = a["largest_checkpoint_spacing_m"] + b["largest_checkpoint_spacing_m"] + .1 * math.sqrt(3)
    results["candidate"]["path_comparison"] = dict(max_separation_m=separation, sampling_envelope_m=envelope,
        consistent=separation <= envelope and abs(a["path_length_m"]-b["path_length_m"]) <= 2*envelope)
    for row in results.values():
        del row["path"]["waypoints"]
    (captures["candidate"] / "reuse-comparison.json").write_text(json.dumps(results,indent=2))
    for key, row in results.items():
        print(key, json.dumps({k:row[k] for k in ("delivered","stutter","work_per_delivery","extents")}))
    print(results["candidate"]["reuse"], results["candidate"]["position"])
