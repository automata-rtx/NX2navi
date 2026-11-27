"""Qualify completed checkpoint runs against the archived WIP27 movement and graphics."""

import argparse
import gzip
import json
import math
from pathlib import Path
import re
from statistics import median
import sys

HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
sys.path[:0] = [str(HERE), str(MATCH)]

from aggregate_match import path_samples, shape
from match_score import BUNDLE, END, movement_log, sha
from match_skips import skips
from score_delivery import capture_frames, compressed, delivery_rows, distribution, marker_bounds


SLOW = re.compile(r"slow frame (\d+): ([\d.]+) ms; blocked pipeline ([\d.]+) xlate ([\d.]+)([^\n]*)")
WORST = re.compile(r"worst frame (\d+): ([\d.]+) ms; shader translation ([\d.]+), pipeline build ([\d.]+)")
BACKGROUND = re.compile(r"pipeline creates ([\d.]+) ms \(\d+, [\d.]+ MiB, longest ([\d.]+) ms\)")
READY = re.compile(r"prewarm: (\d+) records in .*?: (\d+) pipelines built, (\d+) left to build in the background, "
                   r"(\d+) failed, (\d+) already built, (\d+) dropped")
PINS = {
    "next0-diagnostic": "e7d0435138f679566bf2ae462123fedf393f42faee376f77b475bc42d43efa89",
    "next0-production": "e37b55a411b5633198972188447f672063d033f3f6b389fbefeeecb26ff2560e",
    "wip27": "7d0295a4a3ac897f03dec25c4daccf2f1680990ba65638b725656a6b57b4d324",
}


def read_log(folder):
    path = compressed(folder / "game.log")
    with (gzip.open if path.suffix == ".gz" else open)(path, "rt", encoding="utf-8", errors="replace") as handle:
        return handle.read()


def read_json(path):
    return json.loads(path.read_bytes())


def graphics(log, run):
    ini = re.findall(r"cfg: nx2navi\.ini sets: ([^\n]+)", log)
    effective = dict(re.findall(r"(\w+) = ([^,]+)", ini[-1])) if ini else {}
    env = run.get("environment", run.get("control_environment", {}))
    for key in ("framegen", "fsr4_fg", "perf_overlay", "fps_limit", "reflex", "replay_async", "replay_pipe"):
        if (override := env.get("NX2NAVI_" + key.upper())) is not None:
            effective[key] = str(override)
    normalized = movement_log(log)
    start = re.search(r"route cadence marker: movement-start frame=\d+", normalized)
    end = re.search(r"route cadence marker: movement-end frame=\d+", normalized)
    before = normalized[:start.start()] if start else normalized
    during = normalized[start.start():end.start()] if start and end else ""

    def active(pattern):
        initial = re.findall(pattern, before)
        return initial[-1:] + re.findall(pattern, during)

    def last(pattern):
        return next(iter(re.findall(pattern, log)[-1:]), None)

    output = last(r"gfx: window (\d+x\d+) at DPI \d+, swapchain (\d+x\d+)")
    feature = last(r"DLSS feature created at (\d+x\d+) -> (\d+x\d+), quality value (\d+), preset (\w+)")
    active_outputs = active(r"gfx: window (\d+x\d+) at DPI \d+, swapchain (\d+x\d+)")
    active_features = active(r"DLSS feature created at (\d+x\d+) -> (\d+x\d+), quality value (\d+), preset (\w+)")
    bloom = last(r"before bloom on (\d+) of (\d+) reconstructed frames; \d+ tonemapped at output size; "
                 r"scene (\d+x\d+), tonemap (\d+x\d+), output (\d+x\d+)")
    scale = last(r"widescreen: render scale (\d+)% of the picture \(the game's dynamic resolution off\)")
    mode = last(r"gfx: present mode (\w+)")
    anisotropy = last(r"vk: anisotropic filtering: (\d+)x")
    adapter = last(r"vk: using gpu \d+: ([^\n]+)")
    driver = last(r'driver NVIDIA "([^"]+)"')
    fg = (effective.get("framegen") == "off" and effective.get("fsr4_fg") in ("0", "off") and
          not re.search(r"(?:DLSS|FSR)[^\n]{0,30}frame generation (?:enabled|active)", log, re.I))
    checks = {
        "output": bool(active_outputs) and set(active_outputs) == {("3440x1440", "3440x1440")},
        "dlss_quality_k": bool(active_features) and set(active_features) == {("2294x960", "3440x1440", "2", "K")},
        "fixed_scale": scale == "67",
        "before_bloom": bool(bloom and bloom[0] == bloom[1] and int(bloom[0]) and
                             bloom[2:] == ("2294x960", "3440x1440", "3440x1440")),
        "immediate": mode == "immediate",
        "fg_off": fg,
        "aniso_16x": anisotropy == "16",
        "adapter_5090": bool(adapter and "RTX 5090" in adapter),
        "unlimited": "frame rate: unlimited (the game steps by the clock)" in log,
        "overlay_off": effective.get("perf_overlay") == "off",
        "synchronous": effective.get("replay_async") == effective.get("replay_pipe") == "0",
    }
    return dict(checks=checks, output=output, dlss=feature, bloom=bloom, fixed_scale_percent=scale, present_mode=mode,
                adapter=adapter, driver=driver, aniso=anisotropy,
                config={k: effective.get(k) for k in ("framegen", "fsr4_fg", "perf_overlay", "replay_async", "replay_pipe")},
                fg_evidence="Effective config and absence of an activation line. No scan-out observation.")


