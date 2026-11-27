"""Join the v2 closure receipt to exact app cadence in the same short window."""
import argparse
from hashlib import sha256
import json
from pathlib import Path

from short_span import SCORER, need


def score(run):
    basics = json.loads((run / "basics.json").read_bytes())
    runtime = json.loads((run / "run.json").read_bytes())
    raw_report = json.loads((run / "span-v2-coverage.json").read_bytes())
    need(basics["passed"] and basics["graphics_sanity"]["passed"] and basics["protected_state_unchanged"],
         "protected stock observation failed")
    settings = runtime["settings"]
    need(settings["EXEC_SPAN_TRACE"] == "1" and settings["ROUTE_CADENCE_GPU"] == "0" and
         settings["ROUTE_CADENCE_WORK"] == "0" and "TRACE" not in settings, "unexpected observation settings")
    first, last = raw_report["from_frame"], raw_report["through_frame"]
    movement = basics["movement"]
    need(movement["movement_start"]["present"] <= first < last <= movement["terminal_window"]["present"],
         "checkpoint interval does not fit the protected movement")
    capture = run / "cadence.bin"
    if not capture.exists():
        capture = capture.with_suffix(".bin.gz")
    app, _, _ = SCORER["read_capture"](capture)
    app = [row for row in app if first <= row[0] <= last]
    need([row[0] for row in app] == list(range(first,last+1)), "missing app intervals inside v2 coverage window")
    wall = app[-1][1] - app[0][1]
    stats = SCORER["CAD"]["score_values"]
    intervals = [b[1]-a[1] for a,b in zip(app,app[1:])]
    scope_by_frame = [sum(b[12:16]) for b in app[1:]]
    full_removal = stats([max(1,t-s) for t,s in zip(intervals,scope_by_frame)])["p99_ns"]
    baseline = stats(intervals)
    info = {"cadence": baseline, "app_wall_ns":wall, "four_scopes_removed_p99_ns":full_removal,
            "scope_ns": dict(zip(SCORER["CPU"], [sum(row[i] for row in app[1:]) for i in range(12,16)]))}
    capture_raw = SCORER["read_bytes"](capture)
    packed = SCORER["compact"](capture, capture_raw)
    info["cadence_capture"] = {"sha256_uncompressed":sha256(capture_raw).hexdigest(), "file":packed.name,
                               "size_bytes":packed.stat().st_size}
    info["executable_sha256"] = basics["executable_sha256"]
    for level in ("parent","child"):
        row = raw_report[level]
        timed = row["declare_ns"] + row["replay_ns"]
        eligible = row["compatible_declare_ns"] + row["compatible_replay_ns"]
        need(0 <= eligible <= timed,"compatible time exceeds observed total")
        ratio = eligible / max(timed,1)
        estimate = stats([max(1,round(t-s*ratio)) for t,s in zip(intervals,scope_by_frame)])["p99_ns"]
        info[level] = {"observed_optimistic_share":ratio, "hypothetical_p99_ns_if_representative":estimate}
        print(f"{level}: {row['draws']:,} observed draws, {row['complete']:,}/{row['compared']:,} complete repeats, "
              f"{row['observed_equal']:,} equal, {row['owner_or_patch']:,} include renewal/patch, "
              f"{ratio:.2%} compatible observed time")
    info["interpretation"] = ("Matching observations do not constitute a replay proof. The optimistic extrapolation "
        "removes all measured work for compatible witnessed draws at the same rate in every interval. It assumes sampled "
        "draws represent all timed work, ignores changes in overlapped work, and does not add parent and child values.")
    (run / "span-v2-score.json").write_text(json.dumps(info,indent=2)+"\n",encoding="utf-8")
    print(f"app frames {first}–{last}, {wall/1e9:.3f}s, p99 {baseline['p99_ns']/1e6:.3f}ms, "
          f"whole four-scope optimistic residual {full_removal/1e6:.3f}ms")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("run", type=Path)
    score(cli.parse_args().run)
