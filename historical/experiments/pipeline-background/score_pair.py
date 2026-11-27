"""Compare the same WIP25 executable with and without its speculative compute tail."""

import argparse
import gzip
import json
from pathlib import Path
import re
import runpy


HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
RUNS = MATCH / "runs"
PREFIX = "diagnostic-replay-prebuild-ordered-f65ea86a16-"
BUILD = MATCH / "ordered-draw/build.json"
WIP25_SHA256 = "f65ea86a16e9b8d6907756146094c56008085a3d88bbcda93ced061b983e06ce"
SCORE = runpy.run_path(str(MATCH / "draw-reuse/score_run.py"))
PIPE = re.compile(r"\\\\\.\\pipe\\nx2-benchmark-\d+-\d+", re.I)
ROLES = ("completed_fence", "executed_gpu", "descriptor_prefix", "publish_results")


def normalized_controls(receipt, folder, cap):
    controls = dict(receipt["control_environment"])
    if any(not isinstance(value, str) for value in controls.values()):
        raise ValueError("Malformed runtime control receipt")
    if controls.pop("NX2NAVI_LIB_PREBUILD", "1") != str(cap):
        raise ValueError("Wrong recorded compute prebuild control")
    input_channel = controls.pop("NX2NAVI_INPUT_SCRIPT", None)
    if not input_channel or not PIPE.fullmatch(input_channel):
        raise ValueError("Missing or unexpected benchmark input channel")
    for knob, file in (("NX2NAVI_ROUTE_CADENCE", "cadence.bin"), ("NX2NAVI_ROUTE_CADENCE_WAITS", "waits.bin")):
        raw = controls.pop(knob, None)
        if not raw or not Path(raw).is_absolute() or Path(raw).resolve() != (folder / file).resolve():
            raise ValueError(f"Unexpected recorder destination for {knob}")
    return controls, input_channel


def wait_summary(receipt):
    joined = receipt["metrics"]["diagnostics"].get("publication_joins")
    if not joined:
        return None
    n, ns = joined.get("scoped_waits"), joined.get("scoped_wall_ns")
    if n is None or ns is None or joined.get("overflow") != 0:
        return None
    roles = sorted(set(ROLES) | {key for key in n.keys() | ns.keys() if not key.endswith("_handed_before_entry")})
    return {"recording": {k: joined.get(k) for k in ("samples", "attempted", "overflow", "scoped_present_fences")},
            "roles": {kind: {"count": n.get(kind, 0), "summed_ms": ns[kind] / 1e6 if kind in ns else
                              (None if n.get(kind, 0) else 0.0),
                              "handed_before_entry": n.get(kind + "_handed_before_entry")} for kind in roles}}


def thread_wait_samples(log, first, last):
    timed = {}
    for m in re.finditer(r"slow frame (\d+): [\d.]+ ms; blocked pipeline ([\d.]+) xlate ([\d.]+)", log):
        i, pipe, xlate = m.groups()
        if first < int(i) <= last:
            timed[int(i)] = (float(pipe), float(xlate))
    return {"movement_intervals": last - first, "timed_slow_frame_intervals": len(timed),
            "intervals_without_logged_thread_waits": last - first - len(timed),
            "pipeline_ms_observed": sum(x[0] for x in timed.values()) if timed else None,
            "translation_ms_observed": sum(x[1] for x in timed.values()) if timed else None}


def pipelines(log, first, last):
    movement = re.findall(r"segment: 'movement-start' frames (\d+)-(\d+),[^\r\n]+", log)
    if movement != [(str(first), str(last))]:
        raise ValueError("Application and pipeline movement scopes differ")
    line = next(line for line in log.splitlines() if "segment: 'movement-start' frames " in line)
    create = re.search(r"pipeline creates ([\d.]+) ms \((\d+), [\d.]+ MiB, longest ([\d.]+) ms\)", line)
    lists = re.findall(r"stage library prebuild: (\d+) compute pipelines, of which (\d+) stay", log)
    terminal = re.search(r"stage library prebuild (done|stopped|ended for want of commit headroom): (\d+) of (\d+) variants in ([\d.]+) ms[^\r\n]+", log)
    start = re.search(rf"segment: 'movement-start' starts at frame {first},", log)
    if not start:
        raise ValueError("Missing compute-work timeline boundary")
    jobs, kept = map(int, lists[0]) if len(lists) == 1 else (None, None)
    tail = jobs - kept if jobs is not None else None
    first_use = re.findall(r"compute pipelines created at their first dispatch: (\d+)[^\r\n]+?(\d+) were dispatched", log)
    promoted = re.findall(r"a dispatch waited ([\d.]+) ms for its compute pipeline", log)
    started_large = bool(re.search(r"large compute .*built on the background thread|background compute builder", log))
    draw_skips = re.findall(r"boot: frames \d+ presented [^\r\n]+draws skipped (\d+)\)", log)
    finish = None
    if terminal:
        finish = dict(state=terminal[1], variants_done=int(terminal[2]), variants_total=int(terminal[3]),
                      elapsed_ms=float(terminal[4]), before_movement=terminal.end() <= start.start())
    return dict(create_count=int(create[2]) if create else None, summed_create_ms=float(create[1]) if create else None,
                longest_create_ms=float(create[3]) if create else None, scheduled_compute=jobs, kept_compute=kept,
                cache_only_tail=tail, compute_terminal=finish, large_compute_background_observed=started_large,
                synchronous_first_dispatch_whole_process=int(first_use[-1][0]) if first_use else None,
                prebuilt_compute_first_used_whole_process=int(first_use[-1][1]) if first_use else None,
                synchronous_first_dispatch_movement=0 if first_use and int(first_use[-1][0]) == 0 else None,
                draws_skipped_whole_process=int(draw_skips[-1]) if draw_skips else None,
                logged_compute_waits_whole_process=len(promoted),
                logged_compute_wait_ms_whole_process=sum(map(float, promoted)))


