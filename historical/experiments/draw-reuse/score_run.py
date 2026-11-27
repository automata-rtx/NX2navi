"""Recheck and compare completed WIP 15/16 diagnostic captures without launching the game."""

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
sys.path.insert(0, str(MATCH))
from aggregate_match import path_samples, shape
from match_score import BUNDLE, END, nx_score, sha, validate_inputs
from match_stutter import inspect_stutter

WORK = ("named_plan_ns", "named_install_ns", "draw_prepare_excluding_named_ns", "declare_ns",
        "named_plan_calls", "named_install_calls", "draw_prepare_calls", "declare_calls",
        "all_prepared_cells", "material_lookups", "dirty_address", "descriptor_log_writes")
REUSE = ("address_callbacks", "address_reused", "source_reads", "source_leases_reused",
         "address_events", "address_visits", "shared_choices", "address_ns")
RETAINED = ("candidates", "hits", "bytes", "authority", "sampled_hits", "sampled_misses", "hit_ns", "miss_ns")
GRAPHICS = {
    "device": r"vk: using gpu \d+: NVIDIA GeForce RTX 5090",
    "driver": r'driver NVIDIA "[^"]+"',
    "output": r"gfx: window 3440x1440[^\n]*swapchain 3440x1440",
    "immediate": r"gfx: present mode immediate",
    "unlimited": r"frame rate: unlimited",
    "quality_k": r"DLSS feature created at (?:229[0-9]|230[0-9])x960 -> 3440x1440, quality value 2, preset K",
    "aniso_16x": r"anisotropic filtering: 16x",
    "before_bloom": r"before bloom on [1-9]\d* of [1-9]\d* reconstructed",
}
CONTROLS = ("INPUT", "ASSUME_FOCUS", "PIPE_PREBUILD", "ROUTE_CADENCE_GPU", "ROUTE_CADENCE_WORK",
            "TRACE", "PERF_SLOW_MS", "WRITER_PREFIX_TRACE", "PROFILE_REPLAY", "PROFILE_RAW", "PROFILE_FRAMES")


def read_json(path):
    return json.loads(path.read_bytes())


def counter_rows(log, tag, fields, frames):
    rows = {}
    for payload in re.findall(r"resource-core " + re.escape(tag) + r" ([^\r\n]+)", log):
        row = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", payload)}
        frame = row["frame"]
        if not frames[0] <= frame <= frames[1]:
            continue
        if rows and (frame <= next(reversed(rows)) or
                     any(row[key] < rows[next(reversed(rows))][key] for key in fields)):
            raise ValueError(f"{tag} reset or repeated a frame")
        rows[frame] = {key: row[key] for key in fields}
    return rows


def counter_window(rows, frames=None):
    available = list(rows if frames is None else frames)
    if len(available) < 2:
        return None
    first, last = available[0], available[-1]
    totals = {key: rows[last][key] - count for key, count in rows[first].items()}
    return dict(frames=[first, last], frame_count=last - first, reports=len(available), totals=totals,
                per_frame={key: count / (last - first) / (1e6 if key.endswith("_ns") else 1)
                           for key, count in totals.items()})


def retention(log, frames):
    reuse = counter_rows(log, "reuse totals", REUSE, frames)
    retained = counter_rows(log, "retained CPU sample", RETAINED, frames)
    common = sorted(reuse.keys() & retained.keys())
    result = {"reuse": counter_window(reuse), "retained": counter_window(retained, common)}
    if result["retained"] is None:
        return result
    scope = result["retained"]
    t = scope["totals"]
    reads = counter_window(reuse, common)["totals"]["source_reads"]
    if t["hits"] + t["bytes"] + t["authority"] != t["candidates"] or t["candidates"] > reads:
        raise ValueError("Retained CPU source subcounts disagree with route counters")
    if t["sampled_hits"] > t["hits"] or t["sampled_misses"] > t["bytes"] + t["authority"]:
        raise ValueError("Retained CPU timed subcounts exceed observed outcomes")
    scope.update(source_reads=reads,
                 hit_pct_of_source_reads=100 * t["hits"] / reads if reads else None,
                 hit_pct_of_candidates=100 * t["hits"] / t["candidates"] if t["candidates"] else None,
                 byte_refusal_pct_of_candidates=100 * t["bytes"] / t["candidates"] if t["candidates"] else None,
                 sampled_hit_mean_ns=t["hit_ns"] / t["sampled_hits"] if t["sampled_hits"] else None,
                 sampled_miss_mean_ns=t["miss_ns"] / t["sampled_misses"] if t["sampled_misses"] else None)
    return result


