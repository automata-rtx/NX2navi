"""Read exact application and host-present intervals and score uncensored cadence."""

import argparse
from bisect import bisect_right
from collections import Counter
import csv
import gzip
from hashlib import file_digest
import json
from pathlib import Path
import re
import runpy
from struct import Struct


HEADER = Struct("<8s4I")
APP = Struct("<QQq9Q")
DELIVERY = Struct("<QQ4I")
COUNTERS = ("lease_requests", "lease_capture_ns", "descriptor_prefix_sync_ns", "descriptor_bank_wait_ns",
            "full_prefix_installs", "full_prefix_cells", "full_prefix_resolve_ns", "full_prefix_install_ns")
SEGMENT = re.compile(r"segment: 'movement-start' frames (\d+)-(\d+).*?: (\d+) frames in ")
TARGET_NS = 1e9 / 60
ROOT = Path(__file__).resolve().parent


def need(condition, text):
    if not condition:
        raise ValueError(text)


def open_binary(path):
    return gzip.open(path, "rb") if path.suffix == ".gz" else path.open("rb")


def read_capture(path):
    with open_binary(path) as stream:
        raw = stream.read()
    magic, count_app, count_host, overflow, reserved = HEADER.unpack_from(raw)
    need(magic == b"NX2CAD1\0" and not overflow and not reserved and
         len(raw) == HEADER.size + APP.size * count_app + DELIVERY.size * count_host,
         "wrong cadence format, overflow or incomplete capture")
    next_chunk = HEADER.size + APP.size * count_app
    app = list(APP.iter_unpack(raw[HEADER.size:next_chunk]))
    host = list(DELIVERY.iter_unpack(raw[next_chunk:]))
    need(all(shown in (0, 1) and not pad for _, _, shown, _, _, pad in host), "invalid host result")
    return app, host


def score_values(values):
    if not values:
        return None
    ordered = sorted(values)
    rank = (len(ordered) - 1) * 0.99
    i = int(rank)
    p99 = ordered[i] + (ordered[min(i + 1, len(ordered) - 1)] - ordered[i]) * (rank - i)
    return dict(samples=len(values), p99_ns=p99, p1_low_fps=1e9 / p99,
                mean_fps=len(values) * 1e9 / sum(values),
                intervals_over_60fps_budget=sum(v > TARGET_NS for v in values),
                max_ns=ordered[-1], low_sample_count=len(values) < 100)


def roll(first, last, intervals, width):
    # Interval length belongs to its later endpoint, including a gap crossing the lower boundary.
    ends = [end for _, end, _ in intervals]
    durations = [end - start for start, end, _ in intervals]
    if last - first < width:
        return None
    steps = sorted({first + width, last} | {x for t in ends for x in (t, t + width)
                                          if first + width <= x <= last})
    worst = None
    empty = low = 0
    for end in steps:
        a, b = bisect_right(ends, end - width), bisect_right(ends, end)
        metrics = score_values(durations[a:b])
        if not metrics:
            empty += 1
            continue
        low += metrics["low_sample_count"]
        if worst is None or metrics["p99_ns"] > worst["p99_ns"]:
            worst = dict(metrics, wall_end_ns=end-first, wall_start_ns=end-first-width)
    return dict(evaluations=len(steps), empty_windows=empty, low_sample_windows=low, worst=worst,
                passes=not empty and worst is not None and worst["p99_ns"] <= TARGET_NS)


def score_stream(times, first, last):
    intervals = [(prior[1], now[1], now[0]) for prior, now in zip(times, times[1:])]
    need(all(end > start for start, end, _ in intervals), "timestamps must increase")
    whole = score_values([b - a for a, b, _ in intervals])
    return dict(whole=whole, rolling_1s=roll(first, last, intervals, 10**9),
                rolling_5s=roll(first, last, intervals, 5 * 10**9)), intervals