def startup(log):
    match = READY.findall(log)
    fields = ("requests", "built", "outstanding", "failed", "already_built", "dropped")
    row = dict(zip(fields, map(int, match[-1]))) if match else {}
    hits = re.findall(r"pipeline-cache\.bin hits after the boot prewarm: pipelines (\d+) of (\d+)", log)
    terminal = re.findall(r"library reuse: terminal ([\w-]+)", log)
    return dict(**row, driver_cache_hits=list(map(int, hits[-1])) if hits else None,
                terminal=terminal[-1] if terminal else None,
                completed_without_failed_or_outstanding=bool(row and not (row["failed"] or row["outstanding"])),
                note="Reported cache hits and prewarm completion do not prove all movement pipelines were resident.")


def compare_path(current, baseline):
    delta = [math.dist(a, b) for a, b in zip(current["waypoints"], baseline["waypoints"])]
    tolerance = current["largest_checkpoint_spacing_m"] + baseline["largest_checkpoint_spacing_m"] + .1 * math.sqrt(3)
    return dict(consistent=delta[0] <= .2 and max(delta) <= tolerance and
                abs(current["path_length_m"] - baseline["path_length_m"]) <= 2 * tolerance,
                max_separation_m=max(delta), start_separation_m=delta[0], endpoint_separation_m=delta[-1],
                combined_checkpoint_spacing_and_rounding_m=tolerance, archived_path_m=baseline["path_length_m"])


def recorded_path(folder, log):
    text = movement_log(log)
    marker = re.compile(r"route cadence marker: movement-(start|end) frame=\d+")
    position = re.compile(r"debug: tick (\d+): p = .*?; player [-\d.]+ [-\d.]+ [-\d.]+")
    matches = list(marker.finditer(text))
    if [m[1] for m in matches] != ["start", "end"]:
        raise ValueError("Movement markers are missing or repeated in the coordinate trace.")
    before = position.findall(text[:matches[0].start()])
    during = position.findall(text[matches[0].end():matches[1].start()])
    after = position.findall(text[matches[1].end():])
    points = path_samples("nx", folder, log, {})
    return dict(samples_before=bool(before), samples_during=len(during), samples_after=bool(after),
                bracketed=bool(before and after and len(during) > 1),
                latest_tick=int((after or during or before)[-1]) if before or during or after else None,
                shape=shape(points) if len(points) > 1 and any(p != points[0] for p in points[1:]) else None)


