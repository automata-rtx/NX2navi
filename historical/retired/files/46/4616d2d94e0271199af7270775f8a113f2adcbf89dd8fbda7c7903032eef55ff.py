"""Preserve bounded ownership22 evidence without changing runtime or acceptance."""
from collections import Counter
import gzip
import json
from pathlib import Path
import re

run = Path(__file__).resolve().parent / "runs/candidate-01-kokiri"
a = json.loads((run / "work-analysis.json").read_text())
owner = [u for u in a["units"] if u["role"] in ("owner-serial", "owner-help")
         and u["begin"] >= 0 and u["end"] <= a["window_ms"]]
regions = Counter()
for u in owner:
    regions.update({k: v["exclusive_ns"] for k, v in u["regions"].items()})
selected = []
for u in a["units"]:
    if u["id"] in (20, 27, 38, 51, 58, 90, 100, 122):
        selected.append({k: u[k] for k in ("id", "role", "tid", "group", "replay", "begin", "end", "budget", "regions")})
intervals = []
frame = 0
for line in gzip.open(run / "game.log.gz", "rt", errors="replace"):
    if m := re.search(r"perf: frame (\d+):", line):
        frame = int(m[1])
    if frame in (2220, 2280, 2340, 2400, 2460) and any(k in line for k in (
            "resource-core binding receipts:", "resource-core compatibility use:",
            "resource-core compatibility preparation:", "resource-core compatibility totals:",
            "resource pool receipts:", "interval avg", "gpu idle per frame")):
        intervals.append({"frame": frame, "text": line.strip()})
(run / "binding-intervals.json").write_text(json.dumps(intervals, indent=2))
out = {"meta": a["meta"], "invalid_budgets": a["invalid_budgets"],
       "coverage_errors": a["diagnostic_errors"], "window_ms": a["window_ms"],
       "owner_thread_ids": sorted({u["tid"] for u in owner}),
       "owner_disjoint_wall_ms": sum(u["budget"]["exclusive-wall-ns"] for u in owner) / 1e6,
       "owner_regions_ms": {k: v / 1e6 for k, v in regions.most_common()},
       "selected_units": selected, "gpu_gaps": a["gpu_gaps"][:6],
       "findings": [
           "Largest idle gap: 83.350 to109.973ms; group1152 lastchunk58 ended109.7395, ready29 at109.877.",
           "Helper51 takes13.230ms; entries3.7974, due3.1512, frontier rebuild2.7754, publication-use1.0728, residual1.3715ms.",
           "Owner-thread disjoint time is legitimate to add; concurrent worker wall/CPU must not be added as elapsed time.",
           "Other submit-critical tails90 and122 each contain about9ms residual; existing aggregate and sampled stages do not identify its operation.",
           "Binding counters show mostly empty compatibility receipts, and registry IMAGE-alias refusal; they lack producer physical-image identity.",
           "All emitted budgets validate and reserved==committed; unscoped release calls remain outside measured units.",
           "Movement comparison is descriptive. Capture2280 is a different route position between21 and22."]}
(run / "critical-chain-summary.json").write_text(json.dumps(out, indent=2))
print("owner wall", out["owner_disjoint_wall_ms"], "ms; regions", list(out["owner_regions_ms"].items())[:5])
