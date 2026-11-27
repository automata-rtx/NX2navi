"""Compare the prepared full-route protected benchmarks from their compact logs."""

from collections import defaultdict
import gzip
from hashlib import file_digest
import json
from pathlib import Path
import re
import runpy


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT.parent
CONTROL = BUILD / "resource-core-hybrid-player-table-reuse-census"
CONTROL_SHA = "f570764f978ea9c2f9b73d18c09ea05792a3e5e0a7c581e545ed81b2e29ff006"
CANDIDATE_SHA = "9e89bbd5405bde2a618c775f6b1da5909d4f7d3543485c0699b42cb5d4bc6dd8"
READERS = runpy.run_path(str(BUILD / "resource-core-hybrid-player-table-delta/summarize_full_kokiri.py"))
TRACE_OFF = ("PROFILE", "FRAME_CHAIN", "REPLAY_ROUTE_ATTRIBUTION", "REPLAY_SPLIT_TRACE", "TEXTURE_TABLE_REUSE_CENSUS")
PATH_SETTINGS = ("FLIGHT_DIR", "RENDERER_FALLBACK_LOG")
WINDOW = re.compile(r"^(?:\[host\] )?gfx: window .*?swapchain (\d+x\d+) format (\d+)")


def need(condition, detail):
    if not condition:
        raise ValueError(detail)


def read(path):
    return json.loads(path.read_bytes())


def relative(path):
    return Path("..") / path.relative_to(BUILD)


def latest_pass(stage, scene, digest):
    run_root = stage / "gameplay/basics"
    name = re.compile(rf"{scene}-foreground-table-delta-1-full(?:-attempt-\d+)?")
    roots = sorted((p for p in run_root.glob("*") if p.is_dir() and name.fullmatch(p.name)),
                   key=lambda p: p.stat().st_mtime_ns, reverse=True)
    for path in roots:
        basic = path / "basics.json"
        if basic.exists():
            status = read(basic)
            if status["passed"] and status["executable_sha256"] == digest:
                return path
    raise ValueError(f"missing completed {scene} benchmark in {stage}")


