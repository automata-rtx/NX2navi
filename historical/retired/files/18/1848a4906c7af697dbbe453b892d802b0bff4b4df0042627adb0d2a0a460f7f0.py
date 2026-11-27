"""Summarize a completed full Kokiri pass from its lossless compressed log."""

import gzip
import hashlib
import json
from pathlib import Path
import re
import sys

FIELDS = ("full", "default_checks", "final_checks", "unchanged_native", "changed_native",
          "owner_changes", "table_writes", "driver_writes", "whole_rewrites", "resolve_ns", "install_ns")
PREFIX_FIELDS = ("prefix_all", "prefix_partial", "prefix_miss", "prefix_views", "prefix_capture_ns",
                 "prefix_samples", "prefix_sample_ns", "resolve_sample_ns")


def numbers(line):
    return {key: float(value) if "." in value else int(value)
            for key, value in re.findall(r"(\w+)=([\d.]+)", line)}


def segment(line):
    match = re.search(r"frames (\d+)-(\d+), world ([\d.]+) to ([\d.]+) s: (\d+) frames in ([\d.]+) s, "
                      r"mean ([\d.]+) ms \(([\d.]+) fps\), 1% low ([\d.]+) fps \(([\d.]+) ms\), "
                      r"worst ([\d.]+) ms at frame (\d+); over 25 ms (\d+), 50 ms (\d+), 100 ms (\d+)", line)
    if not match:
        return None
    first, last, world_first, world_last, frames, wall, mean_ms, fps, low_fps, low_ms, worst, worst_frame, n25, n50, n100 = match.groups()
    # The embedded segment histogram puts every interval above 204.8 ms in its
    # final bin, so its saturated answer gives a bound and no exact percentile.
    tail = ({"histogram_saturated": True, "frame_ms_at_least": 204.75}
            if float(low_ms) == 204.8 and float(worst) > 204.8 else
            {"histogram_saturated": False, "fps": float(low_fps), "frame_ms": float(low_ms)})
    return dict(presents=[int(first), int(last)], world_seconds=[float(world_first), float(world_last)],
                frames=int(frames), wall_seconds=float(wall), mean_frame_ms=float(mean_ms), mean_fps=float(fps),
                slowest_1pct=tail, worst_frame_ms=float(worst), worst_present=int(worst_frame),
                frames_over_ms={"25": int(n25), "50": int(n50), "100": int(n100)})


def interval(line):
    match = re.search(r"perf: frame (\d+): interval avg ([\d.]+) ms.*replay avg ([\d.]+) ms;.*world ([\d.]+) s", line)
    if not match:
        return None
    frame, mean_ms, replay_ms, world_seconds = match.groups()
    return dict(present=int(frame), mean_frame_ms=float(mean_ms), mean_replay_ms=float(replay_ms),
                world_seconds=float(world_seconds))


