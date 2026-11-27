"""Measure the binding work covered by existing producer and consumer receipts."""

from collections import Counter
import gzip
import json
from pathlib import Path
import re
import sys


LOGS = {
    "binding": (
        r"prepared local buffers: frame (\d+) graphics (\d+) prepared (\d+) exact (\d+); "
        r"groups (\d+) dirty (\d+) slots (\d+) hits (\d+) sampled ns (\d+)/(\d+)",
        ("graphics", "prepared", "exact", "groups", "dirty", "slots", "hits", "sample_ns", "samples"),
    ),
    "stable": (
        r"prepared draw packets: frame (\d+) stable eligible (\d+) hit (\d+) miss (\d+) bound sets (\d+); "
        r"sampled slots (\d+) hit (\d+) miss (\d+); CPU registration skips (\d+)",
        ("eligible", "hits", "misses", "bound_sets", "sampled_slots", "sampled_hits", "sampled_misses",
         "cpu_registration_skips"),
    ),
    "packets": (
        r"ordered draw packets: frame (\d+) feedback (\d+) targets (\d+)",
        ("feedback", "targets"),
    ),
    "named_recording": (
        r"named recording: frame=(\d+) candidates=(\d+) worker_draws=(\d+) indirect_draws=(\d+) runs=(\d+) "
        r"segments=(\d+) interrupted=(\d+) unavailable=(\d+) no_room=(\d+) worker_ns=(\d+) owner_ns=(\d+) "
        r"join_ns=(\d+) largest_segment_ns=(\d+)",
        ("candidates", "worker_draws", "indirect_draws", "runs", "segments", "interrupted", "unavailable",
         "no_room", "worker_ns", "owner_ns", "join_ns", "largest_segment_ns"),
    ),
}


def read_blocks(lines, lower, upper):
    """Use completed 60-frame reporting blocks within the matched route."""
    rows = {name: {} for name in LOGS}
    for line in lines:
        for name, (pattern, keys) in LOGS.items():
            if not (match := re.search(pattern, line)):
                continue
            frame, *values = map(int, match.groups())
            if lower <= frame - 60 and frame <= upper:
                if frame in rows[name]:
                    raise ValueError(f"Duplicate {name} receipt at frame {frame}")
                rows[name][frame] = dict(zip(keys, values, strict=True))
    return rows


def block_totals(rows):
    totals = Counter()
    for data in rows.values():
        totals.update(data)
    return dict(totals, frame_count=len(rows) * 60)


def score(folder):
    receipt = json.loads((folder / "run.json").read_bytes())
    if not receipt["timing_scored"]:
        raise ValueError("Route timing has not qualified")
    bounds = receipt["metrics"]
    first, last = (bounds[key] for key in ("first_present", "last_present"))
    with gzip.open(folder / "game.log.gz", "rt", errors="replace") as log:
        rows = read_blocks(log, first, last)
    expected = set(range(((first + 59) // 60 + 1) * 60, (last // 60 + 1) * 60, 60))
    for name in ("binding", "stable", "packets"):
        if rows[name].keys() != expected:
            raise ValueError(f"{name} coverage differs from {sorted(expected)}")
    totals = {name: block_totals(blocks) for name, blocks in rows.items()}
    binding, stable = totals["binding"], totals["stable"]
    samples = stable["sampled_slots"]
    candidate = json.loads((folder / "ordered-comparison.json").read_bytes())["candidate"]
    work = candidate["work_per_delivery"]
    return {
        "scene": receipt["scene"],
        "window": [first, last],
        "scoped_blocks": sorted(expected),
        "binding": binding,
        "stable": stable,
        "packets": totals["packets"],
        "named_recording": totals["named_recording"],
        "exact_attempt_share": binding["exact"] / binding["graphics"],
        "prepared_attempt_share": binding["prepared"] / binding["graphics"],
        "sampled_member_reuse_share": stable["sampled_hits"] / samples if samples else None,
        "normal_stage_ms_per_delivery": {name: work[name] for name in
            ("named_plan_ns", "named_install_ns", "draw_prepare_excluding_named_ns", "declare_ns")},
    }


if __name__ == "__main__":
    print(json.dumps([score(Path(p)) for p in sys.argv[1:]], indent=2))
