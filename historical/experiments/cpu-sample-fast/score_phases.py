"""Score the sparse direct CPU image phases from complete movement windows."""
from collections import defaultdict
import gzip
import re


PHASES = ("candidate_gate", "source_selection", "acquire", "view", "sampler_and_receipt", "before_issue")
OUTCOMES = ("gate_miss", "gate_hit", "selection_miss", "unready", "retry", "resident", "upload", "restore")
ROW = re.compile(r"CPU direct phases frame=(\d+) tid=(\d+) ns/count (.*?) outcomes (.*?) issue_members/same_source (\d+)/(\d+)$")


def score(folder, metrics):
    lo, hi = (metrics[key] for key in ("first_present", "last_present"))
    groups = defaultdict(dict)
    with gzip.open(folder / "game.log.gz", "rt", errors="replace") as log:
        for line in log:
            if not (row := ROW.search(line.rstrip())):
                continue
            frame, tid = map(int, row.groups()[:2])
            if lo < frame <= hi:
                if frame in groups[tid]:
                    raise ValueError(f"Duplicate CPU image receipt at {frame} for thread {tid}")
                groups[tid][frame] = tuple(int(x) for x in (row[3] + " " + row[4] + " " + row[5] + " " + row[6]).replace("/", " ").split())
    width = 2 * len(PHASES) + len(OUTCOMES) + 2
    totals = [0] * width
    bounds = []
    for rows in groups.values():
        if len(rows) < 2:
            continue
        low, high = min(rows), max(rows)
        bounds.append((low, high))
        delta = [b - a for a, b in zip(rows[low], rows[high], strict=True)]
        if len(delta) != width or min(delta) < 0:
            raise ValueError("Invalid cumulative CPU image phase receipt")
        totals = [a + b for a, b in zip(totals, delta, strict=True)]
    if not bounds:
        raise ValueError("No paired direct CPU image phase receipts in the movement window")
    base = 2 * len(PHASES)
    return dict(interior_frame_bounds=bounds, sample_rate=128, phases={
        phase: {"sampled_ns": totals[2 * i], "samples": totals[2 * i + 1]}
        for i, phase in enumerate(PHASES)}, outcomes=dict(zip(OUTCOMES, totals[base:-2], strict=True)),
        sampled_issue_members=totals[-2], repeated_identical_source=totals[-1])
