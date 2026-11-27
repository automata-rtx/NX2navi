"""Summarize measured draw-segment coverage inside the scripted movement window."""
from collections import Counter, defaultdict
import gzip
import json
from pathlib import Path
import re
import sys

CRITERIA = ("declaration","bindings","targets","aliases","feedback","substitution","pipeline_wait","readonly","queries")


def summarize(folder):
    receipt = json.loads((folder/"run.json").read_bytes())
    if not receipt["timing_scored"] or receipt["control_environment"].get("NX2NAVI_ORDERED_DRAW_PREFLIGHT") != "1":
        raise ValueError("Missing complete segment diagnostic")
    metrics = receipt["metrics"]
    first, last = metrics["first_present"],metrics["last_present"]
    frames, modes, reasons, cuts = {},defaultdict(dict),defaultdict(dict),{}
    with gzip.open(folder/"game.log.gz","rt",errors="replace") as log:
        for line in log:
            m = re.search(r"\bordered draw (frame=|runs frame=|reason frame=|cuts frame=)(\d+)",line)
            if not m: continue
            frame = int(m[2])
            if not first < frame <= last: continue
            row = dict((key,int(value)) for key,value in re.findall(r"(\w+)=(\d+)",line))
            if m[1] == "frame=":
                if frame in frames: raise ValueError("Duplicate frame receipt")
                frames[frame] = row
            elif m[1].startswith("runs"):
                mode = re.search(r"\bmode=([\w-]+)",line)[1]
                if mode in modes[frame]: raise ValueError("Duplicate mode")
                lengths = re.search(r"lengths=([0-9/]+)",line)[1]
                row.update({f"length_bin_{i}":int(n) for i,n in enumerate(lengths.split("/"))})
                modes[frame][mode] = row
            elif m[1].startswith("cuts"):
                cuts[frame] = {}
                for field in ("ops", "counters"):
                    pairs = re.search(rf"\b{field}=([^ ]+)",line)[1]
                    cuts[frame][field] = Counter({int(i):int(n) for i,n in re.findall(r"(\d+):(\d+)",pairs)})
                cuts[frame]["state"] = Counter({k:row[k] for k in ("state_spans","state_ops","state_refused") if k in row})
            else: reasons[frame][CRITERIA[row["criterion"]]] = row
    complete = {f:r for f,r in frames.items() if r["complete"] and not r["capped"]}
    if not complete: raise ValueError("No complete scored frame")
    requested = {f for f in range(first+1,last+1) if f%16 == (((f//16 * 0x9e3779b97f4a7c15) & ((1<<64)-1))>>60)}
    mode_names = set(modes[next(iter(complete))])
    if len(mode_names) != 18 or any(set(modes[f]) != mode_names or f not in cuts for f in complete):
        raise ValueError("Incomplete per-mode evidence")
    totals = {name:Counter() for name in mode_names}
    failures = defaultdict(Counter)
    combined = Counter()
    interruptions = {k:Counter() for k in ("ops","counters","state")}
    for f,row in complete.items():
        combined.update(row)
        for k in interruptions: interruptions[k].update(cuts[f][k])
        for key, data in modes[f].items():
            if data["ns"] > row["direct_ns"] or data["ns"]+data["declare_ns"] > row["owner_ns"]:
                raise ValueError(f"Draw cost exceeds enclosing duration at frame {f}")
            totals[key].update(data)
        for key,data in reasons[f].items(): failures[key].update(data)
    count = len(complete)
    def mean_ms(ns): return round(ns / (1e6 * count),3)
    delivery_ratio = (last-first)/metrics["fps_distributions"]["successful_host_call"]["frames"]
    result = dict(scene=receipt["scene"],frame_bounds=[first,last],sampled=count,expected_samples=len(requested),
        missing=sorted(requested-complete.keys()),unexpected=sorted(complete.keys()-requested),
        owner_ms_per_sampled_app=mean_ms(combined["owner_ns"]),direct_ms_per_sampled_app=mean_ms(combined["direct_ns"]),
        estimated_delivery_factor=delivery_ratio,
        semantics="Sampled existing owner cost. Costs include work any executor would still pay. Modes and refusal reasons overlap.",
        candidate_spans={key:dict(execution_ms_per_sampled_app=mean_ms(row["ns"]),
            declaration_ms_per_sampled_app=mean_ms(row["declare_ns"]),
            gross_ms_per_delivery_estimate=round((row["ns"]+row["declare_ns"])/1e6/count*delivery_ratio,3),
            runs=row["runs"],draws=row["draws"],mixed_draws=row["mixed"],reports=row["reports"],
            state_bridges=row["state"],length_bins=[row[f"length_bin_{i}"] for i in range(7)]) for key,row in sorted(totals.items())},
        interruptions=interruptions,
        failed_criteria={key:dict(count=row["count"],inclusive_ms=mean_ms(row["ns"]),only_failure_ms=mean_ms(row["sole_ns"]))
                         for key,row in sorted(failures.items())})
    (folder/"segment-costs.json").write_text(json.dumps(result,indent=2))
    return result


if __name__ == "__main__":
    for path in sys.argv[1:]:
        r=summarize(Path(path))
        print(r["scene"],r["sampled"],"sampled frames;",r["owner_ms_per_sampled_app"],"ms owner")
        print({key:data["gross_ms_per_delivery_estimate"] for key,data in r["candidate_spans"].items() if "pass-state" in key})