def score(app, host, first_id, last_id):
    app = [x for x in app if first_id <= x[0] <= last_id]
    host = [x for x in host if first_id <= x[0] <= last_id]
    need([x[0] for x in app] == list(range(first_id, last_id + 1)), "missing or duplicate application present")
    need(all(a[1] <= b[1] and a[0] < b[0] for a, b in zip(host, host[1:])), "unordered host presents")
    delivered = [x for x in host if x[2]]
    clock_by_id = {x[0]: x[1] for x in app}
    need(all(t >= clock_by_id[key] for key, t, *_ in host), "delivery preceded corresponding application present")
    start, end = app[0][1], app[-1][1]
    measured, app_intervals = score_stream(app, start, end)
    host_measured, host_intervals = score_stream(
        delivered, delivered[0][1] if delivered else start, delivered[-1][1] if delivered else end)
    missed = sorted(set(clock_by_id) - {x[0] for x in delivered})
    totals = Counter()
    workload = []
    for prior, row in zip(app, app[1:]):
        frame, now, world, gpu, *counts = row
        timed = dict(zip(COUNTERS, counts))
        totals.update(timed)
        workload.append(dict(frame=frame, interval_ns=now-prior[1], world_us=world,
                             gpu_completed_delta_ns=gpu-prior[3] if gpu >= prior[3] else None, **timed))
    slow = sorted(workload, key=lambda row: -row["interval_ns"])[:10]
    return dict(application=measured, successful_host_call=host_measured, route_wall_ns=end-start,
                first_present=first_id, last_present=last_id,
                missed_app_ids=missed, failed_host_ids=[x[0] for x in host if not x[2]],
                successful_calls=len(delivered),
                native_present_source_sizes=sorted({(x[3], x[4]) for x in host if x[3] and x[4]}),
                workload_totals=dict(totals), slowest_app_intervals=slow,
                app_whole_pass=measured["whole"]["p99_ns"] <= TARGET_NS,
                host_whole_pass=bool(host_measured["whole"] and host_measured["whole"]["p99_ns"] <= TARGET_NS),
                all_scoped_app_ids_delivered=not missed), (
        app[0][1], app_intervals, host_intervals, workload, host)


