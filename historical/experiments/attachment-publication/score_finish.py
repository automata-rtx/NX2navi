"""Break down actual WIP26 owner samples under graphics write publication."""

from bisect import bisect_right
from collections import Counter
import json
from pathlib import Path
import sys

MATCH = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(MATCH))
from match_score import BUNDLE, CAD, sha


def summarize(folder):
    receipt = json.loads((folder / "run.json").read_bytes())
    exe = Path(receipt["exe"])
    if not receipt["timing_scored"] or sha(exe) != receipt["exe_sha256"]:
        raise ValueError("Unqualified receipt or wrong executable")
    metrics = receipt["metrics"]
    app, host, _ = BUNDLE["read_capture"](folder / "cadence.bin.gz")
    _, streams = CAD["score"]([row[:12] for row in app], host, metrics["first_present"], metrics["last_present"])
    intervals = streams[2]
    ends = [end for _, end, _ in intervals]
    if len(ends) != metrics["fps_distributions"]["successful_host_call"]["frames"]:
        raise ValueError("Mismatch in successful delivery intervals")
    samples, label, raw = BUNDLE["point_rows"](folder / "replay.profile.gz", exe)
    period_us = int(next(row.split()[1] for row in raw.splitlines() if row.startswith(b"period_us ")))
    owner = 0
    paths, leaves, invocations = Counter(), Counter(), Counter()
    for stamp, _, _, pcs in samples:
        i = bisect_right(ends, stamp)
        if not pcs or i == len(ends) or stamp < intervals[i][0]:
            continue
        owner += 1
        stack = tuple(label(pc) for pc in pcs)
        if "finish_storage_writes" not in stack:
            continue
        root = stack.index("finish_storage_writes")
        paths[tuple(reversed(stack[:root]))] += 1
        leaves[stack[0]] += 1
        scopes = stack[:root + 1]
        invocations.update(set(scopes))
    if not paths:
        raise ValueError("No sampled draw write publication")
    def table(counter):
        return [{ "name": " / ".join(key) or "(self)" if isinstance(key, tuple) else key, "samples": count}
                for key, count in counter.most_common()]
    return dict(scene=receipt["scene"], delivered=len(intervals), owner_samples=owner, finish_samples=paths.total(),
                period_us=period_us, observed_sample_ms_per_delivery=round(paths.total()*period_us/1000/len(intervals),3),
                paths=table(paths), leaf=table(leaves), inclusive=table(invocations))


if __name__ == "__main__":
    for path in sys.argv[1:]:
        folder = Path(path)
        result = summarize(folder)
        (folder/"attachment-costs.json").write_text(json.dumps(result, indent=2))
        print(result["scene"], result["finish_samples"], result["owner_samples"], result["delivered"])
        for name in ("paths", "leaf", "inclusive"):
            print(name, result[name][:16])
