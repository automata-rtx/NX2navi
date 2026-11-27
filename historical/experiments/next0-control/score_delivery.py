"""Score common original present-return timing over exact application frame bounds."""

import argparse
import csv
import gzip
import json
import math
from pathlib import Path
import re
import struct


FRAME = struct.Struct("<QQq")
FIELDS = ("frame", "queued_ns", "flip_start_ns", "flip_end_ns", "shown")
MARK = re.compile(
    r"(?:segment: '(movement-start|movement-end)' starts at frame (\d+), world ([0-9.]+) s"
    r"|route cadence marker: (movement-start|movement-end) frame=(\d+) world(?:=| )([0-9.]+))"
)


def need(ok, reason):
    if not ok:
        raise ValueError(reason)


def compressed(path):
    return path if path.is_file() or path.suffix == ".gz" else path.with_suffix(path.suffix + ".gz")


def load(path, mode):
    path = compressed(path)
    return (gzip.open if path.suffix == ".gz" else open)(path, mode)


def capture_frames(path):
    with load(path, "rb") as reader:
        need(reader.read(8) == b"NX2FRM01", "Unknown application frame format")
        blob = reader.read()
    need(len(blob) % FRAME.size == 0, "Truncated application frame capture")
    return list(FRAME.iter_unpack(blob))


def delivery_rows(path):
    with load(path, "rt") as reader:
        rows = csv.reader(reader, delimiter="\t")
        need(tuple(next(rows, ())) == FIELDS, "Unknown native delivery header")
        result = []
        for row in rows:
            need(len(row) == len(FIELDS), "Malformed native delivery row")
            try:
                frame, queued, start, end, shown = map(int, row)
            except ValueError as exc:
                raise ValueError("Non-numeric native delivery row") from exc
            need(frame > 0 and 0 < queued <= start <= end and shown in (0, 1), "Invalid native delivery clock")
            result.append((frame, queued, start, end, shown))
    need(result and all(a[0] < b[0] and a[3] < b[3] for a, b in zip(result, result[1:])),
         "Duplicate or unordered native delivery frame")
    return result


def marker_bounds(log):
    unique = {}
    for match in MARK.finditer(log):
        name, frame, world = match.groups()[:3] if match[1] else match.groups()[3:]
        value = int(frame), float(world)
        need(name not in unique or unique[name] == value, "Conflicting native and application route markers")
        unique[name] = value
    need(list(unique) == ["movement-start", "movement-end"], "Missing or unordered movement markers")
    return tuple(unique.values())


def distribution(values):
    need(values and min(values) > 0, "No positive complete intervals")
    data = sorted(values)

    def rate(percentile):
        i = (len(data) - 1) * percentile
        whole = math.floor(i)
        span = data[whole] + (data[math.ceil(i)] - data[whole]) * (i - whole)
        return 1e9 / span

    return dict(frames=len(data), average_fps=len(data) * 1e9 / sum(data), median_fps=rate(.5),
                p5_low_fps=rate(.95), p1_low_fps=rate(.99), p0_1_low_fps=rate(.999))


def score(app, delivery, first, last, scene):
    scoped = [row for row in app if first <= row[0] <= last]
    need(first > 0 and last > first and [r[0] for r in scoped] == list(range(first, last + 1)),
         "Missing or duplicate application frame in scored window")
    need(all(row[1] > 0 and row[2] >= 0 for row in scoped) and all(a[2] <= b[2] for a, b in zip(scoped, scoped[1:])),
         "Invalid application time or restarted world clock")
    need(delivery[0][0] <= first <= last <= delivery[-1][0], "Native delivery not flushed through movement bounds")
    host = [row for row in delivery if first <= row[0] <= last]
    successful = [row for row in host if row[4]]
    need(len(successful) > 1 and successful[0][0] == first and successful[-1][0] == last,
         "Scored endpoints lack successful native delivery")
    app_frames = {row[0]: row for row in scoped}
    intervals = [(b[0], b[3] - a[3]) for a, b in zip(successful, successful[1:])]
    low, high = (1, 8) if scene == "kokiri" else (24, 32)
    stress = [ns for frame, ns in intervals if low * 1_000_000 < app_frames[frame][2] <= high * 1_000_000]
    stress_complete = scoped[0][2] <= low * 1_000_000 < high * 1_000_000 <= scoped[-1][2]
    delivered = {row[0] for row in successful}
    attempted = {row[0] for row in host}
    return dict(sensor="native vk_present_flip post-return QPC", frames=[first, last],
                world_us=[scoped[0][2], scoped[-1][2]], application=distribution([r[1] for r in scoped[1:]]),
                successful_host_call=distribution([ns for _, ns in intervals]),
                stress_within_movement=(distribution(stress) if stress else None),
                stress_world_bounds_complete_in_movement=stress_complete,
                successful_calls=len(successful), failed_host_ids=sorted(attempted - delivered),
                missing_host_ids=sorted(set(app_frames) - attempted), delivered_ns=sum(ns for _, ns in intervals))


def read(folder, scene, first=None, last=None):
    if first is None or last is None:
        need(first is last is None, "Specify both explicit bounds or use the route markers")
        with load(folder / "game.log", "rt") as log:
            (first, _), (last, _) = marker_bounds(log.read())
    frames = compressed(folder / "frames.bin")
    if frames.is_file():
        app = capture_frames(frames)
        host_native = None
    else:
        import runpy
        workspace = Path(__file__).resolve().parents[3]
        offline = workspace / ".worktrees/resource-path/build/resource-core-hybrid-player-partial-prefix/offline"
        bundle = runpy.run_path(str(offline / "score_bundle.py"))
        rows, host_native, _ = bundle["read_capture"](compressed(folder / "cadence.bin"))
        app = [(b[0], b[1] - a[1], b[2]) for a, b in zip(rows, rows[1:])]
    delivery = delivery_rows(folder / "delivery.tsv")
    result = score(app, delivery, first, last, scene)
    if host_native is not None:
        native = {r[0]: (r[3], r[4]) for r in delivery if first <= r[0] <= last}
        cadence = {r[0]: (r[1], r[2]) for r in host_native if first <= r[0] <= last}
        need(native == cadence, "Native delivery clock disagrees with rich cadence")
        result["rich_cadence_exact_clock_match"] = True
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("scene", choices=("field", "kokiri"))
    parser.add_argument("--first", type=int)
    parser.add_argument("--last", type=int)
    args = parser.parse_args()
    try:
        print(json.dumps(read(args.folder, args.scene, args.first, args.last), indent=2))
    except (OSError, ValueError) as error:
        parser.exit(2, f"{error}\n")
