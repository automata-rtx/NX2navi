"""Rank exclusive measured CPU wall phases and concurrent activity in a frame-chain capture."""

import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
import csv
from dataclasses import dataclass, field
import gzip
import json
from pathlib import Path
import re
import struct

RECORD = struct.Struct("<QQQII")
POINTS = {"app-present", "host-delivery", "graphics-timestamps-uncalibrated"}
GPU = {"graphics-timestamps", "mirror-timestamps"}
WAITS = {
    "present-handoff", "composition-lock", "composition-slot-fence", "swapchain-acquire",
    "display-copy-slot", "completion-gpu-wait", "present-pacing", "executed-timeline-wait",
    "completion-timeline-wait", "perf/game-pacing", "perf/fence", "perf/queue-drain",
    "replay/present-drain", "replay/submit-gate", "replay/submit-lock",
    "replay/group-drain", "replay/group-final-spin", "replay/chunk-hook-wait",
    "replay/recorder-ring-space", "replay/recorder-drain",
}
THREAD_ORDER = ("render", "replay", "present", "completion", "recorder worker", "other")
MARKER = re.compile(r"segment: '([^']+)' starts at frame (\d+)")


@dataclass(frozen=True, slots=True)
class Span:
    start: int
    end: int
    detail: int
    thread: int
    name: str


@dataclass(slots=True)
class Interval:
    low: Span
    high: Span
    wall: Counter = field(default_factory=Counter)
    phases: dict = field(default_factory=lambda: defaultdict(Counter))
    gpu: Counter = field(default_factory=Counter)


def read_capture(path):
    opener = gzip.open if path.suffix == ".gz" else Path.open
    with opener(path, "rb") as stream:
        if stream.readline() != b"NX2FC1\n":
            raise ValueError("unexpected frame-chain format")
        status = dict(x.split("=") for x in stream.readline().decode().split())
        labels = {}
        while line := stream.readline().strip():
            key, label = line.decode().split(" ", 1)
            if int(key) in labels:
                raise ValueError(f"duplicate event kind {key}")
            labels[int(key)] = label
        body = stream.read()
    events = [
        Span(start, end, detail, thread, labels[kind - 1])
        for start, end, detail, thread, kind in RECORD.iter_unpack(body)
    ]
    missing = int(status["limit"]) - len(events)
    if int(status["overflow"]) or missing:
        raise ValueError(f"incomplete capture: overflow={status['overflow']}, missing={missing}")
    if any(e.end < e.start for e in events if e.name not in POINTS):
        raise ValueError("capture contains an invalid span")
    return events


def marker_bounds(path, first_marker, last_marker):
    opener = gzip.open if path.suffix == ".gz" else open
    frames = {}
    with opener(path, "rt", encoding="utf-8", errors="replace") as stream:
        for line in stream:
            match = MARKER.search(line)
            if match and match[1] in (first_marker, last_marker):
                marker = match[1]
                if marker in frames:
                    raise ValueError(f"marker {marker!r} occurred more than once")
                frames[marker] = int(match[2])
    if set(frames) != {first_marker, last_marker}:
        raise ValueError(f"could not locate both route markers: {frames}")
    return frames[first_marker], frames[last_marker]


def classify_threads(events, app, delivery):
    roles = {evt.thread: "render" for evt in app}
    for evt in delivery:
        roles.setdefault(evt.thread, "present")
    named = {
        "completion-gpu-wait": "completion",
        "replay/replay": "replay",
        "replay/chunk-body": "recorder worker",
    }
    for name, role in named.items():
        for evt in events:
            if evt.name == name:
                roles.setdefault(evt.thread, role)
    return roles


def cpu_paths(active):
    """Select the innermost observed scope, with only genuine enclosing parents."""
    ordered = sorted(active, key=lambda e: (e.start, -e.end, e.name))
    leaf = ordered[-1]
    path = [leaf.name]
    crossing = False
    for event in reversed(ordered[:-1]):
        if event.end < leaf.end:
            crossing = True
        else:
            path.append(event.name)
            leaf = event
    return tuple(reversed(path)), crossing


def split_timeline(events, roles, lo, hi, boundaries):
    """Partition wall time at every selected frame boundary and measured endpoint."""
    edges = [(lo, 0, -1), (hi, 0, -1)]
    for i, event in enumerate(events):
        if event.name not in POINTS and event.end > event.start and event.end > lo and event.start < hi:
            edges.append((max(lo, event.start), 1, i))
            edges.append((min(hi, event.end), -1, i))
    edges.extend((t, 0, -1) for t in boundaries if lo < t < hi)
    edges.sort()
    active = defaultdict(set)
    previous = lo
    for now, op, i in edges:
        if now > previous:
            paths, crosses = {}, set()
            gpu = set()
            states = defaultdict(set)
            for thread, indexes in active.items():
                spans = [events[j] for j in indexes]
                if thread == 0:
                    gpu.update(s.name for s in spans)
                else:
                    path, crossing = cpu_paths(spans)
                    paths[thread] = path
                    if crossing:
                        crosses.add(thread)
                    states[roles.get(thread, "other")].add("wait" if path[-1] in WAITS else "scope")
            labels = [
                f"{role} {'+'.join(sorted(states[role]))}" for role in THREAD_ORDER if role in states
            ]
            if gpu:
                labels.append("timestamped GPU")
            yield previous, now, " + ".join(labels) or "unobserved", paths, gpu, crosses
        if op:
            thread = events[i].thread
            if op == 1:
                active[thread].add(i)
            else:
                active[thread].remove(i)
                if not active[thread]:
                    del active[thread]
        previous = now


