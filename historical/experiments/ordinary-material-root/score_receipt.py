"""Summarize ordinary-material shadow timing over complete movement windows."""
import gzip
import json
from pathlib import Path
import re


OUTER = ("no_receipt", "cut_or_prefix", "indirect_or_kind", "retry_or_feedback", "view_shape")
REASONS = ("scope", "registration", "winner", "lifetime", "bytes", "permission", "schedule", "race",
           "accepted_same_watermark", "accepted_range_only")
ROOT = ("cumulative_admitted", "cumulative_refused", "root_copies", "page_copies", "descriptor_writes",
        "refused_seed", "refused_owner_upload", "refused_root_space", "refused_journal", "refused_full_plan")
ROWS = re.compile(r"resource-core ordinary-material rows frame=(\d+) (.*)$")
GATES = re.compile(r"resource-core ordinary-material gates frame=(\d+) outer(.*?) reason_count/ns(.*?)$")
INDIRECT = re.compile(r"resource-core texture-indirect frame=(\d+) (.*)$")
NUMBERS = re.compile(r"(\w+)=(\d+)")


def delta(rows, first, last):
    start, end = rows[first], rows[last]
    result = {key: end[key] - old for key, old in start.items()}
    if min(result.values()) < 0:
        raise ValueError("Cumulative receipt decreased")
    return result


def score(folder, metrics):
    lo, hi = (metrics[key] for key in ("first_present", "last_present"))
    rows, gates, roots = {}, {}, {}
    with gzip.open(folder / "game.log.gz", "rt", errors="replace") as log:
        for line in log:
            row = ROWS.search(line)
            if record := (row or INDIRECT.search(line)):
                frame = int(record[1])
                if lo < frame <= hi:
                    data = {key: int(value) for key, value in NUMBERS.findall(record[2])}
                    if row:
                        if data.pop("mode") != 2:
                            raise ValueError("Ordinary material use mode ran during the shadow measurement")
                        rows[frame] = data
                    else:
                        roots[frame] = {key: data[key] for key in ROOT}
            elif record := GATES.search(line):
                frame = int(record[1])
                if lo < frame <= hi:
                    data = dict(zip(OUTER, map(int, record[2].split()), strict=True))
                    for reason, pair in zip(REASONS, record[3].split(), strict=True):
                        count, ns = map(int, pair.split("/"))
                        data[reason + "_count"], data[reason + "_ns"] = count, ns
                    gates[frame] = data
    common = sorted(rows.keys() & gates.keys())
    result = {"status": "insufficient_complete_windows", "runtime_mode": "shadow" if rows else "unverified"}
    if len(common) < 2:
        return result
    start, end = common[0], common[-1]
    counts = delta(rows, start, end)
    reasons = delta(gates, start, end)
    result.update(status="projection_disagreement" if counts["mismatches"] else
                  "sampled" if counts["shadow_compared"] else "no_eligible_comparisons",
                  interior_frames=[start, end], counts=counts, reasons=reasons, sample_rate=128)
    root_interior = sorted(frame for frame in roots if start <= frame <= end)
    if len(root_interior) >= 2:
        first, last = root_interior[0], root_interior[-1]
        root = delta(roots, first, last)
        result["actual_indirect"] = dict(interior_frames=[first, last], counts=root,
            per_host_delivery={key: n / (last - first) for key, n in root.items()})
    if result["status"] == "sampled":
        scale = 128 / ((end - start) * 1e6)
        original = counts["original_ns"]
        candidate = counts["accepted_read_ns"]
        rejected = counts["rejected_ns"]
        preflight = counts["preflight_ns"]
        result["estimated_ms_per_host_delivery"] = dict(original_eligible_rows=scale * original,
            candidate_eligible_rows=scale * candidate, rejected_proofs=scale * rejected,
            preflight=scale * preflight, net=scale * (original - candidate - rejected - preflight))
    return result


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    folder = parser.parse_args().folder
    receipt = json.loads((folder / "run.json").read_bytes())
    print(json.dumps(score(folder, receipt["metrics"]), indent=2))
