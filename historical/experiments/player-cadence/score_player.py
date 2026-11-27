"""Decode presentation-only captures and compare them with the same binary's rich trace."""

import argparse
import json
import math
from pathlib import Path
import re
import runpy
from statistics import median
import struct
import sys


HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
sys.path.insert(0, str(MATCH))
from match_score import BUNDLE, CAD, END, distribution, movement_log, need, nx_score, sha, stress, validate_inputs
from match_skips import held_hitches, skips
from match_stutter import inspect_stutter

HEADER = struct.Struct("<8s4I")
APPLICATION = struct.Struct("<QQqQQII")
DELIVERY = struct.Struct("<QQIIII")
CAPACITY = 65536


def decode(data):
    need(len(data) >= HEADER.size, "Missing player cadence header")
    magic, apps, deliveries, overflow, events = HEADER.unpack_from(data)
    need(magic == b"NX2LIT1\0" and apps <= CAPACITY and deliveries <= CAPACITY and not overflow and not events,
         "Invalid or overflowed player cadence")
    middle = HEADER.size + apps * APPLICATION.size
    need(len(data) == middle + deliveries * DELIVERY.size, "Truncated player cadence")
    application = list(APPLICATION.iter_unpack(data[HEADER.size:middle]))
    host = list(DELIVERY.iter_unpack(data[middle:]))
    need(all(a[0] + 1 == b[0] and a[1] < b[1] and 0 <= a[2] <= b[2]
             for a, b in zip(application, application[1:])), "Application IDs or clocks lost continuity")
    need(all(row[2] in (0, 1) for row in host), "Invalid host delivery disposition")
    return application, host


def hitch_report(app, host, decisions, first, last):
    native = [(b[0], b[1] - a[1], b[3], b[4]) for a, b in zip(app, app[1:])]
    med = median(row[1] for row in native)
    slow = [row for row in native if row[1] > 1.5 * med]
    observed = [
        dict(app_frame=frame, application_ms=interval / 1e6, renderer_blocked_pipeline_ms=pipe / 1e6,
             renderer_blocked_translation_ms=xlate / 1e6)
        for frame, interval, pipe, xlate in slow if pipe + xlate >= min(.25 * interval, .5 * med)
    ]
    held = held_hitches(host, decisions, first, last)
    return dict(state="observed_compile_linked_hitch" if observed or held else "no_observed_compile_linked_hitch",
                slow_intervals=len(slow), slow_intervals_with_joined_diagnostics=len(slow),
                observed_count=len({row["app_frame"] for row in observed + held}),
                strongest_evidence=sorted(observed, key=lambda row: -row["application_ms"])[:12],
                held_delivery_hitches=held[:8])


def player_score(scene, log, capture):
    marks = re.findall(r"route cadence marker: (movement-(?:start|end)) frame=(\d+)", movement_log(log))
    need([kind for kind, _ in marks] == ["movement-start", "movement-end"], "Incomplete movement markers")
    status = re.findall(r"player cadence: app=(\d+) delivery=(\d+) overflow=0 complete=1", log)
    need(len(status) == 1, "Player cadence did not flush completely")
    first, last = (int(frame) for _, frame in marks)
    app, host = decode(BUNDLE["read_bytes"](capture))
    need(tuple(map(int, status[0])) == (len(app), len(host)), "Player cadence receipt counts disagree")
    scoped = [row for row in app if first <= row[0] <= last]
    need(len(scoped) > 1 and scoped[0][0] == first and scoped[-1][0] == last, "Movement falls outside capture")
    need(0 <= scoped[0][2] - 5_000_000 <= 250_000 and
         0 <= scoped[-1][2] - END[scene] * 1_000_000 <= 250_000, "Movement markers missed their world clock windows")
    need(all(row[1] > 0 and (row[5] == 0) == (row[6] == 0) for row in scoped), "Bad app clock or scene extent")
    dispositions = capture.with_name("cadence.bin.skips" + (".gz" if capture.suffix == ".gz" else ""))
    decisions = skips(BUNDLE["read_bytes"](dispositions))
    host_ids = {row[0] for row in host if first <= row[0] <= last}
    skipped_ids = {frame for frame in decisions if first <= frame <= last}
    need(not (host_ids & skipped_ids) and host_ids | skipped_ids == set(range(first, last + 1)),
         "Missing or ambiguous application disposition")
    need(sum(bool(row[2]) for row in host if first <= row[0] <= last) >= 2, "Incomplete successful delivery stream")
    scored, intervals = CAD["score"]([row[:3] + (0,) * 9 for row in scoped], host, first, last)
    scored["fps_distributions"] = {name: distribution([end - begin for begin, end, _ in rows])
        for name, rows in zip(("application", "successful_host_call"), intervals[1:3])}
    scored["stress_application"] = stress(scene, [(row[1], row[2]) for row in app])
    scored["route_qpc_bounds_ns"] = [scoped[0][1], scoped[-1][1]]
    extents = {}
    for *_, width, height in scoped[1:]:
        if width and height:
            key = f"{width}x{height}"
            extents[key] = extents.get(key, 0) + 1
    need(extents, "No sampled internal renderer extent")
    scored["diagnostics"] = dict(capture_mode="player", incomplete_data=[], observed_scene_gbuffer_candidates=extents,
        scene_extent_unobserved_intervals=last - first - sum(extents.values()),
        compile_stutter=hitch_report(scoped, host, decisions, first, last))
    return scored


