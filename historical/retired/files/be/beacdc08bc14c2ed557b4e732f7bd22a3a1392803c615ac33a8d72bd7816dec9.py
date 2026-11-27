"""Compare recorded work and cohort reach for the two full protected routes."""
import argparse
import gzip
import json
from pathlib import Path
import re

from score_target import STOCK, run as receipt


COHORT = re.compile(r"native texture cohorts frame=(\d+) proofs=(\d+) retained_rows=(\d+) rejected_rows=(\d+) released=(\d+)")
WORK = ("named_plan_ns", "named_install_ns", "draw_prepare_excluding_named_ns", "declare_ns",
        "all_prepared_cells", "material_lookups", "descriptor_log_writes", "indirect_admitted", "indirect_ready")


def compare(stage, scene):
    directory, trial, basics = receipt(stage, scene)
    _, control, _ = receipt(STOCK, scene)
    before, after = (item["receipt"]["work_total_exclusive_ns"] for item in (control,trial))
    comparison = json.loads((directory / "fourfold-comparison.json").read_bytes())
    first, last = (trial["cadence"][key] for key in ("first_present","last_present"))
    with gzip.open(directory / "game.log.gz","rt",encoding="utf-8",errors="replace") as source:
        observations = [tuple(map(int, match.groups())) for line in source if (match := COHORT.search(line))]
    included = [row for row in observations if first <= row[0] <= last]
    counters = (None if len(included)<2 else
        dict(zip(("proofs","retained_rows","rejected_rows","released"),
            (end-begin for begin,end in zip(included[0][1:],included[-1][1:])))))
    work = {key:[before.get(key,0),after.get(key,0)] for key in WORK}
    result = {"scene":scene,"exe_sha256":basics["executable_sha256"],"work":work,
              "route_wall_ns":[control["cadence"]["route_wall_ns"],trial["cadence"]["route_wall_ns"]],
              "cadence_p99":comparison, "cohort_interior_frame_range":None if counters is None else [included[0][0],included[-1][0]],
              "cohort_interior_counts":counters, "cadence_extent_candidates":[
                  item["receipt"].get("observed_scene_gbuffer_candidates") for item in (control,trial)]}
    (directory / "production-work.json").write_text(json.dumps(result, indent=2)+"\n",encoding="utf-8")
    print(scene, "route wall seconds", [round(value/1e9,3) for value in result["route_wall_ns"]])
    print("Scoped stage seconds", {key:[round(value/1e9,3) for value in pair] for key,pair in work.items() if key.endswith("_ns")})
    print("Cohort interior snapshots", result["cohort_interior_frame_range"],counters)


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("stage", type=Path)
    cli.add_argument("--scene", choices=("kokiri","field"), required=True)
    args = cli.parse_args()
    compare(args.stage,args.scene)
