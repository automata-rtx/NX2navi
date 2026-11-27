"""Summarize authority repairs and frame distributions from archived matches."""

import argparse
from collections import Counter
import gzip
import json
from pathlib import Path
import re
import runpy
import sys


HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
sys.path.insert(0, str(MATCH))
from match_score import BUNDLE

SCORE = runpy.run_path(str(MATCH / "draw-reuse/score_run.py"))
METRICS = ("average_fps", "median_fps", "p5_low_fps", "p1_low_fps", "p0_1_low_fps", "frames")


def read_counters(directory, bounds):
    first, last = bounds
    work = BUNDLE["WORK"][:-2] + BUNDLE["EXTRA"] + BUNDLE["PRECISION"]
    fallback = 12 + work.index("dirty_fallback")
    application, _, _ = BUNDLE["read_capture"](directory / "cadence.bin.gz")
    dirty = {row[0]: row[fallback] for row in application if first < row[0] <= last and row[fallback]}
    flows = {"repair": [], "fallback": []}
    truncated = False
    with gzip.open(directory / "game.log.gz", "rt", encoding="utf-8", errors="replace") as log:
        for line in log:
            kind = ("repair" if "texture table authority repair frame=" in line else
                    "fallback" if "texture table watch fallback frame=" in line else None)
            if not kind:
                continue
            row = {key: int(value, 0) for key, value in re.findall(r"(\w+)=(0x[0-9a-f]+|\d+)", line)}
            truncated |= bool(row["log_capped"])
            if first < row["frame"] <= last:
                flows[kind].append(row)
    reasons = Counter()
    repaired, changes = 0, Counter()
    for row in flows["repair"]:
        repaired += row["repaired"]
        changes.update({key: row[key] for key in ("hard", "soft", "canonical", "unknown", "outside", "nodes")})
        if not row["repaired"]:
            reason = ("incomplete-history" if not row["count"] else
                      "canonical" if row["canonical"] else "unknown" if row["unknown"] else
                      "outside" if row["outside"] else "coarse-watch")
            reasons[reason] += 1
    return {
        "bounds": list(bounds), "blanket_frames": len(dirty), "blanket_nodes": sum(dirty.values()),
        "blanket_reported": len(flows["fallback"]), "repair_reported": len(flows["repair"]),
        "repaired": repaired, "repair_rejections": dict(reasons),
        "blanket_reasons": dict(Counter(hex(row["loss"]) for row in flows["fallback"])),
        "authority_delta_covered": dict(Counter(row["count"] for row in flows["repair"])),
        "changes": dict(changes), "logs_capped": truncated,
    }


def score(base, candidate):
    before, after = (SCORE["summarize"](directory) for directory in (base, candidate))
    pair = SCORE["compare"](before, after, HERE / "build.json")
    output = {"scene": after["scene"], "status": pair["status"], "failures": pair.get("failures")}
    if before["status"] == after["status"] == "measured":
        output["base"] = read_counters(base, before["frames"])
        output["candidate"] = read_counters(candidate, after["frames"])
        output["delivered"] = {metric: [item["delivered"][metric] for item in (before, after)] for metric in METRICS}
        output["per_app_ms"] = {key: [item["work_per_app_frame"][key] for item in (before, after)]
                                for key in SCORE["WORK"] if key.endswith("_ns")}
        output["stutter"] = [item["stutter"] for item in (before, after)]
    return output


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    output = json.dumps(score(args.parent, args.candidate), indent=2) + "\n"
    if args.output:
        args.output.write_text(output, encoding="utf-8")
    else:
        print(output, end="")