def route_work(log, first, last):
    pattern = r"perf: frame (\d+): interval avg ([\d.]+) ms[^\n]*render busy avg ([\d.]+) ms; replay avg ([\d.]+) ms"
    rows = [[float(interval), float(busy), float(replay)] for frame, interval, busy, replay in re.findall(pattern, log)
            if first <= int(frame) - 60 and int(frame) <= last]
    fixture = movement_log(log)
    start = fixture.index("route cadence marker: movement-start")
    end = fixture.index("route cadence marker: movement-end", start)
    groups = [float(n) for n in re.findall(r"replay workers: per submission ([\d.]+) groups", fixture[start:end])]
    return dict(interior_periodic_windows=len(rows), window_median_interval_ms=median(r[0] for r in rows) if rows else None,
                window_median_render_busy_ms=median(r[1] for r in rows) if rows else None,
                window_median_replay_ms=median(r[2] for r in rows) if rows else None,
                worker_reports=len(groups), reports_with_worker_groups=sum(n > 0 for n in groups),
                note="Periodic app-frame window medians and per-submission worker reports. They do not isolate ownership cost.")


def captures(folder, first, last):
    compact = compressed(folder / "frames.bin")
    cadence = compressed(folder / "cadence.bin")
    delivery = compressed(folder / "delivery.tsv")
    app, qpc, rich_host = [], None, None
    if compact.is_file():
        app = capture_frames(compact)
    elif cadence.is_file():
        rows, rich_host, _ = BUNDLE["read_capture"](cadence)
        app = [(b[0], b[1] - a[1], b[2]) for a, b in zip(rows, rows[1:])]
        scope = [r for r in rows if first <= r[0] <= last]
        if scope and (scope[0][0], scope[-1][0]) == (first, last):
            qpc = [scope[0][1], scope[-1][1]]
    sampled = [row for row in app if first <= row[0] <= last]
    if sampled and ([r[0] for r in sampled] != list(range(first, last + 1)) or
                    any(r[1] <= 0 for r in sampled) or
                    any(a[2] > b[2] for a, b in zip(sampled, sampled[1:]))):
        raise ValueError("Application clock has a gap, invalid interval, or reset in movement.")
    rows = [(f, end, shown) for f, _, _, end, shown in delivery_rows(delivery)] if delivery.is_file() else []
    host = [r for r in rows if first <= r[0] <= last]
    if host and rich_host is not None and host != [tuple(r[:3]) for r in rich_host if first <= r[0] <= last]:
        raise ValueError("Native delivery disagrees with rich cadence in the scored window.")
    host_clock = "native delivery TSV" if rows else "rich cadence" if rich_host is not None else None
    if not rows and rich_host is not None:
        host = [tuple(r[:3]) for r in rich_host if first <= r[0] <= last]
    successful = [r for r in host if r[2]]
    delivery_qpc = [successful[0][1], successful[-1][1]] if successful and (
        successful[0][0], successful[-1][0]) == (first, last) else None
    return sampled, successful, dict(clock=host_clock, qpc_ns=delivery_qpc, app_qpc_ns=qpc,
        successful=len(successful), failed=[f for f, _, shown in host if not shown],
        missing=sorted(set(range(first, last + 1)) - {r[0] for r in host}) if host_clock else None,
        scores=distribution([b[1] - a[1] for a, b in zip(successful, successful[1:])]) if delivery_qpc else None)


