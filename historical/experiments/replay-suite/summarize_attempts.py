"""Keep qualification and causal evidence from a scored batch, including rejected attempts."""
import csv
import json
from pathlib import Path
from statistics import median
import sys

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parent))
from match_score import BUNDLE
from match_skips import held_hitches, skips

scores = json.loads((here/"scores.json").read_bytes())
rows = []
for score in scores:
    folder = here.parent/"runs"/score["attempt"]/("nx-"+score["scene"])
    run = json.loads((folder/"run.json").read_bytes())
    d = json.loads((folder/"replay-diagnostics.json").read_bytes())
    metrics = run["metrics"]
    first,last = metrics["first_present"],metrics["last_present"]
    app,host,_ = BUNDLE["read_capture"](folder/"cadence.bin.gz")
    decisions = skips(BUNDLE["read_bytes"](folder/"cadence.bin.skips.gz"))
    held = held_hitches(host,decisions,first,last)
    w,b = d["worker_reporting_windows"],d["binding_reporting_windows"]
    row = dict(scene=score["scene"], attempt=score["attempt"], qualification=score["status"],
               frames=last-first, pending_draw_holds=d["missed_reasons"].get("pending draws hold",0),
               loading_holds=d["missed_reasons"].get("area loading hold",0), delivery_hitches_with_pending_draws=len(held),
               measured_worker_draws=w.get("worker_draws",0), groups=w.get("runs",0),
               interrupted_groups=w.get("interrupted",0), binding_packets_eligible=b.get("eligible",0),
               binding_packets_reused=b.get("hit",0), sampled_slots_observed=b.get("sampled_slots",0),
               sampled_slots_reused=b.get("sampled_hit",0))
    for key in BUNDLE["CPU"]:
        row[key.replace("_ns","_ms_per_application_frame")] = round(metrics["diagnostics"]["work_total_exclusive_ns"][key]/(last-first)/1e6,3)
    rows.append(row)
with (here/"attempt-diagnostics.csv").open("w",newline="",encoding="utf-8") as file:
    writer=csv.DictWriter(file, fieldnames=list(rows[0]))
    writer.writeheader()
    writer.writerows(rows)
for scene in ("kokiri","field"):
    group=[r for r in rows if r["scene"]==scene]
    if not group:
        continue
    print(scene, "qualified",sum(r["qualification"]=="qualified" for r in group),"/",len(group),
          "pending holds", [r["pending_draw_holds"] for r in group],
          "held hitches", [r["delivery_hitches_with_pending_draws"] for r in group],
          "median cost ms",{k:round(median(r[k] for r in group),2) for k in group[0] if k.endswith("_frame")},
          "packets",sum(r["binding_packets_reused"] for r in group), "/",
          sum(r["binding_packets_eligible"] for r in group),"sampled",
          sum(r["sampled_slots_reused"] for r in group),"/",sum(r["sampled_slots_observed"] for r in group),
          "worker/group/interrupt",*[sum(r[k] for r in group) for k in ("measured_worker_draws","groups","interrupted_groups")])
