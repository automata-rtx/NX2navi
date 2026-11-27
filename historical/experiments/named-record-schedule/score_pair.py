"""Compare WIP25 named recording on and off with both arms capped at 512 compute jobs."""

import argparse
import gzip
import json
from pathlib import Path
import re
import runpy


MATCH = Path(__file__).resolve().parents[1]
WARM = runpy.run_path(str(MATCH / "pipeline-background/score_pair.py"))
SCORE = WARM["SCORE"]
FIELDS = {"candidates", "worker_draws", "indirect_draws", "runs", "segments", "interrupted", "unavailable",
          "no_room", "worker_ns", "owner_ns", "join_ns", "largest_segment_ns"}


def recording(log, first, last, *, enabled):
    rows = []
    for line in re.findall(r"named recording: ([^\r\n]+)", log):
        pairs = re.findall(r"(\w+)=(\d+)", line)
        row = {key: int(value) for key, value in pairs}
        if len(pairs) != len(row) or set(row) != FIELDS | {"frame"}:
            raise ValueError("Incomplete or duplicate named-recording counters")
        if row["segments"] < row["runs"] or row["interrupted"] > row["runs"] or row["indirect_draws"] > row["worker_draws"]:
            raise ValueError("Impossible named-recording counter values")
        if rows and row["frame"] <= rows[-1]["frame"]:
            raise ValueError("Repeated or out-of-order named-recording reports")
        rows.append(row)
    if not enabled:
        if rows:
            raise ValueError("Serial arm still recorded named tapes")
        return {"enabled": False, "reports": 0, "scoped_window_frames": None}
    windows = [(a["frame"], b) for a, b in zip(rows, rows[1:]) if first <= a["frame"] < b["frame"] <= last]
    if not windows:
        raise ValueError("Named-recording arm has no complete movement windows")
    count = windows[-1][1]["frame"] - windows[0][0]
    totals = {key: sum(row[key] for _, row in windows) for key in sorted(FIELDS - {"largest_segment_ns"})}
    totals["largest_segment_ns"] = max(row["largest_segment_ns"] for _, row in windows)
    return {"enabled": True, "reports": len(windows), "scoped_window_frames": [windows[0][0], windows[-1][1]["frame"]],
            "scoped_presents": count, "totals": totals,
            "interrupted_run_share": totals["interrupted"] / totals["runs"] if totals["runs"] else None,
            "tape_boundary_calls_per_present": 2 * totals["segments"] / count,
            "worker_draws_per_present": totals["worker_draws"] / count,
            "owner_join_ms_per_present": totals["join_ns"] / count / 1e6,
            "summed_worker_ms_per_present": totals["worker_ns"] / count / 1e6}


def arm(folder, binary, enabled):
    row, pipe, details = WARM["summarize"](folder, 512, binary)
    setting = row["controls"].pop("NX2NAVI_NAMED_RECORD_WORKERS", "1")
    if setting != ("1" if enabled else "0"):
        raise ValueError("Named-recording flag is inconsistent with the selected arm")
    with gzip.open(folder / "game.log.gz", "rt", encoding="utf-8", errors="replace") as handle:
        details["named_recording"] = recording(handle.read(), *row["frames"], enabled=enabled)
    details["draw_prepare_attempts"] = row["work"]["draw_prepare_calls"]
    return row, pipe, details


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scene", choices=("field", "kokiri", "both"), default="both")
    parser.add_argument("--serial-attempt", type=int, choices=range(1, 7), default=1)
    args = parser.parse_args()
    manifest = SCORE["read_json"](WARM["BUILD"])
    binary = (MATCH / "2nx2navi/ocarina-ordered-draw.exe").resolve()
    expected = WARM["WIP25_SHA256"]
    if manifest["version"] != "Beta 1 - WIP 25" or manifest["sha256"] != expected or \
            Path(manifest["staged_path"]).resolve() != binary or SCORE["sha"](binary) != expected:
        raise SystemExit("The staged executable does not match WIP25")
    result = {}
    for scene in (("field", "kokiri") if args.scene == "both" else (args.scene,)):
        prefix = WARM["RUNS"] / WARM["PREFIX"]
        base_dir = prefix.with_name(prefix.name + "compute512-01") / ("nx-" + scene)
        test_dir = prefix.with_name(prefix.name + f"compute512-namedserial-{args.serial_attempt:02}") / ("nx-" + scene)
        base, first_pipe, a = arm(base_dir, binary, True)
        if not (test_dir / "run.json").is_file():
            result[scene] = {"status": "archive_pending", "named_workers": a}
            continue
        try:
            test, second_pipe, b = arm(test_dir, binary, False)
            if first_pipe == second_pipe:
                raise ValueError("Named recording archives reused one input channel")
            verdict = SCORE["compare"](base, test, WARM["BUILD"], same_binary=True)
            result[scene] = {"status": verdict["status"], "checks": verdict["checks"], "failures": verdict["failures"],
                             "path": verdict["path"], "pending": verdict["pending"],
                             "warm_cache_seed_identity": "unverified_shared_sequential", "formal_result": False,
                             "named_workers": a, "named_serial": b, "matched_deltas": verdict.get("candidate_minus_baseline")}
        except (OSError, ValueError, KeyError, TypeError, ZeroDivisionError) as error:
            result[scene] = {"status": "invalid_archive", "reason": str(error), "named_workers": a}
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