def charge(interval, duration, wall, paths, gpu, roles):
    interval.wall[wall] += duration
    interval.gpu[" + ".join(sorted(gpu)) or "no aligned GPU span"] += duration
    for thread, path in paths.items():
        interval.phases[thread][path] += duration
    if not any(roles.get(thread) == "render" for thread in paths):
        interval.phases["render-unobserved"][("unobserved on render thread",)] += duration


def rank_values(counts):
    return [{"name": name, "ns": ns} for name, ns in counts.most_common()]


def rank_tree(paths):
    own = Counter()
    children = defaultdict(Counter)
    for path, ns in paths.items():
        own[path[0]] += ns
        if len(path) > 1:
            children[path[0]][path[1:]] += ns
    rows = []
    for name, total in own.most_common():
        child = children[name]
        rows.append({
            "name": name,
            "exclusive_ns": total - sum(child.values()),
            "inclusive_ns": total,
            "children": rank_tree(child),
        })
    return rows


def thread_rows(phase, roles):
    return [
        {
            "thread": thread,
            "role": roles.get(thread, "other") if isinstance(thread, int) else "render residual",
            "scope_ns": sum(paths.values()),
            "exclusive_paths": rank_values(Counter({"/".join(name): ns for name, ns in paths.items()})),
            "tree": rank_tree(paths),
        }
        for thread, paths in sorted(phase.items(), key=lambda x: -sum(x[1].values()))
    ]


def summarize(intervals, roles):
    wall, gpu, phases = Counter(), Counter(), defaultdict(Counter)
    for interval in intervals:
        length = interval.high.start - interval.low.start
        if sum(interval.wall.values()) != length or sum(interval.gpu.values()) != length:
            raise ValueError(f"partition failed for interval ending at frame {interval.high.detail}")
        wall.update(interval.wall)
        gpu.update(interval.gpu)
        for thread, paths in interval.phases.items():
            if sum(paths.values()) > length:
                raise ValueError(f"CPU partition exceeds interval at frame {interval.high.detail}")
            phases[thread].update(paths)
    durations = [i.high.start - i.low.start for i in intervals]
    return {
        "first_frame": intervals[0].low.detail,
        "last_frame": intervals[-1].high.detail,
        "intervals": len(intervals),
        "duration_ns": sum(durations),
        "mean_fps": len(intervals) * 1e9 / sum(durations),
        "wall_activity": rank_values(wall),
        "gpu_timestamp_union": rank_values(gpu),
        "cpu_threads": thread_rows(phases, roles),
    }


def slowest(intervals, roles, limit):
    return [
        summarize([interval], roles)
        for interval in sorted(intervals, key=lambda i: i.high.start - i.low.start, reverse=True)[:limit]
    ]