def _archived(folder, name):
    raw = folder / name
    return raw if raw.is_file() else raw.with_name(raw.name + ".gz")


def inspect(folder):
    from aggregate_match import path_samples, shape
    reference = runpy.run_path(str(MATCH / "draw-reuse/score_run.py"))
    try:
        receipt = json.loads((folder / "run.json").read_bytes())
        scene = receipt["scene"]
        need(receipt.get("timing_scored") and receipt.get("exit_code") == 0 and receipt["engine"] == "nx",
             receipt.get("error", "Attempt did not complete"))
        env = receipt["control_environment"]
        lite = bool(env.get("NX2NAVI_PLAYER_CADENCE"))
        mode = "player" if lite else "rich"
        heavy = ("ROUTE_CADENCE", "ROUTE_CADENCE_WORK", "ROUTE_CADENCE_GPU", "ROUTE_CADENCE_WAITS",
                 "WRITER_PREFIX_TRACE", "TRACE")
        need(not lite or not any(env.get("NX2NAVI_" + k) for k in heavy), "Heavy flags present in player mode")
        need(not any(env.get("NX2NAVI_" + k) for k in ("PROFILE", "BIND_AUDIT", "FLIGHT", "FINITE_HANDLES_SHADOW",
             "REPLAY_ROUTE_ATTRIBUTION")), "Additional recording mode was enabled")
        log = BUNDLE["read_bytes"](_archived(folder, "game.log")).decode("utf-8", errors="replace")
        capture = _archived(folder, "cadence.bin")
        report = player_score(scene, log, capture) if lite else nx_score(scene, log, capture)
        expected = receipt["metrics"]
        need(all(report[key] == expected[key] for key in ("first_present", "last_present", "route_wall_ns",
                 "fps_distributions", "diagnostics")), "Receipt disagrees with capture")
        stutter = (report["diagnostics"]["compile_stutter"] if lite else
                   inspect_stutter(scene, "nx", folder, log, report))
        if stutter["state"] != "no_observed_compile_linked_hitch":
            return dict(status=stutter["state"], scene=scene, mode=mode, stutter=stutter,
                        run=str(folder))
        fixtures = validate_inputs(scene)
        spawn = receipt["position_review"]
        graphics = {name: match[0] if (match := re.search(pattern, log, re.I)) else None
                    for name, pattern in reference["GRAPHICS"].items()}
        settings = next((line for line in log.splitlines() if "cfg: nx2navi.ini sets:" in line), "")
        cache = re.search(r"library reuse: terminal ([\w-]+)", log)
        checks = {
            "protected_inputs": receipt.get("protected_fixtures_verified_after") is True and
                (receipt["route_sha256"], receipt["save_sha256"]) ==
                (fixtures["route_sha256"], fixtures["input_save_sha256"]),
            "personal_state": receipt.get("personal_profiles_and_settings_unchanged") is True,
            "foreground": bool(receipt.get("verified_foreground")),
            "no_competition": receipt.get("overlapping_processes") == [],
            "spawn": spawn["spawn_difference_m"] <= .2,
            "settings": receipt["settings_sha256"] == sha(MATCH / "settings/nx2navi.ini"),
            "graphics": all(graphics.values()) and all(option in settings for option in
                ("framegen = off", "fsr4_fg = 0", "dlss_before_bloom = 1", "replay_async = 0")) and
                {tuple(size) for size in report["native_present_source_sizes"]} == {(3440, 1440)},
            "prebuild": bool(receipt.get("startup_prebuild")) and
                receipt["startup_prebuild"]["remaining"] == 0 and receipt["startup_prebuild"]["failed"] == 0,
            "operator_included": not (folder / "excluded.txt").exists(),
        }
        failures = [name for name, passed in checks.items() if not passed]
        return dict(status="measured" if not failures else "unmatched", failures=failures, scene=scene, mode=mode,
            run=str(folder), exe=receipt["exe_sha256"], route=receipt["route_sha256"], save=receipt["save_sha256"],
            uid=receipt["source_uid_sha256"], settings=settings, settings_sha256=receipt["settings_sha256"],
            graphics=graphics, cache=cache[1] if cache else None, stutter=stutter, spawn=spawn["spawn_xyz"],
            controls={key: env.get("NX2NAVI_" + key) for key in
                      ("INPUT", "ASSUME_FOCUS", "PIPE_PREBUILD", "PREWARM_FULL", "SHADER_CACHE", "DBG_TEST")},
            path=shape(path_samples("nx", folder, log, report)), visual=reference["visual"](folder),
            extents=report["diagnostics"]["observed_scene_gbuffer_candidates"],
            distributions=report["fps_distributions"], stress=report["stress_application"],
            route_seconds=report["route_wall_ns"] / 1e9,
            frames=[report["first_present"], report["last_present"]])
    except (OSError, ValueError, KeyError, IndexError, struct.error) as error:
        return dict(status="incomplete_data", reason=str(error), run=str(folder))


