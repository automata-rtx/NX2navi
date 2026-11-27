"""Compare complete diagnostic movement intervals without benchmark acceptance."""
import gzip
import json
import math
from pathlib import Path
import re
import statistics
import sys

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tools"))
from frame_capture import read_frames

BASE = Path(__file__).resolve().parent
rows = []
names = sys.argv[1:]
scene = 'field' if '--field' in names else 'kokiri'
names = [name for name in names if name != '--field']
assert names
for name in names:
    p = BASE / name / f"runs/candidate-01-{scene}"
    lines = gzip.open(p / "game.log.gz", "rt", errors="replace").read().splitlines()
    marks = {m[2]: int(m[1]) + 1 for line in lines
             if (m := re.search(r"input: script frame (\d+).*: (movement-start|movement-end)$", line))}
    # A present interval belongs to the segment that was active when that interval began.
    frames = [f for f in read_frames(p / "frames.bin")
              if marks["movement-start"] < f.frame <= marks["movement-end"]]
    times = [f.interval_ns / 1e6 for f in frames]
    ordered = sorted(times)
    def percentile(pct):
        index = (len(ordered) - 1) * pct
        fraction = index % 1
        return ordered[math.floor(index)] * (1 - fraction) + ordered[math.ceil(index)] * fraction
    slow = {}
    for line in lines:
        if m := re.search(r"slow frame (\d+): ([\d.]+) ms; blocked (.*?); replay ([\d.]+)", line):
            slow[int(m[1])] = {"wall_ms": float(m[2]), "replay_ms": float(m[4]),
                **{k + "_ms": float(v) for k, v in re.findall(
                    r"(pipeline|xlate|texture|astc|fence|pacing|drain) ([\d.]+)", m[3])}}
    covered = [slow[f.frame] for f in frames if f.frame in slow]
    rows.append({"name": name, "movement_markers": marks, "frames": len(frames),
        "wall_avg_ms": statistics.mean(times), "average_fps": 1000 / statistics.mean(times),
        "wall_median_ms": statistics.median(times), "wall_max_ms": max(times),
        "p99_ms": percentile(.99), "p1_low_fps": 1000 / percentile(.99),
        "frames_over_100ms": sum(t > 100 for t in times),
        "slow_log_rows": len(covered), "slow_log_covers_all_movement": len(covered) == len(frames),
        "slow_log_rounded_means_only_for_covered_frames": {
            k: statistics.mean(r[k] for r in covered) for k in (covered[0] if covered else {})},
        "runtime_segment_summary": next(s for s in lines if "segment: 'movement-start' frames" in s).split("; ram")[0]})
out = {"descriptive_only_not_matched_scene_AB": True, "runs": rows,
       "timing_limit": "Complete movement present intervals. Same route world-time span, different frame count. "
                       "Slow-log phase means apply only to logged frames; four-frame traces are at different route positions."}
(BASE / names[-1] / f"runs/candidate-01-{scene}/movement-analysis.json").write_text(json.dumps(out, indent=2))
print(json.dumps(out, indent=2))