def stutter(folder, log, app, host, first, last):
    logs = {int(i): (float(d), float(p), float(x), "") for i, d, x, p in WORST.findall(log)}
    logs.update({int(i): (float(d), float(p), float(x), other) for i, d, p, x, other in SLOW.findall(log)})
    decisions = {}
    skip_file = compressed(folder / "cadence.bin.skips")
    if skip_file.is_file():
        decisions.update(skips(BUNDLE["read_bytes"](skip_file)))
    for frame, draws in re.findall(r"present: frame (\d+) held back, (\d+) draws skipped", log):
        decisions.setdefault(int(frame), ("pending draws hold", int(draws)))
    pending = {f for f, row in decisions.items() if first < f <= last and row[0] == "pending draws hold"}
    app_ms = {f: ms / 1e6 for f, ms, _ in app if f > first}
    host_ms = [(a[0], b[0], (b[1] - a[1]) / 1e6) for a, b in zip(host, host[1:])]
    app_median = median(app_ms.values()) if app_ms else None
    host_median = median(ms for _, _, ms in host_ms) if host_ms else None
    findings = {}
    app_slow = {f for f, d in app_ms.items() if d > 1.5 * app_median} if app_median else set()
    candidate_frames = set(app_slow)
    unclassified_delivery_gaps = []
    for lo, hi, gap in host_ms:
        if gap > 1.5 * host_median:
            candidate_frames.update(range(lo + 1, hi + 1))
            if pending.intersection(range(lo + 1, hi)):
                findings[hi] = dict(kind="explicit_pending_draw_hold", host_gap_ms=gap)
            elif any(f not in decisions for f in range(lo + 1, hi)):
                unclassified_delivery_gaps.append(dict(after=lo, before=hi, interval_ms=gap))
    for frame in sorted(candidate_frames):
        if frame in findings:
            continue
        row = logs.get(frame)
        measured = app_ms.get(frame)
        if row is None or (measured and abs(row[0] - measured) > max(.3, .01 * measured)):
            findings[frame] = dict(kind="missing_or_disagreeing_frame_evidence", application_ms=measured)
            continue
        d, pipeline, shader, concurrent = row
        if pipeline + shader >= min(.25 * d, .5 * (app_median or host_median)):
            findings[frame] = dict(kind="material_synchronous_compile", application_ms=d,
                                   pipeline_ms=pipeline, translation_ms=shader)
        elif bg := BACKGROUND.search(concurrent):
            findings[frame] = dict(kind="unresolved_background_compile", application_ms=d,
                                   any_thread_pipeline_ms=float(bg[1]), longest_create_ms=float(bg[2]))
        else:
            findings[frame] = dict(kind="no_material_compile_in_frame_log", application_ms=d)
    names = ("material_synchronous_compile", "explicit_pending_draw_hold", "unresolved_background_compile",
             "missing_or_disagreeing_frame_evidence", "no_material_compile_in_frame_log")
    groups = {name: [dict(frame=f, **v) for f, v in sorted(findings.items()) if v["kind"] == name] for name in names}
    held = groups["explicit_pending_draw_hold"]
    synchronous = [row for row in groups["material_synchronous_compile"] if row["frame"] in app_slow]
    missing_app = [row["frame"] for row in groups["missing_or_disagreeing_frame_evidence"] if row["frame"] in app_slow]
    observed = bool(synchronous or held)
    complete = bool(app_median and not missing_app)
    historical = dict(observed_compile_linked_hitch=observed, application_coverage_complete=complete,
                      slower_application_intervals=len(app_slow), missing_application_frame_ids=missing_app[:12],
                      synchronous_hitches=len(synchronous), explicit_pending_hold_hitches=len(held),
                      pending_hold_tape=skip_file.is_file(),
                      state="observed_compile_linked_hitch" if observed else
                            "no_observed_compile_linked_hitch" if complete else "unresolved_slow_frame_coverage")
    async_only = groups["unresolved_background_compile"]
    windows = [(int(i), int(n)) for i, n in re.findall(r"perf: frame (\d+): [^\n]*draws skipped pending (\d+)", log)]
    interior = [(i, n) for i, n in windows if first <= i - 60 and i <= last]
    return dict(application_median_ms=app_median, native_delivery_median_ms=host_median, historical=historical,
                stricter_async=dict(ambiguous_background_overlap_count=len(async_only),
                    unclassified_slow_delivery_gap_count=len(unclassified_delivery_gaps),
                    unclassified_delivery_examples=unclassified_delivery_gaps[:6]),
                coverage=dict(application=len(app_ms), native_delivery=len(host_ms), slow_candidates=len(candidate_frames)),
                counts={name: len(rows) for name, rows in groups.items()},
                examples={name: sorted(rows, key=lambda r: -(r.get("application_ms") or r.get("host_gap_ms") or 0))[:6]
                          for name, rows in groups.items() if rows},
                hold_count=sum(first < f <= last for f in decisions),
                hold_examples=[dict(frame=f, reason=r, skipped_draws=n) for f, (r, n) in
                               sorted(decisions.items()) if first < f <= last][:12],
                explicit_hold_coverage=skip_file.is_file(),
                skipped_draws_periodic=dict(complete_interior_60_frame_windows=len(interior),
                    pending_draws=sum(n for _, n in interior) if interior else None),
                rule="A 1.5× median interval and synchronous compile of at least 25% of interval or half the median. "
                     "Any-thread pipeline times show overlap only. Missing host calls alone do not identify a hold.")