def compare(rich, player):
    result = dict(status="incomplete_data", rich=rich, player=player)
    if rich["status"] != "measured" or player["status"] != "measured":
        return result
    same = {key: rich[key] == player[key] for key in
            ("scene", "exe", "route", "save", "uid", "settings", "settings_sha256", "cache", "controls")}
    same["mode"] = rich["mode"] == "rich" and player["mode"] == "player"
    same["graphics"] = all(
        bool(rich["graphics"][key]) == bool(player["graphics"][key]) if key == "before_bloom" else
        rich["graphics"][key] == player["graphics"][key] for key in rich["graphics"]
    ) and set(rich["extents"]) == set(player["extents"])
    same["spawn"] = math.dist(rich["spawn"], player["spawn"]) <= .2
    envelope = (rich["path"]["largest_checkpoint_spacing_m"] + player["path"]["largest_checkpoint_spacing_m"]
                + .1 * math.sqrt(3))
    separation = max(math.dist(a, b) for a, b in zip(rich["path"]["waypoints"], player["path"]["waypoints"], strict=True))
    length_delta = player["path"]["path_length_m"] - rich["path"]["path_length_m"]
    same["path"] = separation <= envelope and abs(length_delta) <= 2 * envelope
    same["visual"] = all(x["visual"]["state"] == "passed" for x in (rich, player))
    result.update(status="diagnostic_pair" if all(same.values()) else "unmatched",
                  failures=[key for key, matches in same.items() if not matches],
                  max_separation_m=separation, sampling_envelope_m=envelope, length_delta_m=length_delta,
                  warm_cache_validated=all(x["cache"] == "sample-reused" for x in (rich, player)))
    if result["status"] == "diagnostic_pair":
        fields = {"mean": "average_fps", "p50": "median_fps", "p95": "p5_low_fps",
                  "p99": "p1_low_fps", "p999": "p0_1_low_fps"}
        result["player_minus_rich_ms"] = {
            key: {label: 1000 / player["distributions"][key][fps] - 1000 / rich["distributions"][key][fps]
                  for label, fps in fields.items()} for key in rich["distributions"]}
        result["player_minus_rich_ms"]["stress_application"] = {
            label: 1000 / player["stress"][fps] - 1000 / rich["stress"][fps] for label, fps in fields.items()}
    return result


if __name__ == "__main__":
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument("rich", type=Path)
    args.add_argument("player", type=Path, nargs="?")
    options = args.parse_args()
    first = inspect(options.rich)
    print(json.dumps(compare(first, inspect(options.player)) if options.player else first, indent=2))