def load_routes(run, allow_fixture):
    receipt = json.loads((run / "run.json").read_bytes())
    basic = json.loads((run / "basics.json").read_bytes())
    settings = receipt["settings"]
    need(basic["passed"] and basic["protected_state_unchanged"] and receipt["private_profile_removed"] and
         receipt["route_sha256"] == receipt["app_local_route_sha256"] and receipt["compressed_log_verified"] and
         receipt["exit_code"] == 0 and receipt["full_script"], "route receipt failed")
    need(settings["FPS_LIMIT"] == "unlimited" and settings["VK_PRESENT"] == "immediate" and
         settings["FRAMEGEN"] == "off" and settings["REPLAY_ASYNC"] == "0" and
         settings["AA"] == "game" and settings["RENDER_SCALE"] == "game", "route setting drift")
    if not allow_fixture:
        need("ROUTE_CADENCE" in settings and not any(settings.get(k) for k in ("PROFILE", "FRAME_CHAIN", "REPLAY_ROUTE_ATTRIBUTION")),
             "not the exact lightweight cadence mode")
    info = dict(scene=receipt["scene"], executable=receipt["executable_sha256"], route=receipt["route_sha256"],
                save_hashes=receipt["input_save_sha256"], account=receipt["account_uid_sha256"],
                shader_seed=receipt["reusable_shader_cache"]["seed"], stage_sha256=receipt["stage_sha256"],
                settings={k:v for k,v in settings.items() if k not in ("ROUTE_CADENCE", "FRAME_CHAIN", "FLIGHT_DIR", "RENDERER_FALLBACK_LOG")})
    found = []
    named_windows = []
    with gzip.open(run / "game.log.gz", "rt", encoding="utf-8", errors="replace") as log:
        for line in log:
            if match := SEGMENT.search(line):
                found.append(tuple(map(int, match.groups())))
            elif "library reuse: terminal " in line:
                info["warmth"] = line.split("library reuse: terminal ", 1)[1].strip()
            elif "gfx: window " in line and " swapchain " in line:
                info["swapchain"] = line.strip()
            elif "dynamic resolution" in line.lower():
                entries = info.setdefault("drs_receipts", [])
                if len(entries) < 16 and line.strip() not in entries: entries.append(line.strip())
            elif "frame rate:" in line and ("unlimited" in line or "ostep" in line):
                info.setdefault("pacing_receipts", []).append(line.strip())
            elif "perf: named pool groups:" in line:
                named_windows.append({k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", line)})
            elif "resource-core opaque-descriptor-pools " in line:
                info.setdefault("descriptor_pool_snapshots", []).append(line.strip())
            elif "route cadence: app=" in line:
                info["recorder_completed"] = "overflow=0 complete=1" in line
    need(len(found) == 1, "selected movement interval was not unique")
    first, last, frames = found[0]
    need(last-first == frames and info.get("warmth") and (allow_fixture or info.get("recorder_completed")), "incomplete route evidence")
    if named_windows:
        info["named_pool_group_counters"] = dict(sum((Counter(row) for row in named_windows), Counter()))
        info["named_pool_group_scope"] = "Entire process on sampled perf boundaries, including pre-route"
    if basic.get("graphics_sanity"):
        info["graphics_sanity"] = basic["graphics_sanity"]
    return info, first, last


def legacy(path):
    module = runpy.run_path(str(ROOT.parent / "resource-core-hybrid-player-frame-chain/frame_chain_report.py"))
    points = module["read_capture"](path)
    app = sorted((e.detail, e.start, e.end, 0, *(0 for _ in COUNTERS)) for e in points if e.name == "app-present")
    host = sorted((e.detail, e.start, int(bool(e.end)), 0, 0, 0) for e in points if e.name == "host-delivery")
    return app, host


def write_rows(path, values):
    origin, apps, hosts, work, deliveries = values
    by_frame = {x["frame"]: x for x in work}
    with gzip.open(path, "wt", encoding="utf-8", newline="") as handle:
        writer = csv.writer(handle, delimiter="\t")
        writer.writerow(("stream", "app_frame", "start_ns_relative", "end_ns_relative", "duration_ns",
                         "world_us", "gpu_completed_delta_ns", *COUNTERS))
        for kind, stream in (("app", apps), ("host_success", hosts)):
            for start, end, frame in stream:
                row = by_frame[frame] if kind == "app" else {}
                writer.writerow((kind, frame, start-origin, end-origin, end-start,
                                 *(row.get(k) for k in ("world_us", "gpu_completed_delta_ns", *COUNTERS))))
        for frame, time, shown, *_ in deliveries:
            if not shown:
                writer.writerow(("host_failed", frame, "", time-origin))


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("run", type=Path)
    cli.add_argument("--legacy-chain", type=Path, help="reuse a historical frame-chain capture")
    cli.add_argument("--out", type=Path)
    args = cli.parse_args()
    meta, first, last = load_routes(args.run, bool(args.legacy_chain))
    path = args.legacy_chain or args.run / "cadence.bin"
    if not path.is_file() and not args.legacy_chain:
        path = path.with_suffix(".bin.gz")
    data = legacy(path) if args.legacy_chain else read_capture(path)
    report, rows = score(*data, first, last)
    report.update(receipt=meta, workload_available=not args.legacy_chain,
                  definitions={
                      "host": "Successful unique present-call return observed by the renderer. Physical scan-out is outside capture.",
                      "rolling": "Full wall windows (end-width, end] at interval-entry/expiry edges, with complete interval charged to its later endpoint.",
                      "low_samples": "Fewer than 100 intervals. The p99 estimate depends on the worst one or two.",
                      "scope": "Synchronous replay; GPU-completed busy totals may become visible after the corresponding submission.",
                      "scale": "Native present-source extent and swapchain do not identify internal guest scene targets or a guest DRS decision.",
                  })
    output = args.out or args.run
    output.mkdir(parents=True, exist_ok=True)
    (output / "cadence-summary.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    write_rows(output / "cadence-intervals.tsv.gz", rows)
    if not args.legacy_chain and path.suffix != ".gz":
        raw = path.read_bytes()
        archive = path.with_suffix(".bin.gz")
        archive.write_bytes(gzip.compress(raw, compresslevel=6, mtime=0))
        need(gzip.decompress(archive.read_bytes()) == raw, "cadence archive failed round-trip")
        if archive.stat().st_size < path.stat().st_size:
            path.unlink()
    print(json.dumps({k:report[k] for k in ("application", "successful_host_call", "workload_totals",
                                            "app_whole_pass", "host_whole_pass")}, separators=(",", ":")))
    print(f"{len(report['missed_app_ids'])} scoped application IDs did not have a successful host-call receipt")


if __name__ == "__main__":
    main()
