"""Rank exclusive sampled replay stages against measured route wall time."""

from collections import defaultdict
import gzip
import hashlib
import json
from pathlib import Path
import re
import sys


def record(fields):
    return dict(re.findall(r"(\w+)=([\w/]+)", fields))


def estimate(rows):
    totals = defaultdict(float)
    calls = defaultdict(float)
    actual_samples = {}
    for row in rows:
        kind, units, samples = (row.pop(key) for key in ("kind", "units", "samples"))
        units, samples = int(units), int(samples)
        actual_samples[kind] = dict(units=units, samples=samples, operations=int(row.pop("operations")))
        if not samples:
            continue
        weight = units / samples
        for stage, entry in row.items():
            ns, n = map(int, entry.split("/"))
            totals[f"{kind}.{stage}"] += ns * weight
            calls[f"{kind}.{stage}"] += n * weight
    return totals, calls, actual_samples


def ranked(totals, calls, wall):
    return [dict(stage=name, estimated_ms=round(ns / 1e6, 1), wall_percent=round(100 * ns / wall, 2),
                 estimated_calls=round(calls[name]))
            for name, ns in sorted(totals.items(), key=lambda item: item[1], reverse=True)]


def grouped(totals, calls):
    groups, group_calls = defaultdict(float), defaultdict(float)
    for key, ns in totals.items():
        kind, stage = key.split(".", 1)
        if stage.startswith("named_") or stage == "pool":
            label = "named_table_and_pool"
        elif stage in ("bind", "descriptor", "resource"):
            label = f"{kind}_binding_and_resources"
        elif stage in ("lock", "wait", "sync", "submit"):
            label = "measured_lock_wait_and_queue"
        elif stage in ("declare", "retire"):
            label = f"{kind}_command_effects"
        elif stage in ("body", "issue"):
            label = f"{kind}_execution_and_body"
        else:
            label = stage
        groups[label] += ns
        group_calls[label] += calls[key]
    return groups, group_calls


def main(root):
    run = json.loads((root / "run.json").read_bytes())
    check = json.loads((root / "basics.json").read_bytes())
    assert check["passed"] and run["exit_code"] == 0 and run["compressed_log_verified"], root
    assert run["settings"]["REPLAY_ROUTE_ATTRIBUTION"] == "1" and run["settings"]["REPLAY_ASYNC"] == "0"
    windows, window_rows = {}, defaultdict(list)
    log = root / "game.log.gz"
    with gzip.open(log, "rt", encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if "replay route: " in line:
                row = {key: int(value) for key, value in record(line.split("replay route: ", 1)[1]).items()}
                assert row["start"] not in windows
                windows[row["start"]] = row
            elif "replay route stages: " in line:
                row = record(line.split("replay route stages: ", 1)[1])
                window_rows[int(row.pop("start"))].append(row)
    assert list(windows) == list(window_rows) == [5, 10, 15], (list(windows), list(window_rows))

    full, full_calls = defaultdict(float), defaultdict(float)
    per_window = []
    for start, window in windows.items():
        totals, calls, samples = estimate(window_rows[start])
        for stage, ns in totals.items():
            full[stage] += ns
            full_calls[stage] += calls[stage]
        wall, walk = window["wall_ns"], window["walk_ns"]
        assert wall > 0 and walk > 0 and start * 1000000 < window["end_us"] and window["next"] > window["first"]
        groups = ranked(*grouped(totals, calls), wall)
        per_window.append(dict(guest_seconds=[start, window["end"]], presents=[window["first"], window["next"]],
            end_world_us=window["end_us"], wall_ms=round(wall / 1e6, 1), ordered_walk_ms=round(walk / 1e6, 1),
            ordered_ops_estimated_ms=round(sum(totals.values()) / 1e6, 1),
            ordered_walk_unaccounted_ms=round((walk - sum(totals.values())) / 1e6, 1),
            groups=groups, leading_stages=ranked(totals, calls, wall)[:12], samples=samples))

    measured = {key: sum(w[key] for w in windows.values()) for key in
                ("wall_ns", "walk_ns", "setup_ns", "snapshot_ns", "resume_ns", "tail_ns", "submits")}
    wall, walk = measured["wall_ns"], measured["walk_ns"]
    named_groups = ranked(*grouped(full, full_calls), wall)
    replay = sum(measured[key] for key in ("walk_ns", "setup_ns", "snapshot_ns", "resume_ns", "tail_ns"))
    with log.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha256").hexdigest()
    report = {
        "executable_sha256": run["executable_sha256"],
        "route_sha256": run["route_sha256"],
        "game_log_gzip_sha256": digest,
        "measured_route": measured,
        "wall_ms_outside_measured_ordered_replay": round((wall - replay) / 1e6, 1),
        "ordered_walk_unaccounted_ms": round((walk - sum(full.values())) / 1e6, 1),
        "groups_ranked": named_groups,
        "stages_ranked": ranked(full, full_calls, wall),
        "windows": per_window,
        "measurement_notes": [
            "The replay owner samples one in 16 ordered operations; totals are expanded using units/samples by operation kind and window.",
            "Nested stages are exclusive. Stage estimates cover sampled ordered operation bodies, including declared explicit waits. Worker wall/CPU may overlap and worker execution is not charged as owner work.",
            "Unaccounted ordered walk combines unsampled paths outside the operation scopes, including some waits and continuations, and sampling error. Stages are elapsed wall intervals rather than on-CPU time.",
            "Route boundaries are observed at the first replay submission after each world cutoff. The diagnostic and independent stack sampler may shift elapsed performance.",
        ],
    }
    output = root / "replay-wall-attribution.json"
    output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(output)
    print(json.dumps({"measured": measured, "unaccounted_ms": report["ordered_walk_unaccounted_ms"],
                      "top_groups": named_groups[:8]}, indent=2))


if __name__ == "__main__":
    main(Path(sys.argv[1]))