def delivery_latency(app, shown):
    by_frame = {event.detail: event for event in app}
    values = sorted(event.start - by_frame[event.detail].start for event in shown)
    if not values:
        return None
    if values[0] < 0:
        raise ValueError("host delivery precedes the matching application present")
    return {
        "frames": len(values),
        "min_ns": values[0],
        "mean_ns": sum(values) / len(values),
        "p50_ns": values[len(values) // 2],
        "p95_ns": values[(95 * len(values) + 99) // 100 - 1],
        "max_ns": values[-1],
    }


def score(events, first, last, top):
    app = sorted((e for e in events if e.name == "app-present"), key=lambda e: e.start)
    delivery = sorted((e for e in events if e.name == "host-delivery"), key=lambda e: e.start)
    app = [e for e in app if first <= e.detail <= last]
    if [e.detail for e in app] != list(range(first, last + 1)):
        raise ValueError(f"missing, duplicate or out-of-order application frames in {first} through {last}")
    shown = [e for e in delivery if e.end and first <= e.detail <= last]
    if any(a.detail >= b.detail for a, b in zip(shown, shown[1:])):
        raise ValueError("successful delivery frames are out of order")
    roles = classify_threads(events, app, delivery)
    main = [Interval(a, b) for a, b in zip(app, app[1:])]
    host = [Interval(a, b) for a, b in zip(shown, shown[1:])]
    lo = min(app[0].start, shown[0].start) if shown else app[0].start
    hi = max(app[-1].start, shown[-1].start) if shown else app[-1].start
    at = [i.low.start for i in main]
    bt = [i.low.start for i in host]
    crossings = Counter()
    for left, right, wall, paths, gpu, crossed in split_timeline(events, roles, lo, hi, set(at + bt + [app[-1].start] + ([shown[-1].start] if shown else []))):
        duration = right - left
        if at[0] <= left < app[-1].start:
            charge(main[bisect_right(at, left) - 1], duration, wall, paths, gpu, roles)
            crossings.update({thread: duration for thread in crossed})
        if host and bt[0] <= left < shown[-1].start:
            charge(host[bisect_right(bt, left) - 1], duration, wall, paths, gpu, roles)
    diagnostics = {
        "same_thread_crossing_ns": crossings,
        "application_frames_without_successful_host_delivery": sorted(set(range(first, last + 1)) - {e.detail for e in shown}),
        "failed_delivery_attempts": [e.detail for e in delivery if not e.end and first <= e.detail <= last],
        "uncalibrated_gpu_span_count": sum(lo <= e.start < hi for e in events if e.name == "graphics-timestamps-uncalibrated"),
        "recorded_events": len(events),
        "zero_duration_scope_count": sum(e.name not in POINTS and e.end == e.start for e in events),
    }
    report = {
        "application_present": summarize(main, roles),
        "host_delivery": summarize(host, roles) if host else None,
        "app_present_to_matching_host_delivery": delivery_latency(app, shown),
        "slowest_application_intervals": slowest(main, roles, top),
        "slowest_host_intervals": slowest(host, roles, top),
        "diagnostics": diagnostics,
        "limitations": [
            "A CPU span measures scoped wall time, including scheduling and blocking inside that scope.",
            "Concurrent activity is observed overlap; causal credit is not assigned across threads.",
            "Unobserved time remains unresolved. GPU spans cover timestamped graphics work including measured mirror copies. No aligned GPU span can include untimed uploads, composition and display work.",
            "Replay child spans shorter than 20 microseconds are included in the nearest retained parent or in unobserved time. Parent totals include all retained children.",
            "Across same-thread crossing scopes, the latest-starting scope takes precedence and only enclosing parents appear in its path.",
            "Successful host delivery is the runtime's presentation call result. Physical scan-out is outside capture.",
        ],
    }
    return report, main, host


def write_intervals(path, groups):
    fields = [
        "boundary", "first_frame", "last_frame", "interval_ns", "world_us",
        "unobserved_wall_ns", "unobserved_render_ns", "no_aligned_gpu_span_ns",
        "wall_activity_ns", "cpu_exclusive_paths_ns", "gpu_activity_ns",
    ]
    with path.open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, fieldnames=fields, delimiter="\t")
        writer.writeheader()
        for boundary, intervals in groups:
            for i in intervals:
                writer.writerow({
                    "boundary": boundary,
                    "first_frame": i.low.detail,
                    "last_frame": i.high.detail,
                    "interval_ns": i.high.start - i.low.start,
                    "world_us": i.high.end if boundary == "application" and i.high.end < 2**63 else "",
                    "unobserved_wall_ns": i.wall["unobserved"],
                    "unobserved_render_ns": sum(i.phases.get("render-unobserved", {}).values()),
                    "no_aligned_gpu_span_ns": i.gpu["no aligned GPU span"],
                    "wall_activity_ns": json.dumps(i.wall, separators=(",", ":")),
                    "cpu_exclusive_paths_ns": json.dumps({
                        tid: {"/".join(part): ns for part, ns in paths.items()}
                        for tid, paths in i.phases.items()
                    }, separators=(",", ":")),
                    "gpu_activity_ns": json.dumps(i.gpu, separators=(",", ":")),
                })


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("--first-frame", type=int, help="frame at the start marker")
    parser.add_argument("--last-frame", type=int, help="frame at the end marker")
    parser.add_argument("--log", type=Path, help="optional log with route markers")
    parser.add_argument("--start-marker", default="movement-start")
    parser.add_argument("--end-marker", default="movement-end")
    parser.add_argument("--top", type=int, default=10)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    if args.log and args.first_frame is None and args.last_frame is None:
        first, last = marker_bounds(args.log, args.start_marker, args.end_marker)
    elif args.first_frame is not None and args.last_frame is not None:
        first, last = args.first_frame, args.last_frame
    else:
        parser.error("provide --first-frame and --last-frame, or --log with marker names")
    if last <= first or args.top < 0:
        parser.error("the route must have at least one interval and --top must be nonnegative")
    report, app, host = score(read_capture(args.capture), first, last, args.top)
    args.out.mkdir(parents=True, exist_ok=True)
    (args.out / "summary.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    write_intervals(args.out / "intervals.tsv", [("application", app), ("host", host)])
    print(f"{len(app)} application intervals and {len(host)} host intervals")


if __name__ == "__main__":
    main()
