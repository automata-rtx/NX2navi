"""Rank exclusive replay timings from a lossless protected route log."""

import argparse
from collections import Counter
import gzip
from hashlib import file_digest
import json
from math import isfinite
from pathlib import Path
import re


FOCUS = ("prefix_validate", "prefix_apply", "prefix_ref", "material_resolve",
         "typed_view_lookup", "selected_view_hold")
PHASES = ("setup_ns", "snapshot_ns", "resume_ns", "walk_ns", "tail_ns")
SEGMENT = re.compile(r"segment: 'movement-start' frames (\d+)-(\d+).*?: (\d+) frames in [\d.]+ s, mean ([\d.]+) ms")
PAIR = re.compile(r"(\w+)=([\w/]+)")


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def records(lines):
    movement = None
    legacy_segment = None
    windows, rows = {}, {}
    for line in lines:
        if match := SEGMENT.search(line):
            require(legacy_segment is None, "more than one scored movement segment")
            first, last, frames = map(int, match.groups()[:3])
            legacy_segment = {"first": first, "next": last, "frames": frames,
                              "present_ns": round(frames * float(match[4]) * 1e6)}
        if "replay movement: " in line:
            require(movement is None, "more than one exact movement denominator")
            movement = {k: int(v) for k, v in PAIR.findall(line.split("replay movement: ", 1)[1])}
        if "replay route: " in line:
            window = {k: int(v) for k, v in PAIR.findall(line.split("replay route: ", 1)[1])}
            require(window["start"] not in windows, "duplicate replay window")
            windows[window["start"]] = window
        if "replay route stages: " in line:
            raw = dict(PAIR.findall(line.split("replay route stages: ", 1)[1]))
            start = int(raw.pop("start"))
            kind = raw.pop("kind")
            command = raw.pop("command", kind)
            units, ops, sampled = (int(raw.pop(k)) for k in ("units", "operations", "samples"))
            stages = {stage: tuple(map(int, pair.split("/"))) for stage, pair in raw.items()}
            require(0 <= sampled <= units <= ops and units > 0 and (sampled or not stages), f"invalid sample counts for {command}")
            require(all(value >= 0 and calls > 0 for value, calls in stages.values()), f"invalid stage timing for {command}")
            commands = rows.setdefault(start, {})
            require(command not in commands, f"duplicate {command} in window {start}")
            commands[command] = dict(kind=kind, units=units, operations=ops, samples=sampled, stages=stages)
    return movement, legacy_segment, windows, rows


def ranked(values, denominator):
    return [dict(name=name, ns=round(value), percent=round(100 * value / denominator, 3))
            for name, value in sorted(values.items(), key=lambda item: (-item[1], item[0]))]