def visual(folder):
    screenshot = folder / "visual-entry.png"
    review = folder / "visual-review.json"
    image_hash = sha(screenshot) if screenshot.is_file() else None
    if review.is_file():
        verdict = read_json(review)
        matched = (verdict.get("run_sha256") == sha(folder / "run.json") and verdict.get("phase") == "entry" and
                   bool(verdict.get("evidence")) and bool(verdict.get("images", {}).get(screenshot.name)) and
                   (image_hash is None or verdict["images"][screenshot.name] == image_hash))
        if not matched or not isinstance(verdict.get("passed"), bool):
            return dict(state="invalid_review")
        return dict(state="passed" if verdict["passed"] else "rejected", evidence=verdict["evidence"])
    return dict(state="review_pending" if image_hash else "missing", image_sha256=image_hash)


def summarize(folder):
    folder = Path(folder)
    receipt = read_json(folder / "run.json")
    scene = receipt["scene"]
    row = dict(run=str(folder), scene=scene, exe=receipt["exe_sha256"],
               route=receipt.get("route_sha256"), save=receipt.get("save_sha256"),
               source_uid=receipt.get("source_uid_sha256"), settings=receipt.get("settings_sha256"))
    if receipt.get("timing_scored") is not True or receipt.get("exit_code") != 0:
        return row | dict(status="unscored", exit_code=receipt.get("exit_code"), reason=receipt.get("error"))
    if scene not in END or receipt["engine"] != "nx":
        raise ValueError(f"Not an NX Field or Kokiri receipt: {folder}")
    with gzip.open(folder / "game.log.gz", "rt", encoding="utf-8", errors="replace") as handle:
        log = handle.read()
    metrics = nx_score(scene, log, folder / "cadence.bin.gz")
    published = receipt["metrics"]
    for key in ("first_present", "last_present", "route_wall_ns", "fps_distributions", "diagnostics"):
        if metrics[key] != published[key]:
            raise ValueError(f"Decoded {key} differs from the receipt: {folder}")
    frames = [metrics["first_present"], metrics["last_present"]]
    nt = metrics["fps_distributions"]
    counts = metrics["diagnostics"]["work_total_exclusive_ns"]
    app, delivered = nt["application"], nt["successful_host_call"]
    work = {key: counts[key] for key in WORK}
    settings = {key: m[0] if (m := re.search(pattern, log, re.I)) else None for key, pattern in GRAPHICS.items()}
    cfg = next((line for line in log.splitlines() if "cfg: nx2navi.ini sets:" in line), None)
    cache = re.search(r"library reuse: terminal ([\w-]+)", log)
    stutter = inspect_stutter(scene, "nx", folder, log, metrics)
    fixtures = validate_inputs(scene)
    spawn = receipt["position_review"]
    control = receipt["control_environment"]
    checks = {
        "protected_inputs": receipt.get("protected_fixtures_verified_after") is True and
            (row["route"], row["save"]) == (fixtures["route_sha256"], fixtures["input_save_sha256"]),
        "personal_state_unchanged": receipt.get("personal_profiles_and_settings_unchanged") is True,
        "foreground": bool(receipt.get("verified_foreground")),
        "no_competition": receipt.get("overlapping_processes") == [],
        "reference_spawn": spawn["spawn_difference_m"] <= 0.2,
        "staged_settings": row["settings"] == sha(MATCH / "settings/nx2navi.ini"),
        "runtime_graphics": all(settings.values()) and
            {tuple(size) for size in metrics["native_present_source_sizes"]} == {(3440, 1440)} and
            bool(cfg and "framegen = off" in cfg and "fsr4_fg = 0" in cfg and "dlss_before_bloom = 1" in cfg),
        "stutter_attribution": stutter["state"] == "no_observed_compile_linked_hitch",
        "operator_included": not (folder / "excluded.txt").is_file(),
    }
    row.update(status="measured", checks=checks, frames=frames, route_seconds=metrics["route_wall_ns"] / 1e9,
               application=app, delivered=delivered, missed_ids=len(metrics["missed_app_ids"]),
               failed_ids=len(metrics["failed_host_ids"]), spawn=spawn["spawn_xyz"],
               path=shape(path_samples("nx", folder, log, metrics)), visual=visual(folder),
               stutter={key: stutter[key] for key in ("state", "observed_count", "slow_intervals",
                                                      "slow_intervals_with_joined_diagnostics")},
               cache=cache[1] if cache else None, graphics=settings, runtime_settings=cfg,
               controls={key: control.get("NX2NAVI_" + key) for key in CONTROLS},
               extents=metrics["diagnostics"]["observed_scene_gbuffer_candidates"],
               work=work, **retention(log, frames))
    for key, summary in (("work_per_app_frame", app), ("work_per_delivery", delivered)):
        row[key] = {name: total / summary["frames"] / (1e6 if name.endswith("_ns") else 1)
                    for name, total in work.items()}
    row["frame_time_ms"] = {
        key: dict(mean=1000 / stream["average_fps"], p50=1000 / stream["median_fps"],
                  p95=1000 / stream["p5_low_fps"], p99=1000 / stream["p1_low_fps"],
                  p999=1000 / stream["p0_1_low_fps"]) for key, stream in (("app", app), ("delivery", delivered))}
    frame_rows, _, _ = BUNDLE["read_capture"](folder / "cadence.bin.gz")
    frame_clocks = {record[0]: record[1] for record in frame_rows}
    for group in ("reuse", "retained"):
        if scope := row[group]:
            first, last = scope["frames"]
            if first in frame_clocks and last in frame_clocks:
                scope["seconds"] = (frame_clocks[last] - frame_clocks[first]) / 1e9
    row["normalized_duration_units"] = "ms per frame or delivery for keys ending in _ns; raw totals in ns"
    return row


