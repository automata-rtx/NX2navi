"""Summarize the current run's delivery gaps and slowest successful-present intervals."""
from collections import Counter
import json
import math
import gzip
import re
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from match_score import BUNDLE, need
from match_skips import skips


def summarize(app, host, skipped, metrics):
    first, last = metrics["first_present"], metrics["last_present"]
    frames = {row[0]: row for row in app if first <= row[0] <= last}
    delivered = [r for r in host if first <= r[0] <= last and r[2]]
    failed = {r[0] for r in host if first <= r[0] <= last and not r[2]}
    missing = set(metrics["missed_app_ids"])
    need(missing == frames.keys() - {r[0] for r in delivered}, "Presentation join differs from the score")
    need(not (frames.keys() & skipped.keys()) - missing and not (failed & skipped.keys()),
         "Frame both skipped before enqueue and sent to presentation")

    def reason(frame):
        if frame in failed:
            return "unsuccessful host call"
        return skipped.get(frame, ("no recorded disposition", 0))[0]

    fields = BUNDLE["WORK"][:-2] + BUNDLE["EXTRA"] + BUNDLE["PRECISION"]
    cols = {k: 12 + fields.index(k) for k in (*BUNDLE["CPU"], "dirty_frontier_rows", "material_lookups")}
    intervals = sorted(((b[1]-a[1], a[0], b[0]) for a, b in zip(delivered, delivered[1:])), reverse=True)
    need(intervals, "No delivery intervals")
    tail = intervals[:math.ceil(len(intervals) / 100)]
    def describe(entries):
        # Work follows the application frame IDs linked to each delivery, which can lead or lag
        # the presentation thread. Worker timers can overlap and are kept separate from elapsed time.
        sums = Counter()
        missed = Counter()
        for _, left, right in entries:
            for f in range(left + 1, right + 1):
                for key, col in cols.items():
                    sums[key] += frames[f][col]
                if f in missing:
                    missed[reason(f)] += 1
        return dict(intervals=len(entries),
                    mean_elapsed_ms=round(sum(e[0] for e in entries) / len(entries) / 1e6, 3),
                    mean_associated_work_ms={k:round(sums[k] / len(entries) / 1e6, 3) for k in BUNDLE["CPU"]},
                    frontier_rows=sums["dirty_frontier_rows"], material_lookups=sums["material_lookups"],
                    missing=dict(missed))
    return dict(missed_reasons=dict(Counter(map(reason, sorted(missing)))),
                slowest_percent=describe(tail), worst={**describe(tail[:1]), "through_frame":tail[0][2]},
                observed_render_extents=metrics["diagnostics"]["observed_scene_gbuffer_candidates"])


def report(folder, metrics, exe):
    app, host, _ = BUNDLE["read_capture"](folder / "cadence.bin.gz")
    skipped = skips(BUNDLE["read_bytes"](folder / "cadence.bin.skips.gz"))
    result = summarize(app, host, skipped, metrics)
    packet = re.compile(r"prepared draw packets: frame (\d+) stable eligible (\d+) hit (\d+) miss (\d+) bound sets (\d+); "
                        r"sampled slots (\d+) hit (\d+) miss (\d+); CPU registration skips (\d+)")
    names = ("eligible","hit","miss","bound_sets","sampled_slots","sampled_hit","sampled_miss","registration_skips")
    worker, bindings, declaration, peak = Counter(), Counter(), Counter(), {}
    first, last = metrics["first_present"], metrics["last_present"]
    with gzip.open(folder/"game.log.gz", "rt", errors="replace") as log:
        for line in log:
            if any(prefix in line for prefix in ("named recording: frame=", "resource-core texture table work frame=",
                                                 "declaration work frame=")):
                row = {k:int(v) for k,v in re.findall(r"(\w+)=(\d+)", line)}
                frame = row.pop("frame")
                if "worker_draws" in row and first + 60 <= frame <= last:
                    longest = max(worker["largest_segment_ns"], row.pop("largest_segment_ns"))
                    worker.update(row)
                    worker["largest_segment_ns"] = longest
                    worker["reports"] += 1
                if "resolve_ns" in row and first < frame <= last and row["resolve_ns"] > peak.get("resolve_ns",0):
                    peak = {"frame":frame, **row}
                if "state_ops" in row and first + 60 <= frame <= last:
                    declaration.update(row)
                    declaration["reports"] += 1
            elif "prepared draw packets:" in line and (found := packet.search(line)):
                frame, *vals = map(int,found.groups())
                if first + 60 <= frame <= last:
                    bindings.update(dict(zip(names,vals)))
                    bindings["reports"] += 1
    result.update(worker_reporting_windows=dict(worker), binding_reporting_windows=dict(bindings),
                  declaration_reporting_windows=dict(declaration),
                  highest_reported_texture_resolve=peak)
    profile = folder / "replay.profile.gz"
    if profile.exists():
        points, label, _ = BUNDLE["point_rows"](profile, exe)
        scoped = [row for row in app if metrics["first_present"] <= row[0] <= metrics["last_present"]]
        views = BUNDLE["summarize"](scoped, points, label)
        result["owner_stack_samples"] = {
            name: dict(samples=v["attempts"], states=v["states"], top_instructions=v["leaf"][:8],
                       top_callers=v["inclusive"][:8], sampling_suspend_ms=round(v["blocked_suspend_upper_ns"]/1e6, 2))
            for name, v in views.items() if name in ("whole", "slowest_tenth")}
    path = folder / "replay-diagnostics.json"
    temp = path.with_suffix(".tmp")
    temp.write_text(json.dumps(result, indent=2))
    temp.replace(path)
    return result