def score(lines, basics, legacy=False):
    exact, segment, windows, rows = records(lines)
    require(segment is not None, "scored movement segment is missing")
    movement = segment if legacy else exact
    require(movement is not None and movement["present_ns"] > 0, "exact present-to-present denominator is missing")
    require(all(segment[k] == movement[k] for k in ("first", "next", "frames")), "exact and human-readable marker segment disagree")
    require(movement["frames"] == movement["next"] - movement["first"], "movement presents are not contiguous")
    duration = movement["present_ns"]
    marks = basics["movement"]
    stop = 20 if legacy else 70
    first_mark, last_mark = (marks[k] for k in ("movement_start", "movement_end"))
    require(5000 <= first_mark["world_ms"] < 5200 and stop * 1000 <= last_mark["world_ms"] < stop * 1000 + 200, "wrong movement markers")
    require(0 <= movement["first"] - first_mark["present"] <= 1 and
            0 <= movement["next"] - last_mark["present"] <= 1, "movement markers and presents disagree")
    starts = list(range(5, stop, 5))
    require(list(windows) == starts and list(rows) == starts, "missing or unordered five-second replay windows")
    phase_totals, commands, stages, command_stages, calls = (Counter() for _ in range(5))
    totals = Counter()
    breakdown = []
    previous = None
    for start in starts:
        window = windows[start]
        require(window["end"] == start + 5 and window["first"] < window["next"] and
                window["end_us"] >= (start + 5) * 1_000_000 and window["wall_ns"] > 0,
                f"invalid replay window {start}")
        if previous:
            require(previous["next"] == window["first"], f"noncontiguous replay presents in window {start}")
        if not legacy:
            require(window["start_us"] >= start * 1_000_000 and
                    (previous is None or previous["end_us"] == window["start_us"]),
                    f"noncontiguous replay guest time in window {start}")
        previous = window
        phase_totals.update({key: window[key] for key in (*PHASES, "wall_ns", "submits")})
        elapsed = Counter()
        sample_total = Counter()
        for command, row in rows[start].items():
            units, samples = row["units"], row["samples"]
            sample_total.update(units=units, operations=row["operations"], samples=samples)
            if not samples:
                sample_total["units_without_sample"] += units
                continue
            if samples < 32:
                sample_total["units_low_sample_count"] += units
            factor = units / samples
            for stage, (ns, count) in row["stages"].items():
                require(isfinite(factor * ns), "sample expansion overflowed")
                specific = f"{command}.{stage}"
                elapsed[specific] += ns * factor
                commands[command] += ns * factor
                stages[stage] += ns * factor
                calls[specific] += count * factor
        command_stages.update(elapsed)
        totals.update(sample_total)
        estimate = sum(elapsed.values())
        breakdown.append(dict(bounds=window, coverage=dict(sample_total), opcode_sample_receipts=rows[start],
                              estimated_stage_ns=round(estimate),
                              walk_and_resume_remainder_ns=round(window["walk_ns"] + window["resume_ns"] - estimate)))
    require(totals["samples"] > 0, "no timed operations")
    if not legacy:
        require(all(stage in stages for stage in FOCUS), "one or more focused texture scopes have no timed calls")
    full = sum(phase_totals[k] for k in PHASES)
    estimate = sum(command_stages.values())
    return dict(
        schema="field-replay-ranking-v1", legacy_kokiri=legacy, present_denominator=movement,
        denominator_source="rounded mean times frame count" if legacy else "exact sum of application present intervals",
        replay_submit_to_submit_wall_ns=phase_totals["wall_ns"],
        replay_endpoint_app_frame_offsets=[windows[starts[0]]["first"] - movement["first"], windows[starts[-1]]["next"] - movement["next"]],
        measured_replay_ns=full, measured_replay_phases_ns=dict(phase_totals),
        app_wall_minus_measured_replay_ns=duration - full,
        estimated_operation_ns=round(estimate), walk_and_resume_remainder_ns=round(phase_totals["walk_ns"] + phase_totals["resume_ns"] - estimate),
        sampling=dict(totals), commands=ranked(commands, duration), stages=ranked(stages, duration),
        command_stages=ranked(command_stages, duration), estimated_stage_calls={k: round(v) for k, v in calls.items()},
        focused_texture_scopes=ranked({key: stages[key] for key in FOCUS if key in stages}, duration),
        windows=breakdown,
    )