def compare(base, candidate, manifest_path=HERE / "build.json", *, same_binary=False):
    result = {"baseline": base, "candidate": candidate, "status": "unscored"}
    if any(row["status"] != "measured" for row in (base, candidate)):
        return result
    distances = [math.dist(a, b) for a, b in zip(base["path"]["waypoints"], candidate["path"]["waypoints"], strict=True)]
    envelope = sum(row["path"]["largest_checkpoint_spacing_m"] for row in (base, candidate)) + .1 * math.sqrt(3)
    length_delta = candidate["path"]["path_length_m"] - base["path"]["path_length_m"]
    path = dict(max_separation_m=max(distances), median_separation_m=median(distances),
                endpoint_separation_m=distances[-1], sampling_envelope_m=envelope, length_delta_m=length_delta,
                consistent=max(distances) <= envelope and abs(length_delta) <= 2 * envelope)
    same = {key: bool(base[key]) and base[key] == candidate[key]
            for key in ("scene", "save", "route", "source_uid", "settings", "runtime_settings", "controls", "cache")}
    same["graphics"] = (all(bool(base["graphics"][k]) == bool(candidate["graphics"][k]) if k == "before_bloom"
                            else base["graphics"][k] == candidate["graphics"][k] for k in GRAPHICS) and
                        set(base["extents"]) == set(candidate["extents"]))
    same["spawn"] = math.dist(base["spawn"], candidate["spawn"]) <= .2
    same["path"] = path["consistent"]
    build = read_json(manifest_path)
    same["baseline_to_candidate"] = (base["exe"], candidate["exe"]) == (
        build["sha256"] if same_binary else build["parent"], build["sha256"])
    failures = [f"{label}:{key}" for label, row in (("baseline", base), ("candidate", candidate))
                for key, passed in row["checks"].items() if not passed]
    failures.extend(f"pair:{key}" for key, passed in same.items() if not passed)
    exclusions = {"rejected", "invalid_review", "missing"}
    failures.extend(f"{label}:visual_{row['visual']['state']}" for label, row in
                    (("baseline", base), ("candidate", candidate)) if row["visual"]["state"] in exclusions)
    result.update(path=path, checks=same, failures=failures, status="diagnostic_pair" if not failures else "unmatched",
                  fully_warm=False,
                  pending=["Formal warm comparison requires independent warm-up and camera evidence"] +
                  (["Entry image review pending"] if any(row["visual"]["state"] == "review_pending"
                                                       for row in (base, candidate)) else []))
    if not failures:
        groups = ("application", "delivered", "work_per_app_frame", "work_per_delivery")
        result["candidate_minus_baseline"] = {
            group: {key: candidate[group][key] - base[group][key] for key in base[group]} for group in groups}
        if base["reuse"] and candidate["reuse"]:
            result["candidate_minus_baseline"]["reuse_per_frame"] = {
                key: candidate["reuse"]["per_frame"][key] - base["reuse"]["per_frame"][key] for key in REUSE}
        result["candidate_minus_baseline"]["frame_time_ms"] = {
            kind: {key: candidate["frame_time_ms"][kind][key] - value for key, value in stream.items()}
            for kind, stream in base["frame_time_ms"].items()}
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path, help="Run scene folder with run.json")
    parser.add_argument("candidate", type=Path, nargs="?", help="Second run scene folder")
    args = parser.parse_args()
    baseline = summarize(args.baseline)
    result = compare(baseline, summarize(args.candidate)) if args.candidate else baseline
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