def record(path, scene, expected):
    run = read(path / "run.json")
    basic = read(path / "basics.json")
    settings = run["settings"]
    need(run["executable_sha256"] == basic["executable_sha256"] == expected and
         basic["passed"] and basic["save"] == run["scene"] == scene and run["exit_code"] == 0 and run["world_loaded"] and
         run["compressed_log_verified"] and basic["protected_state_unchanged"] and
         run["save_inputs_unchanged"] and run["private_profile_removed"], f"unverified run {path}")
    need(run["route_sha256"] == run["app_local_route_sha256"] and run["full_script"] and
         run["world_seconds_requested"] == (21 if scene == "kokiri" else 71), f"changed route inputs {path}")
    need(not any(settings.get(key) for key in TRACE_OFF) and settings["REPLAY_ASYNC"] == "0" and
         settings["REPLAY_PIPE"] == "0" and settings["TEXTURE_TABLE_DELTA"] == "1" and settings["TRACE"] == "perf",
         f"unmatched recorder or renderer modes {path}")
    need(basic["desktop"]["visible_hwnd"] and basic["desktop"]["input_before"] == basic["desktop"]["input_after"],
         f"unverified foreground desktop {path}")
    marks = basic["movement"]
    stop_ms = 20000 if scene == "kokiri" else 70000
    need(5000 <= marks["movement_start"]["world_ms"] < 5200 and
         stop_ms <= marks["movement_end"]["world_ms"] < stop_ms + 200 and
         marks["movement_end"]["present"] <= marks["neutral"]["present"] < marks["terminal_present"] and
         marks["horizontal_movement"] > 0, f"route did not complete {path}")
    timing, early, cache = None, None, None
    dimensions = set()
    log = path / "game.log.gz"
    with gzip.open(log, "rt", encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if "segment: 'movement-start' frames " in line:
                need(timing is None, "duplicate measured route")
                timing = READERS["segment"](line)
            elif "resource-core table-delta movement " in line:
                need(early is None, "duplicate early movement sample")
                early = READERS["numbers"](line)
            elif "library reuse: terminal" in line:
                cache = line.split("library reuse: terminal", 1)[1].strip()
            elif match := WINDOW.search(line):
                dimensions.add(match.groups())
    need(timing is not None and early is not None and cache and dimensions, f"missing timing, warmth or dimension evidence {path}")
    start, end = timing["presents"]
    need(end - start == timing["frames"] and start - marks["movement_start"]["present"] in (0, 1) and
         end - marks["movement_end"]["present"] in (0, 1) and early["omitted"] == 0,
         f"timing and route marker receipt differ {path}")
    with log.open("rb") as stream:
        checksum = file_digest(stream, "sha256").hexdigest()
    return dict(
        path=relative(path).as_posix(), executable=expected, timing=timing, early=early, startup_library_reuse=cache,
        swapchain=sorted(dimensions), movement=marks, route=run["route_sha256"], saves=run["input_save_sha256"],
        account=run["account_uid_sha256"], stage=run["stage_sha256"], shader_seed=run["reusable_shader_cache"]["seed"],
        settings={k: v for k, v in settings.items() if k not in PATH_SETTINGS},
        foreground=basic["desktop"]["foreground_window"], gzip_sha256=checksum,
        commit_headroom=run["commit_headroom"], started=run["started"], ended=run["ended"],
    )


def pct(new, old):
    return 100 * (new - old) / old


def compare(scene):
    before = record(latest_pass(CONTROL, scene, CONTROL_SHA), scene, CONTROL_SHA)
    after = record(latest_pass(ROOT, scene, CANDIDATE_SHA), scene, CANDIDATE_SHA)
    fields = ("route", "saves", "account", "stage", "shader_seed", "settings", "swapchain")
    diffs = [key for key in fields if before[key] != after[key]]
    if "settings" in diffs:
        diffs.extend(f"setting:{key}" for key in sorted(set(before["settings"]) | set(after["settings"]))
                     if before["settings"].get(key) != after["settings"].get(key))
    return dict(
        scene=scene, controls_match=not diffs, differences=diffs,
        same_warmth_receipt=before["startup_library_reuse"] == after["startup_library_reuse"],
        fully_warm=all(x["startup_library_reuse"].startswith("sample-reused") for x in (before, after)),
        mean_frame_ms_change_pct=pct(after["timing"]["mean_frame_ms"], before["timing"]["mean_frame_ms"]),
        mean_fps_change_pct=pct(before["timing"]["mean_frame_ms"], after["timing"]["mean_frame_ms"]),
        before=before, after=after,
    )


def main():
    results = [compare(scene) for scene in ("kokiri", "field")]
    (ROOT / "route-comparison.json").write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    lines = ["# Full-route renderer comparison", "",
             "Control `f570764f` and candidate `9e89bbd5`. Synchronous foreground runs with replay profiling off.",
             "", "| Route | Run | App frames | Elapsed | Mean | Median / p95, guest 5–9 s | Worst frame |",
             "|---|---|---:|---:|---:|---:|---:|"]
    for pair in results:
        for label, key in (("Control", "before"), ("Candidate", "after")):
            run = pair[key]
            t, p = run["timing"], run["early"]
            lines.append(f"| {pair['scene'].title()} | [{label}]({run['path']}/run.json) | {t['frames']} | "
                         f"{t['wall_seconds']:.1f} s | {t['mean_frame_ms']:.2f} ms | "
                         f"{p['frame_median_ms']:.2f} / {p['frame_p95_ms']:.2f} ms | {t['worst_frame_ms']:.1f} ms |")
        full = "fully warm" if pair["fully_warm"] else "outside fully warm acceptance"
        match = "matching setup receipts" if pair["controls_match"] else f"setup differences {pair['differences']}"
        comparison = f"{pair['scene']} mean frame time {pair['mean_frame_ms_change_pct']:+.1f}%, {match}, {full}"
        print(comparison)
    for pair in results:
        a, b = pair["before"], pair["after"]
        tail = []
        for run in (a, b):
            p99 = run["timing"]["slowest_1pct"]
            tail.append("≥204.75 ms" if p99["histogram_saturated"] else f'{p99["frame_ms"]:.2f} ms')
        lines.extend(["", f"**{pair['scene'].title()}.** Mean frame time changed {pair['mean_frame_ms_change_pct']:+.1f}%. "
                      f"Full-route p99 was {tail[0]} for control and {tail[1]} for candidate. The early sample has "
                      f"{a['early']['frames']} and {b['early']['frames']} frames. "
                      f"{'Frozen setup receipts match.' if pair['controls_match'] else 'Setup differences ' + str(pair['differences']) + '.'}"])
        if pair["same_warmth_receipt"]:
            lines.append(f"Both launches reported `{a['startup_library_reuse']}`.")
        else:
            lines.append(f"Startup library reuse was `{a['startup_library_reuse']}` for control and "
                         f"`{b['startup_library_reuse']}` for candidate.")
    lines.extend(["", "Each row represents one run. The full-route recorder reports mean, worst and a bounded p99. "
                  "Median and p95 cover the separately retained guest 5–9 s window.", "",
                  "[Machine-readable settings, marker and timing receipts](route-comparison.json)"])
    (ROOT / "route-comparison.md").write_text("\n".join(lines) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
