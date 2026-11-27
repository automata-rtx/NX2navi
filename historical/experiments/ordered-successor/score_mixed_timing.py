"""Check complete sampled loops and report their mutually exclusive binding costs."""

from collections import Counter
import gzip
import json
from pathlib import Path
import re
import sys


FIELDS = ("attempts", "complete", "refused", "loop_ns", "ubo_ns", "group", "fresh", "no_snapshot",
          "group_ns", "fresh_ns", "no_snapshot_ns")


def tally(lines, lower, upper):
    rows = {}
    for line in lines:
        if not (m := re.search(r"\bmixed binding work frame=(\d+)", line)):
            continue
        frame = int(m[1])
        if not lower <= frame - 60 or frame > upper:
            continue
        values = {name: int(v) for name, v in re.findall(r"(\w+)=(\d+)", line)}
        if frame in rows or not set(FIELDS) <= values.keys():
            raise ValueError(f"Malformed or duplicate mixed binding row at frame {frame}")
        rows[frame] = Counter({name: values[name] for name in FIELDS})
    expected = set(range(((lower + 59) // 60 + 1) * 60, (upper // 60 + 1) * 60, 60))
    if rows.keys() != expected or not rows:
        raise ValueError(f"Missing complete mixed binding windows: {sorted(expected - rows.keys())}")
    total = sum(rows.values(), Counter())
    if total["complete"] <= 0 or total["attempts"] < total["complete"] + total["refused"]:
        raise ValueError("Mixed binding sample counts do not reconcile")
    lookup_ns = total["group_ns"] + total["fresh_ns"] + total["no_snapshot_ns"]
    if not 0 <= lookup_ns <= total["ubo_ns"] <= total["loop_ns"]:
        raise ValueError("Mixed binding scopes overlap or escape the sampled loop")
    return sorted(rows), dict({key: total[key] for key in FIELDS}, other_ubo_ns=total["ubo_ns"] - lookup_ns,
                              other_live_ns=total["loop_ns"] - total["ubo_ns"])


def score(folder):
    receipt = json.loads((folder / "run.json").read_bytes())
    if not receipt["timing_scored"] or receipt["control_environment"].get("NX2NAVI_MIXED_BINDING_TIMING") != "1":
        raise ValueError("Timing or mixed-binding instrument is missing")
    metrics = receipt["metrics"]
    with gzip.open(folder / "game.log.gz", "rt", errors="replace") as log:
        frames, values = tally(log, metrics["first_present"], metrics["last_present"])
    completed = values["complete"]
    count_keys = ("group", "fresh", "no_snapshot")
    successful = values["group"] + values["fresh"]
    return dict(scene=receipt["scene"], complete_windows=frames, totals=values,
                qualified_hit_share=values["group"] / successful if successful else None,
                mean_ns_by_selection={key: values[key + "_ns"] / values[key] if values[key] else None
                                      for key in count_keys},
                mean_ns_per_completed_sample={key: values[key + "_ns"] / completed for key in
                        (*count_keys, "other_ubo", "other_live", "loop")},
                semantics="Every timing bucket is weighted only by observed completed sampled live loops.")


if __name__ == "__main__":
    print(json.dumps([score(Path(p)) for p in sys.argv[1:]], indent=2))
