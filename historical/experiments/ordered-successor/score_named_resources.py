"""Score interior named-table, occlusion-result and named-recording windows."""
import argparse
from collections import Counter
import gzip
import json
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from match_score import BUNDLE

CADENCE_KEYS = BUNDLE["WORK"][:-2] + BUNDLE["EXTRA"] + BUNDLE["PRECISION"]
PHASES = ("open", "watch", "build", "row", "driver", "finish")
COST = ("samples", "rows", "empty", "full", "retry", "indirect", "changed",
        *(phase + "_ns" for phase in PHASES))
RESET = ("discarded_segments", "discarded_slots", "result_segments", "result_slots", "result_calls", "reset_calls")
WORKER = ("candidates", "worker_draws", "indirect_draws", "runs", "segments", "interrupted", "unavailable",
          "no_room", "worker_ns", "owner_ns", "join_ns", "largest_segment_ns")
SCHEDULE = ("serial_tails", "serial_tail_draws")
ADDRESS = ("address_callbacks", "address_reused", "address_events", "address_visits", "shared_choices",
           "address_ns", "serial_refreshed", "serial_without_repair")
WINDOW = 60


def parse_rows(log, tag, fields, bounds, *, scope=None, cumulative=False):
    rows = {}
    for payload in re.findall(re.escape(tag) + r"\s+([^\r\n]+)", log):
        if scope is not None and f"scope={scope} " not in payload:
            continue
        values = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", payload)}
        frame = values.get("frame")
        if frame is None:
            raise ValueError(f"{tag}: missing frame")
        if not bounds[0] < frame < bounds[1]:
            continue
        if set(fields) - values.keys():
            raise ValueError(f"{tag}: incomplete row at {frame}")
        observed = {key: values[key] for key in fields}
        if rows:
            prior = next(reversed(rows))
            if frame // WINDOW <= prior // WINDOW:
                raise ValueError(f"{tag}: duplicate or reversed report at {frame}")
            if cumulative and any(observed[k] < rows[prior][k] for k in fields):
                raise ValueError(f"{tag}: cumulative counter reset at {frame}")
        rows[frame] = observed
    return rows


def read_run(folder):
    result = json.loads((folder / "run.json").read_bytes())
    if not result.get("timing_scored"):
        raise ValueError(f"{folder}: unscored route")
    metrics = result["metrics"]
    bounds = metrics["first_present"], metrics["last_present"]
    path = next((p for p in (folder / "game.log.gz", folder / "game.log") if p.exists()))
    log = gzip.open(path, "rt", errors="replace") if path.suffix == ".gz" else path.open(errors="replace")
    path = next((p for p in (folder / "cadence.bin.gz", folder / "cadence.bin") if p.exists()))
    app, host, _ = BUNDLE["read_capture"](path)
    _, streams = BUNDLE["CAD"]["score"]([row[:12] for row in app], host, *bounds)
    with log:
        return result, bounds, app, streams[2], log.read()


def cadence_span(app, delivery, frames):
    lo, hi = frames
    by_id = {row[0]: row for row in app if lo <= row[0] <= hi}
    if set(by_id) != set(range(lo, hi + 1)):
        raise ValueError(f"Missing cadence rows for {frames}")
    totals = Counter()
    for frame in range(lo + 1, hi + 1):
        totals.update(dict(zip(CADENCE_KEYS, by_id[frame][12:-2], strict=True)))
    delivered = sum(lo < frame <= hi for _, _, frame in delivery)
    world = [by_id[frame][2] for frame in frames]
    if not delivered:
        raise ValueError(f"No delivered intervals for {frames}")
    return {"frame_boundaries": list(frames), "successful_delivery_intervals": delivered,
            "world_us_boundaries": world,
            "plan_ms_per_delivery": totals["named_plan_ns"] / delivered / 1e6,
            "install_ms_per_delivery": totals["named_install_ns"] / delivered / 1e6,
            "plan_calls": totals["named_plan_calls"], "install_calls": totals["named_install_calls"],
            "prepared_cells": totals["all_prepared_cells"], "descriptor_log_writes": totals["descriptor_log_writes"]}


def cumul_delta(rows, frames):
    first, last = frames
    return {key: value - rows[first][key] for key, value in rows[last].items()}


