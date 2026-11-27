"""Turn the sampled clean-table observations into an explicitly bounded decision."""

from collections import Counter
import gzip
import json
from pathlib import Path
import re
import sys


def summarize(rows, wall_ns):
    total = Counter()
    for row in rows:
        total.update({key: value for key, value in row.items() if key != "start"})
    proved = total["clean_proved"]
    unproved = total["clean_unproved"]
    dirty = total["dirty"]
    inspected = proved + unproved + dirty
    assert total["full_prefix"] == sum(total[key] for key in (
        "shape", "moved_projection", "position", "journal_loss", "same_cut", "journal_cut")), total
    ceiling = (16 * proved * total["proved_sample_ns"] / total["proved_samples"]
               if total["proved_samples"] else 0)
    adjacent = 16 * total["adjacent_empty_ns"]
    return {
        "sampled_counts": dict(total),
        "inspected_cells": inspected,
        "original_cut_proved_cell_share_percent": round(100 * proved / inspected, 2) if inspected else None,
        "shadow_clean_without_proof_share_percent": round(100 * unproved / inspected, 2) if inspected else None,
        "shadow_setup_ms_measured": round(total["setup_ns"] / 1e6, 3),
        "already_proved_copy_cost_upper_estimate_ms": round(ceiling / 1e6, 1),
        "adjacent_empty_plan_upper_estimate_ms": round(adjacent / 1e6, 1),
        "sum_of_upper_estimates_percent_of_route_wall": round(100 * (ceiling + adjacent) / wall_ns, 2),
    }


def main(root):
    run = json.loads((root / "run.json").read_bytes())
    basics = json.loads((root / "basics.json").read_bytes())
    assert basics["passed"] and run["compressed_log_verified"] and run["settings"]["TEXTURE_TABLE_REUSE_CENSUS"] == "1"
    rows, wall = [], {}
    with gzip.open(root / "game.log.gz", "rt", encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if "replay table reuse: " in line:
                rows.append({key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)})
            elif "replay route: " in line:
                row = dict(re.findall(r"(\w+)=(\d+)", line))
                wall[int(row["start"])] = int(row["wall_ns"])
    assert [row["start"] for row in rows] == list(wall) == [5, 10, 15]
    summary = {
        "executable_sha256": run["executable_sha256"],
        "scope": "Ordered operation samples in the 5–20 guest-second movement windows",
        "full": summarize(rows, sum(wall.values())),
        "windows": {str(row["start"]): summarize([row], wall[row["start"]]) for row in rows},
        "interpretation": [
            "A clean observed cell without original-cut proof remains ineligible for historical reuse.",
            "Proved cells already skip material resolution. Their observed sample cost estimates a ceiling for removing preparation/copy only.",
            "An adjacent empty plan is a census prerequisite, not proof that sampler state or a sealed destination set can be reused.",
            "The shadow mark mask conservatively includes pending cells. Eligible-prefix cell counts are conditioned on same projection/shape and forward same-scene position, with retained or complete registration journal.",
            "Times use the nominal 1/16 operation sample and 1/128 rotating cell timing where applicable; rare long samples cannot bound the complete route.",
        ],
    }
    path = root / "table-reuse-census.json"
    path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(path)
    print(json.dumps(summary["full"], indent=2))


if __name__ == "__main__":
    main(Path(sys.argv[1]))