def render(report):
    route = "Kokiri legacy" if report["legacy_kokiri"] else "Hyrule Field"
    movement = report["present_denominator"]
    samples = report["sampling"]
    seconds = lambda ns: f"{ns / 1e9:.3f} s"
    offsets = report["replay_endpoint_app_frame_offsets"]
    lines = [
        f"# {route} replay attribution", "",
        f"{seconds(movement['present_ns'])} of measured application-present wall over {movement['frames']:,} intervals. "
        f"Replay-submit endpoints differ by {offsets[0]:+d} and {offsets[1]:+d} application frame IDs.",
        f"Measured replay phases total {seconds(report['measured_replay_ns'])}. App wall minus those phases is "
        f"{seconds(report['app_wall_minus_measured_replay_ns'])}.",
        f"Sampled {samples['samples']:,} of {samples['units']:,} timing units "
        f"({100*samples['samples']/samples['units']:.2f}%). {samples.get('units_without_sample', 0):,} units had no "
        f"sample in their opcode/window; {samples.get('units_low_sample_count', 0):,} had fewer than 32.",
        f"Expanded sampled stages total {seconds(report['estimated_operation_ns'])}. Walk plus continuation resume minus "
        f"that estimate is {seconds(report['walk_and_resume_remainder_ns'])}.", "",
        "| Rank | Commands | Command stages | Exclusive texture scopes |",
        "|---:|---|---|---|",
    ]
    columns = [report[key] for key in ("commands", "command_stages", "focused_texture_scopes")]
    for index in range(6):
        values = []
        for column in columns:
            row = column[index] if index < len(column) else None
            values.append(f"`{row['name']}` {seconds(row['ns'])} ({row['percent']:.1f}%)" if row else "—")
        lines.append(f"| {index+1} | {' | '.join(values)} |")
    lines.extend(["", "Each sampled unit is an opcode or prepared state block. Within each opcode and five-second window, "
                  "exclusive stage times are expanded by units divided by samples. Command, command-stage and texture columns "
                  "show overlapping views of the same totals. Timing includes in-scope scheduling, waits and recorder overhead. "
                  "Renderer worker activity may overlap and is outside these stage totals. Small classes and rare stalls can move "
                  "estimates; the remainder also includes unsampled command handling, grouping, measured boundaries and sampling error.",
                  "", "[Verified run receipt](run.json) · [Lossless timed log](game.log.gz) · [Machine-readable ranking](replay-ranking.json.gz)"])
    return "\n".join(lines) + "\n"


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("run", type=Path)
    cli.add_argument("--legacy-kokiri", action="store_true")
    cli.add_argument("--out", type=Path, help="Output directory, defaulting to the run")
    args = cli.parse_args()
    run = json.loads((args.run / "run.json").read_bytes())
    basics = json.loads((args.run / "basics.json").read_bytes())
    scene = "kokiri" if args.legacy_kokiri else "field"
    require(run["scene"] == scene and basics["passed"] and run["exit_code"] == 0 and
            basics["protected_state_unchanged"] and run["compressed_log_verified"] and
            run["route_sha256"] == run["app_local_route_sha256"] and run["settings"]["REPLAY_ROUTE_ATTRIBUTION"] == "1" and
            run["settings"]["REPLAY_ASYNC"] == "0", "route or protected run receipt failed")
    if not args.legacy_kokiri:
        require(run["full_script"] and run["world_seconds_requested"] == 71 and
                run["settings"]["TEXTURE_TABLE_DELTA"] == "1" and run["settings"]["TRACE"] == "perf" and
                not any(run["settings"].get(k) for k in ("PROFILE", "FRAME_CHAIN", "TEXTURE_TABLE_REUSE_CENSUS")),
                "Field run has mismatched instrumentation")
    log = args.run / "game.log.gz"
    with gzip.open(log, "rt", encoding="utf-8", errors="replace") as stream:
        report = score(stream, basics, args.legacy_kokiri)
    with log.open("rb") as stream:
        report.update(executable_sha256=run["executable_sha256"], route_sha256=run["route_sha256"],
                      compressed_log_sha256=file_digest(stream, "sha256").hexdigest())
    out = args.out or args.run
    out.mkdir(parents=True, exist_ok=True)
    data = json.dumps(report, separators=(",", ":"), ensure_ascii=True).encode("ascii")
    machine = out / "replay-ranking.json.gz"
    machine.write_bytes(gzip.compress(data, compresslevel=6, mtime=0))
    require(gzip.decompress(machine.read_bytes()) == data, "compression round trip failed")
    summary = out / "replay-ranking.md"
    summary.write_text(render(report), encoding="utf-8")
    print(summary)
    print(f"{len(report['windows'])} complete windows, {summary.stat().st_size} summary bytes, {machine.stat().st_size} compressed detail bytes")


if __name__ == "__main__":
    main()