def worker_window(work, schedule):
    frames = sorted(work.keys() | schedule.keys())
    if len(frames) < 2:
        return None
    if any(b // WINDOW - a // WINDOW != 1 for a, b in zip(frames, frames[1:])):
        # Missing lines can represent zero activity, which the legacy recorder does not report explicitly.
        return None
    totals = sum((Counter(work.get(frame, {})) for frame in frames[1:]), Counter())
    totals.update(sum((Counter(schedule.get(frame, {})) for frame in frames[1:]), Counter()))
    totals.pop("largest_segment_ns", None)   # A high-water mark cannot be summed across windows.
    return (frames[0], frames[-1]), dict(totals)


def normalized(totals, deliveries):
    return {key + ("_per_delivery_ms" if key.endswith("_ns") else "_per_delivery"):
            value / deliveries / (1e6 if key.endswith("_ns") else 1) for key, value in totals.items()}


def report(run):
    receipt, bounds, app, delivery, log = run
    tables = {scope: parse_rows(log, "named table cost", COST, bounds, scope=scope, cumulative=True)
              for scope in ("plan", "install")}
    exact = parse_rows(log, "occlusion reset work:", RESET, bounds, cumulative=True)
    addresses = parse_rows(log, "resource-core reuse totals", ADDRESS, bounds, cumulative=True)
    workers = parse_rows(log, "named recording:", WORKER, bounds)
    schedule = parse_rows(log, "named recording schedule:", SCHEDULE, bounds)
    res = {"scene": receipt["scene"], "build": receipt["exe_sha256"],
           "whole_movement": cadence_span(app, delivery, bounds),
           "sampled_named_stages": {"status": "no two common interior reports"},
           "occlusion_reset_exact": {"status": "no two interior reports"},
           "address_watch_exact": {"status": "no two interior reports"},
           "named_recording_intervals": {"status": "no contiguous interior reports"}}
    common = sorted(tables["plan"].keys() & tables["install"].keys())
    if len(common) >= 2:
        frames = common[0], common[-1]
        span = cadence_span(app, delivery, frames)
        stage = {}
        for scope, rows in tables.items():
            totals = cumul_delta(rows, frames)
            samples, calls = totals["samples"], span[scope + "_calls"]
            if not samples or not calls:
                stage[scope] = {"status": "no completed samples in window", "totals": totals}
                continue
            if samples > calls:
                raise ValueError(f"{scope}: more sampled scopes than counted cadence calls")
            observed_ns = sum(totals[p + "_ns"] for p in PHASES)
            exact_ms = span[scope + "_ms_per_delivery"]
            expansion_ms = observed_ns / samples * calls / span["successful_delivery_intervals"] / 1e6
            shares = {p: totals[p + "_ns"] / observed_ns for p in PHASES} if observed_ns else {}
            stage[scope] = {
                "sampled_scope_count": samples, "sampled_rows": totals["rows"],
                "sampled_full": totals["full"], "sampled_empty": totals["empty"], "sampled_retry": totals["retry"],
                "sampled_indirect": totals["indirect"], "sampled_changed": totals["changed"],
                "exact_cadence_calls": calls,
                "sample_ns_by_phase": {p: totals[p + "_ns"] for p in PHASES},
                "sample_time_share_by_phase": shares,
                "sample_share_times_exact_scope_ms_per_delivery": {p: fraction * exact_ms for p, fraction in shares.items()},
                "raw_sample_expansion_over_exact_clock": expansion_ms / exact_ms if exact_ms else None,
            }
        res["sampled_named_stages"] = {"window": span, **stage}
    if len(exact) >= 2:
        frames = next(iter(exact)), next(reversed(exact))
        span, totals = cadence_span(app, delivery, frames), cumul_delta(exact, frames)
        res["occlusion_reset_exact"] = {"window": span, "totals": totals,
            "normalized": normalized(totals, span["successful_delivery_intervals"])}
    if len(addresses) >= 2:
        frames = next(iter(addresses)), next(reversed(addresses))
        span = cadence_span(app, delivery, frames)
        totals = cumul_delta(addresses, frames)
        res["address_watch_exact"] = {"window": span, "totals": totals,
            "normalized": normalized(totals, span["successful_delivery_intervals"]),
            "scope": "source journal and callbacks, possibly including prefix-base visits"}
    if worker := worker_window(workers, schedule):
        frames, totals = worker
        span = cadence_span(app, delivery, frames)
        res["named_recording_intervals"] = {"window": span, "totals": totals,
            "normalized": normalized(totals, span["successful_delivery_intervals"]),
            "interrupted_per_run": totals["interrupted"] / totals["runs"] if totals.get("runs") else None}
    return res


def matching_world_span(run, world):
    _, bounds, app, delivery, _ = run
    within = [row[0] for row in app if bounds[0] <= row[0] <= bounds[1] and world[0] <= row[2] <= world[1]]
    return cadence_span(app, delivery, (within[0], within[-1])) if len(within) >= 2 else None


def compare(base, candidate):
    baseline, current = base[0], candidate[0]
    common = all(baseline.get(k) == current.get(k) for k in ("scene", "route_sha256", "save_sha256", "settings_sha256"))
    rich = all(x.get("control_environment", {}).get("NX2NAVI_ROUTE_CADENCE_WORK") == "1" for x in (baseline, current))
    old, new = report(base), report(candidate)
    comparison = {"status": "route, save, settings or rich cadence differ"}
    if common and rich:
        comparison = {"status": "equivalent exclusive named clocks, separately normalized by delivered intervals",
            "whole_movement_delta_ms_per_delivery": {
                phase: new["whole_movement"][phase] - old["whole_movement"][phase]
                for phase in ("plan_ms_per_delivery", "install_ms_per_delivery")}}
        if window := new["sampled_named_stages"].get("window"):
            counterpart = matching_world_span(base, window["world_us_boundaries"])
            if counterpart:
                comparison["baseline_in_candidate_world_window"] = counterpart
                comparison["interior_delta_ms_per_delivery"] = {
                    phase: window[phase] - counterpart[phase] for phase in ("plan_ms_per_delivery", "install_ms_per_delivery")}
        if "window" in old["named_recording_intervals"] and "window" in new["named_recording_intervals"]:
            before, after = old["named_recording_intervals"], new["named_recording_intervals"]
            intervals = zip(before["window"]["world_us_boundaries"], after["window"]["world_us_boundaries"])
            if all(abs(a - b) < 250_000 for a, b in intervals):
                x, y = before["normalized"], after["normalized"]
                comparison["worker_delta_per_delivery"] = {k: y.get(k, 0) - x.get(k, 0)
                    for k in sorted(x.keys() | y.keys()) if "serial_tail" not in k}
            else:
                comparison["named_recording_comparison"] = "interior log boundaries cover different movement times"
    return {"baseline": old, "candidate": new, "comparison": comparison}


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("baseline", type=Path)
    cli.add_argument("candidate", type=Path)
    args = cli.parse_args()
    print(json.dumps(compare(read_run(args.baseline), read_run(args.candidate)), indent=2))