def qualify(folder, reference_dirs, strict_async=False):
    run = read_json(folder / "run.json")
    scene = run["scene"]
    log = read_log(folder)
    (first, start), (last, end) = marker_bounds(log)
    if not first < last:
        raise ValueError("Movement frame bounds are unordered.")
    errors, pending, limits = [], [], []
    checks = graphics(log, run)
    boot = startup(log)
    path = recorded_path(folder, log)
    app, host, delivery = captures(folder, first, last)
    saved_frame_bounds = run.get("frames")
    if saved_frame_bounds is not None and saved_frame_bounds != [first, last]:
        errors.append("Run receipt disagrees with native movement markers.")
    if abs(start - 5) > .2 or abs(end - END[scene]) > .2 or (app and (
            abs(app[0][2] / 1e6 - 5) > .25 or abs(app[-1][2] / 1e6 - END[scene]) > .25)):
        errors.append("Measured world bounds disagree with the protected movement window.")
    if run.get("exe_sha256") != PINS.get(run.get("arm", "wip27")):
        errors.append("Executable is outside the pinned test arms.")
    if run.get("exit_code") != 0 or run.get("error") or "FATAL:" in log:
        errors.append("Incomplete or failed game execution.")
    if run.get("arm") and not (run.get("foreground") and run.get("personal_files_unchanged") and run.get("saves_verified")):
        errors.append("Foreground or protected-file verification failed.")
    differences = [k for k, yes in checks["checks"].items() if not yes]
    if differences:
        errors.append("Runtime graphics or presentation evidence missing or mismatched: " + ", ".join(differences))
    if not boot["completed_without_failed_or_outstanding"] or not (boot["driver_cache_hits"] or [0])[0]:
        pending.append("Startup completion and positive pipeline cache use were not both confirmed.")
    if boot.get("dropped"):
        limits.append("Some startup pipeline records were unavailable.")
    pairs = []
    def saves(row):
        return {k.replace("\\", "/"): value for k, value in row.get("save_sha256", {}).items()}
    for ref in reference_dirs:
        baseline = read_json(ref / "run.json")
        if baseline.get("scene") != scene or baseline.get("exe_sha256") != PINS["wip27"]:
            raise ValueError(f"Wrong pinned WIP27 reference for {scene}: {ref}")
        old_log = read_log(ref)
        old_graphics = graphics(old_log, baseline)
        identity = (saves(run) == saves(baseline) and bool(saves(run)) and
                    run.get("route_sha256") == baseline.get("route_sha256") and
                    run.get("settings_sha256") == baseline.get("settings_sha256"))
        old_path = recorded_path(ref, old_log)
        paired = compare_path(path["shape"], old_path["shape"]) if (
            path["bracketed"] and old_path["bracketed"] and path["shape"] and old_path["shape"]) else dict(consistent=None)
        (old_first, _), (old_last, _) = marker_bounds(old_log)
        pairs.append(dict(reference=ref.parent.name, save_route_settings_match=identity,
                          driver_matches=bool(checks["driver"] and checks["driver"] == old_graphics["driver"]),
                          graphics=old_graphics, route_work=route_work(old_log, old_first, old_last),
                          recorded_path_bracketed=old_path["bracketed"], **paired))
    matching_controls = [p for p in pairs if p["save_route_settings_match"] and p["driver_matches"] and
                         all(p["graphics"]["checks"].values())]
    if not matching_controls:
        errors.append("Recorded controls or effective settings differ from every pinned WIP27 reference.")
    elif not any(p["consistent"] is not None for p in matching_controls):
        pending.append("The position trace does not bracket both movement markers in a matching pair.")
    elif not any(p["consistent"] for p in matching_controls):
        errors.append("The fully bracketed trajectory differs from every matching WIP27 reference.")
    qpc = delivery["qpc_ns"]
    competitors = run.get("competitors", run.get("process_samples_with_competition"))
    overlap = None
    if isinstance(competitors, list) and qpc:
        overlap = [row for row in competitors if isinstance(row, list) and len(row) == 2 and
                   isinstance(row[0], int) and qpc[0] <= row[0] <= qpc[1]]
        if overlap:
            errors.append("A competing process was recorded during native scored delivery.")
    else:
        pending.append("Native delivery bounds and process samples could not both be joined.")
    if delivery["scores"] is None:
        pending.append("Scored endpoints lack native delivery coverage.")
    timing = stutter(folder, log, app, host, first, last)
    if timing["historical"]["observed_compile_linked_hitch"]:
        errors.append("A material compile-linked hitch was observed.")
    if not timing["historical"]["application_coverage_complete"]:
        pending.append("Historical compile gate lacks joined application evidence for one or more intervals.")
    if timing["stricter_async"]["unclassified_slow_delivery_gap_count"]:
        pending.append("Some slow native delivery gaps lack an explanation for omitted application frame IDs.")
    if timing["stricter_async"]["ambiguous_background_overlap_count"]:
        ambiguity = "Any-thread pipeline creation overlaps slow intervals. Synchronous compile causality is unproven."
        (pending if strict_async else limits).append(ambiguity)
    if not timing["historical"]["pending_hold_tape"]:
        limits.append("No explicit frame disposition tape. Only logged hold decisions are attributable.")
    if not timing["coverage"]["application"]:
        limits.append("No per-frame application clock. Compile evidence uses native delivery gaps and frame logs.")
    visual_path = folder / "visual-review.json"
    visual = read_json(visual_path) if visual_path.is_file() else None
    if visual and visual.get("run_sha256") == sha(folder / "run.json") and visual.get("passed") is False:
        errors.append("The reviewed movement or camera image was rejected.")
    reviewed = bool(visual and visual.get("run_sha256") == sha(folder / "run.json") and visual.get("passed") is True and
                    visual.get("entry") and visual.get("movement") and
                    all((folder / f"visual-{view}.png").is_file() for view in ("entry", "movement")))
    if not reviewed and (folder / "formal-review.json").is_file() and (folder / "formal-receipt.json").is_file():
        review = read_json(folder / "formal-review.json")
        receipt = read_json(folder / "formal-receipt.json")
        files = receipt.get("files", {})
        reviewed = bool(review.get("seal_sha256") == sha(folder / "formal-receipt.json") and review.get("passed") is True and
                        review.get("entry") and review.get("movement") and all(
                            (folder / name).is_file() and sha(folder / name) == files.get(name)
                            for name in ("run.json", "visual-entry.png", "visual-movement.png")))
    if not reviewed:
        pending.append("Entry and movement camera review is pending.")
    if run.get("label", "").startswith("warm-"):
        pending.append("Warm-up is outside scored attempts.")
    if path["shape"]:
        track = path["shape"]
        path["shape"] = {**{k: v for k, v in track.items() if k != "waypoints"},
                         "start": track["waypoints"][0], "end": track["waypoints"][-1]}
    return dict(status="rejected" if errors else "provisional" if pending else "qualified", scene=scene,
        arm=run.get("arm", "wip27"), errors=errors, pending=pending, limits=limits, frames=[first, last], world_seconds=[start, end],
        movement=dict(path=path, references=pairs, recorded_camera_review=reviewed),
        graphics=checks, startup=boot, delivery=delivery, route_work=route_work(log, first, last),
        competing_processes=dict(samples=len(competitors) if isinstance(competitors, list) else None,
                                 joined_overlap=len(overlap) if overlap is not None else None),
        stutter=timing, strict_async_gate=strict_async,
        application_score=distribution([r[1] for r in app[1:]]) if len(app) > 1 else None,
        scope="Host return timing and a sparse spatial route comparison. Camera path between images, "
              "physical scan-out, and equivalence of individual renderer effects remain unmeasured.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--reference", type=Path, action="append")
    parser.add_argument("--strict-async", action="store_true")
    args = parser.parse_args()
    try:
        scene = read_json(args.folder / "run.json")["scene"]
        references = args.reference or sorted((MATCH / "runs").glob(f"scored-wip27-7d0295a4a3-*/nx-{scene}"))
        print(json.dumps(qualify(args.folder, references, args.strict_async), indent=2))
    except (OSError, ValueError, KeyError, RuntimeError) as error:
        parser.exit(2, f"{error}\n")