def main(path):
    run = json.loads((path / "run.json").read_bytes())
    receipt = json.loads((path / "basics.json").read_bytes())
    assert receipt["passed"] and run["compressed_log_verified"] and run["full_script"], path
    assert run["route_sha256"] == run["app_local_route_sha256"], "Frozen route changed"
    marks = receipt["movement"]
    starts, ends = [marks[key]["present"] for key in ("movement_start", "movement_end")]
    movement, final, quantiles = None, None, None
    counters, intervals, splits = [], [], []
    library_terminal = None
    log = path / "game.log.gz"
    with gzip.open(log, "rt", encoding="utf-8", errors="replace") as source:
        for line in source:
            if "segment: 'movement-start' frames" in line:
                movement = segment(line)
            elif "segment: 'movement-end' frames" in line:
                final = segment(line)
            elif "resource-core table-delta movement " in line:
                quantiles = numbers(line)
            elif "resource-core texture-table delta " in line:
                counters.append(numbers(line))
            elif "replay split: frame=" in line:
                splits.append(numbers(line))
            elif "perf: frame " in line:
                if row := interval(line):
                    if starts + 60 <= row["present"] <= ends:
                        intervals.append(row)
            elif "library reuse: terminal" in line:
                library_terminal = line.strip().split("library reuse: terminal", 1)[1].strip()
    assert movement and final and quantiles and counters, path

    # Use only complete sampled intervals inside the marker window. Endpoint means
    # refer to the application present loop and have no host delivery filtering.
    inside = [row for row in counters if starts < row["frame"] <= ends]
    inside_pairs = []
    for a, b in zip(inside, inside[1:]):
        frames = b["frame"] - a["frame"]
        counts = {key: b[key] - a[key] for key in FIELDS}
        row = dict(presents=[a["frame"], b["frame"]], frames=frames,
            full=counts["full"], unchanged_native=counts["unchanged_native"], changed_native=counts["changed_native"],
            table_writes=counts["table_writes"], driver_writes=counts["driver_writes"],
            resolve_ms_per_frame=round(counts["resolve_ns"] / frames / 1e6, 3),
            install_ms_per_frame=round(counts["install_ns"] / frames / 1e6, 3))
        if "prefix_samples" in a:
            prefix = {key: b[key] - a[key] for key in PREFIX_FIELDS}
            row["prefix"] = prefix
            row["prefix_capture_ms_per_frame"] = round(prefix["prefix_capture_ns"] / frames / 1e6, 3)
            if n := prefix["prefix_samples"]:
                row["apply_prefix_ns_per_sample"] = round(prefix["prefix_sample_ns"] / n, 2)
                row["remaining_resolve_ns_per_sample"] = round(prefix["resolve_sample_ns"] / n, 2)
        if "native_hold_calls" in a:
            row["native_hold_calls"] = b["native_hold_calls"] - a["native_hold_calls"]
            row["default_kind_checks_skipped"] = b["default_kind_checks_skipped"] - a["default_kind_checks_skipped"]
        inside_pairs.append(row)

    split_pairs = []
    for a, b in zip(splits, splits[1:]):
        first, last = a["frame"], b["frame"]
        if first <= starts or last > ends:
            continue
        row = {"presents": [first, last]}
        for field in ("setup", "snapshot", "resume", "walk", "tail", "descriptor_prefix", "writer_prefix"):
            row[f"{field}_ms_per_frame"] = round((b[f"{field}_ns"] - a[f"{field}_ns"]) / (last - first) / 1e6, 3)
        for kind in ("descriptor_prefix", "writer_prefix"):
            row[f"{kind}_count"] = b[f"{kind}_n"] - a[f"{kind}_n"]
        split_pairs.append(row)

    with log.open("rb") as zipped:
        log_hash = hashlib.file_digest(zipped, "sha256").hexdigest()
    summary = {
        "executable_sha256": run["executable_sha256"], "route_sha256": run["route_sha256"],
        "game_log_gzip_sha256": log_hash, "protected_state_unchanged": receipt["protected_state_unchanged"],
        "stage_restored_sha256": receipt["stage_restored_sha256"],
        "exit_code": run["exit_code"], "guest_movement": marks, "library_reuse": library_terminal,
        "full_movement": movement, "after_neutral": final, "movement_5_to_9_world_seconds": quantiles,
        "movement_60_frame_intervals": intervals, "full_table_movement_intervals": inside_pairs,
        "full_table_cumulative_at_last_sample": counters[-1],
    }
    if "TEXTURE_TABLE_PREFIX_INDEX" in run["settings"]:
        summary["prefix_index"] = int(run["settings"]["TEXTURE_TABLE_PREFIX_INDEX"])
        summary["ordered_replay_split_intervals"] = split_pairs
    output = path / "full-kokiri-performance.json"
    output.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(output)


if __name__ == "__main__":
    for directory in sys.argv[1:]:
        main(Path(directory))