def summarize(folder, cap, binary):
    receipt = SCORE["read_json"](folder / "run.json")
    if Path(receipt["exe"]).resolve() != binary or receipt.get("engine") != "nx":
        raise ValueError("Run did not identify the verified executable")
    controls, pipe = normalized_controls(receipt, folder, cap)
    row = SCORE["summarize"](folder)
    if row["status"] != "measured":
        raise ValueError("Run did not complete its scored route")
    # Only strips the two verified recorder destinations, unique input channel and test control.
    row["controls"] = controls
    with gzip.open(folder / "game.log.gz", "rt", encoding="utf-8", errors="replace") as handle:
        log = handle.read()
    background = pipelines(log, *row["frames"])
    row["checks"]["graphics_prewarm"] = receipt.get("startup_prebuild") == {
        "records": 13720, "built": 7613, "remaining": 0, "failed": 0}
    row["checks"]["entry_capture_present"] = (folder / "visual-entry.png").is_file()
    row["checks"]["compute_cap_observed"] = background["kept_compute"] == 512 and (
        background["cache_only_tail"] == 0 if cap == 512 else (background["cache_only_tail"] or 0) > 0)
    if cap == 512:
        done = background["compute_terminal"] or {}
        row["checks"]["compute_prefix_settled"] = done.get("state") == "done" and done.get("before_movement") and (
            done.get("variants_done"), done.get("variants_total")) == (512, 512)
        row["checks"]["large_compute_background_absent"] = not background["large_compute_background_observed"]
    details = {"frames": row["frames"], "route_seconds": row["route_seconds"], "application": row["application"],
               "delivery": row["delivered"], "missed_ids": row["missed_ids"], "failed_ids": row["failed_ids"],
               "frame_time_ms": row["frame_time_ms"], "library_state": row["cache"], "visual": row["visual"]["state"],
               "stutter": row["stutter"], "pipeline": background, "publication_waits": wait_summary(receipt),
               "render_thread_wait_observations": thread_wait_samples(log, *row["frames"])}
    return row, pipe, details


def compare_scene(baseline, candidate, binary):
    base, base_pipe, a = summarize(baseline, 1, binary)
    cap, cap_pipe, b = summarize(candidate, 512, binary)
    if base_pipe == cap_pipe or baseline.resolve() == candidate.resolve():
        raise ValueError("The two archives do not identify independent runs")
    pair = SCORE["compare"](base, cap, BUILD, same_binary=True)
    differences = sorted(k for k in base["controls"].keys() | cap["controls"].keys()
                         if base["controls"].get(k) != cap["controls"].get(k))
    return dict(status=pair["status"], failures=pair["failures"], checks=pair["checks"],
                different_unexpected_controls=differences, path=pair["path"],
                warm_cache_seed_identity="unverified_shared_sequential", formal_result=False,
                pending=pair["pending"], baseline=a, capped=b,
                matched_deltas=pair.get("candidate_minus_baseline"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scene", choices=("field", "kokiri", "both"), default="both")
    args = parser.parse_args()
    manifest = SCORE["read_json"](BUILD)
    binary = (MATCH / "2nx2navi/ocarina-ordered-draw.exe").resolve()
    if manifest["version"] != "Beta 1 - WIP 25" or manifest["sha256"] != WIP25_SHA256 or \
            Path(manifest["staged_path"]).resolve() != binary or SCORE["sha"](binary) != WIP25_SHA256:
        raise SystemExit("The staged executable does not match the WIP25 build receipt")
    scenes = ("kokiri", "field") if args.scene == "both" else (args.scene,)
    result = {}
    for scene in scenes:
        a, b = (RUNS / f"{PREFIX}{arm}-01" / f"nx-{scene}" for arm in ("rich", "compute512"))
        if not (a / "run.json").is_file() or not (b / "run.json").is_file():
            result[scene] = {"status": "archive_pending"}
            continue
        try:
            result[scene] = compare_scene(a, b, binary)
        except (OSError, ValueError, KeyError, TypeError, ZeroDivisionError) as error:
            result[scene] = {"status": "invalid_archive", "reason": str(error)}
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
