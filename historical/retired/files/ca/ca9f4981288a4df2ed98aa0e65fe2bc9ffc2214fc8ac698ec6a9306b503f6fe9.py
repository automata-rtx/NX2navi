"""Attribute replay-wall residuals using existing bounded Field records."""
from bisect import bisect_right
from collections import Counter
import csv
import gzip
import json
from pathlib import Path
import runpy


ROOT = Path(__file__).resolve().parents[1]
SCORER = runpy.run_path(str(ROOT / "offline/score_precision.py"))
ROUTE, = (ROOT/"gameplay/basics").glob("field-*-clean-stack")
PREFIXES = ("named_table_prepare","named_table_install","prepare_draw_ex","bind_resources","resource_declare")


def sample_paths(run, exe):
    first,last,_ = SCORER["parse_receipts"](run)
    apps = [r for r in SCORER["read_capture"](run/"cadence.bin.gz")[0] if first <= r[0] <= last]
    intervals = [(a[0], max(1,a[1]-b[1]-sum(a[12:16])),a[2],a[1]-b[1]) for b,a in zip(apps,apps[1:])]
    percentile = SCORER["CAD"]["score_values"]([r[1] for r in intervals])["p99_ns"]
    worst = [r for r in sorted(intervals,key=lambda row:-row[1])[:10]]
    groups = {"all":Counter(),"outside_sampled_scopes":Counter(),"verified_wait_stubs":Counter()}
    details = Counter()
    ids = {r[0] for r in worst}
    ends = [r[1] for r in apps]
    points, label, _ = SCORER["point_rows"](run/"replay-points.txt.gz",exe)
    for clock, suspend, tid, stack in points:
        index = bisect_right(ends,clock)
        if 0 < index < len(apps) and apps[index][0] in ids:
            details["attempts"]+=1
            details["suspend_upper_ns"]+=suspend
            if not stack:
                details["missing"]+=1
                continue
            chain = tuple(map(label,stack))
            groups["all"][chain[0]] += 1
            outside = not any(any(p in name for p in PREFIXES) for name in chain)
            if outside:
                details["outside_attempts"]+=1
                groups["outside_sampled_scopes"][chain[0]]+=1
                if "!" in chain[0] and chain[0].split("!",1)[1].startswith(("NtWait","ZwWait","NtDelay","ZwDelay","NtGdiDdDIWait","NtGdiDdDDIWait")):
                    groups["verified_wait_stubs"][chain[:9]]+=1
                if any("vk_sync_descriptor_prefix" in x for x in chain): details["prefix_sync_outside"]+=1
                if any("vk_sync_exec_wait" in x for x in chain): details["exec_wait_outside"]+=1
                if any("named_table_base_capture_impl" in x for x in chain): details["prefix_capture_outside"]+=1
                if any("mem_backing_project" in x for x in chain): details["memory_backing_outside"]+=1
    return dict(p99_ns=percentile, longest=worst, sample_counts=dict(details),
                leaf={k:v.most_common(18) for k,v in groups.items()})


def prior_chain():
    prior, = (ROOT.parent/"resource-core-hybrid-player-frame-chain/gameplay/basics").glob("field-*/frame-chain-report/intervals.tsv.gz")
    wall = Counter()
    cpu = Counter()
    gpu = Counter()
    rows = 0
    with gzip.open(prior,"rt",encoding="utf-8") as source:
        for row in csv.DictReader(source,delimiter="\t"):
            if row["boundary"] != "application" or not 24_000_000 <= int(row["world_us"]) < 27_000_000:
                continue
            rows+=1
            wall.update(json.loads(row["wall_activity_ns"]))
            gpu.update(json.loads(row["gpu_activity_ns"]))
            counts=json.loads(row["cpu_exclusive_paths_ns"])
            for name,value in counts.items():
                if isinstance(value,dict):
                    cpu.update({f"{name}/{key}":ns for key,ns in value.items()})
                else:
                    cpu[name]+=value
    return dict(rows=rows,wall=wall.most_common(12),cpu=cpu.most_common(25),gpu=gpu.most_common())


def main():
    exact=sample_paths(ROUTE,ROOT/"ocarina.exe")
    old=prior_chain()
    (ROOT/"offline/residual.json").write_text(json.dumps({"exact":exact,"historical_3962_stress":old},indent=2)+"\n",encoding="utf-8")
    print("Exact",exact["sample_counts"],"residual p99",exact["p99_ns"]/1e6)
    for k,v in exact["leaf"].items():
        print(k,v[:8])
    print("Old wall",old["rows"],old["wall"][:8])
    print("Old CPU",old["cpu"][:8])


if __name__ == "__main__":
    main()
