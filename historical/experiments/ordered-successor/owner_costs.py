"""Rank exclusive replay-owner stack samples in the measured host delivery intervals."""
import argparse
from bisect import bisect_right
from collections import Counter
import json
import math
from pathlib import Path
import sys

MATCH = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(MATCH))
from match_score import BUNDLE, CAD, sha


def classify(stack):
    # Keep library waits attached to their in-game caller. Subtrees partition the samples.
    for name in ("named_table_prepare", "named_table_install", "bind_resources",
                 "vk_exec_effects_declare", "resource_declare", "prepare_draw_ex",
                 "vk_exec_xfer_front", "vk_exec_op_xfer", "walk", "vk_exec_record"):
        if name in stack:
            i = stack.index(name)
            path = list(reversed(stack[max(0,i-3):i]))
            return name, " / ".join(path) or "(self)"
    return "outside selected scopes", next((n for n in stack if ".dll!" not in n.lower()), stack[0])


def summarize(folder):
    r = json.loads((folder/"run.json").read_bytes())
    exe = Path(r["exe"])
    if not r["timing_scored"] or r["exe_sha256"] != sha(exe):
        raise ValueError("Incomplete run or mismatched executable")
    metrics = r["metrics"]
    app, host, _ = BUNDLE["read_capture"](folder/"cadence.bin.gz")
    _, streams = CAD["score"]([row[:12] for row in app], host,
                               metrics["first_present"], metrics["last_present"])
    intervals = streams[2]
    if len(intervals) != metrics["fps_distributions"]["successful_host_call"]["frames"]:
        raise ValueError("Unmatched host delivery count")
    points, label, _ = BUNDLE["point_rows"](folder/"replay.profile.gz", exe)
    ends = [end for start,end,frame in intervals]
    if any(end <= start or (i and start < ends[i-1]) for i,(start,end,_) in enumerate(intervals)):
        raise ValueError("Overlapping or unordered delivery intervals")
    slow = sorted(range(len(intervals)), key=lambda i: ends[i]-intervals[i][0], reverse=True)
    result = {}
    assigned = []
    for stamp, _, _, pcs in points:
        i = bisect_right(ends, stamp)
        if i < len(intervals) and intervals[i][0] <= stamp and pcs:
            scope, child = classify(tuple(label(pc) for pc in pcs))
            assigned.append((i,scope,child))
    if not assigned:
        raise ValueError("No replay-owner samples within the route delivery intervals")
    for name, selected in (("all", slow), ("slowest_5pct", slow[:math.ceil(len(slow)*.05)]),
                           ("slowest_1pct", slow[:math.ceil(len(slow)*.01)])):
        selected = set(selected)
        counts, children = Counter(), Counter()
        for i,scope,child in assigned:
            if i in selected:
                counts[scope] += 1
                children[(scope,child)] += 1
        result[name] = dict(deliveries=len(selected), sampled_owner_points=counts.total(),
            wall_ms=round(sum(ends[i]-intervals[i][0] for i in selected)/1e6,2),
            scopes=dict(counts.most_common()), top_subtrees=[dict(scope=k,call=c,samples=n)
                for (k,c),n in children.most_common(12)])
    return dict(scene=r["scene"],exe=r["exe_sha256"],semantics="Exclusive replay-owner residence samples, including waits. Slow intervals are selected by actual host returns. Small tails have limited sample coverage.", windows=result)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    args=parser.parse_args()
    data = summarize(args.run)
    (args.run/"owner-costs.json").write_text(json.dumps(data,indent=2))
    for k,w in data["windows"].items():
        print(k,w["deliveries"],w["sampled_owner_points"],w["top_subtrees"][:3])
