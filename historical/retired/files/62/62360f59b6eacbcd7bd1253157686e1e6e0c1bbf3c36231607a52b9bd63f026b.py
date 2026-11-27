"""Compare archived 3ed and retained-heap route scores for the same protected inputs."""
import argparse
from collections import Counter
import csv
import gzip
import json
from pathlib import Path
import re
from statistics import median


ROOT = Path(__file__).resolve().parents[1]
PARENT = ROOT.parent / "resource-core-hybrid-player-clean-delta"


def load(stage, route):
    path = stage / f"gameplay/basics/{route}-foreground-table-delta-1-full-cadence-clean-stack"
    with gzip.open(path / "clean-cadence-summary.json.gz", "rt", encoding="utf-8") as source:
        obj = json.load(source)
    with gzip.open(path / "cadence-intervals.tsv.gz", "rt", encoding="utf-8") as source:
        rows = [row for row in csv.DictReader(source, delimiter="\t") if row["stream"] == "app"]
    return obj, path, rows


def windows(info, stream):
    start, stop = info["first_present"], info["last_present"]
    keys = Counter()
    count = 0
    prior = None
    for line in info["observer_windows"]:
        if not line.startswith(stream):
            continue
        row = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", line)}
        end = row.pop("frame")
        begin, prior = prior, end
        if begin is None or not start <= begin < end <= stop:
            continue
        keys.update(row)
        count += 1
    return dict(windows=count, **keys)


def stress(rows):
    tail = sorted(((int(x["duration_ns"])/1e6, int(x["app_frame"]), int(x["world_us"])/1e6)
                   for x in rows if 24_000_000 <= int(x["world_us"]) < 27_000_000), reverse=True)
    return dict(max_ms=[list(row) for row in tail[:4]], samples=len(tail))


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("route", choices=("kokiri","field"))
    cli.add_argument("--parent",type=Path,default=PARENT)
    args = cli.parse_args()
    name = args.route
    parent, _, p_rows = load(args.parent,name)
    trial, path, t_rows = load(ROOT,name)
    a, b = parent["receipt"], trial["receipt"]
    for key in ("route_sha256","saved_inputs","startup_warmth","swapchain"):
        if a[key] != b[key]:
            raise ValueError(f"{key} differs from the published parent")
    prefs = ("AA","RENDER_SCALE","GAME_RES","VK_PRESENT","FULLSCREEN","UPSCALER","FPS_LIMIT","FRAMEGEN",
             "WINDOW_SIZE","REPLAY_ASYNC","REPLAY_PIPE","REPLAY_WORKERS","TAA","DLAA","DYN_RES","SHADER_CACHE","TEXTURE_TABLE_DELTA")
    for key in prefs:
        if a["settings"].get(key) != b["settings"].get(key):
            raise ValueError(f"Setting {key} differs")
    p, t = (run["cadence"] for run in (parent,trial))
    proof = {**t, "observer_windows": b["observer_windows"]}
    work_p, work_t = a["work_total_exclusive_ns"], b["work_total_exclusive_ns"]
    boxes = dict(reupload=windows(proof,"[host] resource-core reupload proof"),
                 group=windows(proof,"[host] named-worker reach"),
                 stress_control=stress(p_rows), stress_candidate=stress(t_rows))
    cohort = {}
    for title, rows in (("parent",p_rows),("trial",t_rows)):
        cohort[title] = {str(k): round(median(int(x["duration_ns"])/1e6 for x in rows if int(x["app_frame"])%8==k), 2)
                         for k in range(8)}
    result = dict(parent_sha256=a["executable_sha256"], candidate_sha256=b["executable_sha256"],
                  parent_wall=p["route_wall_ns"], candidate_wall=t["route_wall_ns"], parent_work=work_p,
                  candidate_work=work_t, parent_app=p["application"], candidate_app=t["application"],
                  parent_host=p["successful_host_call"], candidate_host=t["successful_host_call"],
                  candidate_gpu_completed_ns=b["sampled_gpu_completion_ns"], observer=boxes,
                  cohort_app_median_ms=cohort)
    result["alternate"] = {key:value for key,value in work_t.items() if key.startswith("indirect_")}
    result["publication_joins"] = b.get("publication_joins")
    result["observer_pre_route_extent"] = b["observed_matching_color_depth_passes"]
    (path/f"bundle-comparison-from-{a['executable_sha256'][:8]}.json").write_text(json.dumps(result,indent=2)+"\n",encoding="utf-8")
    print(f"{name} wall {p['route_wall_ns']/1e9:.3f} -> {t['route_wall_ns']/1e9:.3f}s; "
          f"whole app 1% low {p['application']['whole']['p1_low_fps']:.3f} -> {t['application']['whole']['p1_low_fps']:.3f}")
    print("Named plan/install and prepared cells", {key: [work_p[key],work_t[key]] for key in
           ("named_plan_ns","named_install_ns","all_prepared_cells","material_lookups")})
    print("Alternate subject/eligible/ready/admitted", result["alternate"])
    print("Baseline and candidate worst rolling 1s / 5s",
          [[round(x["application"][key]["worst"]["p1_low_fps"],3) for key in ("rolling_1s","rolling_5s")] for x in (p,t)])
    print("Observer windows",json.dumps(boxes,separators=(",",":")))
    print("Observer cohorts median ms",cohort)


if __name__ == "__main__":
    main()
