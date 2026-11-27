"""Score one short reference diagnostic from compact cumulative span observations."""
import argparse
from collections import defaultdict
import gzip
from hashlib import sha256
import json
from pathlib import Path
import re
import runpy


OUT = Path(__file__).resolve().parent
BASELINE = OUT.parents[1] / "resource-core-hybrid-player-partial-prefix"
SCORER = runpy.run_path(str(BASELINE / "offline/score_bundle.py"))
LINE = re.compile(r"\bexec-span frame=(\d+) level=(parent|child) (.+)")
DIFF = re.compile(r"first_diff\(([^)]+)\)=([0-9,]+)")
VALUES = re.compile(r"\b([a-z][a-z0-9_]*)=(\d+)")


def need(ok, reason):
    if not ok:
        raise ValueError(reason)


def observations(log, require_final=False, final_levels=None):
    frames = defaultdict(dict)
    final = set() if final_levels is None else final_levels
    for line in log:
        match = LINE.search(line)
        if not match:
            continue
        frame, level, span = match.groups()
        values = {key:int(value) for key,value in VALUES.findall(span)}
        if values.pop("final",0):
            final.add(level)
            continue
        reasons = DIFF.search(span)
        need(reasons is not None, "span report lost first-difference categories")
        keys, counts = reasons.groups()
        values.update({f"diff_{name}":int(count) for name,count in zip(keys.split(","), counts.split(","), strict=True)})
        entry = frames[int(frame)]
        need(level not in entry or values == entry[level], f"inconsistent repeated span report at {frame}")
        entry[level] = values
    need(not require_final or final == {"parent", "child"}, "span capture did not flush both levels on clean close")
    return frames


def window(frames, begin, end):
    ids = sorted(frame for frame in frames if begin < frame < end)
    need(all(frames[frame].keys() == {"parent", "child"} for frame in ids), "unpaired span checkpoint inside movement")
    need(len(ids) >= 3, "fewer than two complete span checkpoint intervals inside measured short movement")
    first, last = ids[0], ids[-1]
    data = {}
    for level in ("parent", "child"):
        initial, final = frames[first][level], frames[last][level]
        need(initial.keys() == final.keys(), "inconsistent span report layout")
        diff = {name:final[name]-initial[name] for name in initial}
        need(all(x >= 0 for x in diff.values()), "span report unexpectedly reset")
        need(diff["candidates"] >= diff["draws"] >= diff["compared"] and
             diff["owner_or_patch"] >= diff["observed_equal"], "unreconciled draw coverage")
        need(sum(value for name,value in diff.items() if name.startswith("diff_")) + diff["observed_equal"] == diff["compared"],
             "compatibility comparisons do not partition across causes")
        draw_ns = diff["declare_ns"] + diff["replay_ns"]
        compatible_ns = diff["compatible_declare_ns"] + diff["compatible_replay_ns"]
        need(0 <= compatible_ns <= draw_ns and diff["candidates"] > 0, "span timing failed to reconcile")
        data[level] = {"counts":diff, "observed_draw_share":diff["draws"]/diff["candidates"],
                       "compared_draw_share":diff["compared"]/max(1,diff["draws"]),
                       "observed_stable_share":diff["observed_equal"]/max(1,diff["compared"]),
                       "optimistic_covered_share_of_observed_work":compatible_ns/max(1,draw_ns),
                       "repeat_count_below_250":diff["compared"] < 250}
    return first, last, data


def score(root):
    receipt = json.loads((root / "basics.json").read_bytes())
    detail = json.loads((root / "run.json").read_bytes())
    need(receipt["passed"] and receipt["graphics_sanity"]["passed"] and receipt["protected_state_unchanged"],
         "short protected route did not pass")
    need(detail["settings"]["EXEC_SPAN_TRACE"] == "1" and detail["settings"]["FPS_LIMIT"] == "60" and
         "TRACE" not in detail["settings"], "short trace settings differ")
    movement = receipt["movement"]
    first_mark = movement["movement_start"]["present"]
    last_mark = movement["terminal_window"]["present"]
    final_levels = set()
    with gzip.open(root / "game.log.gz", "rt", encoding="utf-8", errors="replace") as f:
        lines = f.readlines()
    frames = observations(lines, final_levels=final_levels)
    first, last, reports = window(frames, first_mark, last_mark)
    final_span = final_levels == {"parent", "child"}
    need(final_span or any(frame >= last_mark and pair.keys() == {"parent", "child"} for frame,pair in frames.items()),
         "span log ended before a complete checkpoint after the short movement")
    need(any(re.search(r"route cadence: app=\d+ delivery=\d+ overflow=0 complete=1",line) for line in lines),
         "missing complete, unsaturated app cadence footer")
    capture = root / "cadence.bin"
    if not capture.exists():
        capture = root / "cadence.bin.gz"
    app, hosts, _ = SCORER["read_capture"](capture)
    raw = SCORER["read_bytes"](capture)
    saved = SCORER["compact"](capture, raw)
    app = [row for row in app if first <= row[0] <= last]
    need([row[0] for row in app] == list(range(first,last+1)), "missing cadence at executable-span checkpoints")
    wall = app[-1][1]-app[0][1]
    elapsed = SCORER["CAD"]["score_values"]([b[1]-a[1] for a,b in zip(app,app[1:])])
    covered = [sum(row[i] for row in app[1:]) for i in range(12,16)]
    all_four_zero = [max(1, b[1]-a[1]-sum(b[12:16])) for a,b in zip(app,app[1:])]
    for record in reports.values():
        ratio = record["optimistic_covered_share_of_observed_work"]
        residual = [max(1, round(b[1]-a[1]-sum(b[12:16])*ratio)) for a,b in zip(app,app[1:])]
        record["optimistic_sample_extrapolation_p99_ns"] = (None if record["repeat_count_below_250"] else
            SCORER["CAD"]["score_values"](residual)["p99_ns"])
    summary = {"sha256":receipt["executable_sha256"], "scene":receipt["save"],
               "checkpoints":[first,last], "wall_ns":wall, "app_cadence":elapsed,
               "guest_us":[frames[first]["parent"].get("world_us"),frames[last]["parent"].get("world_us")],
               "span_shutdown_footer":final_span,
               "cadence_input":{"file": saved.name, "sha256_uncompressed": sha256(raw).hexdigest(),
                               "bytes": len(raw), "packed_bytes": saved.stat().st_size},
               "optimistic_all_four_scopes_removed_p99_ns":SCORER["CAD"]["score_values"](all_four_zero)["p99_ns"],
               "timed_original_scopes_ns":dict(zip(SCORER["CPU"],covered)), "coverage":reports,
               "caveats":["Parent and child count overlapping draws. Do not add their estimates.",
                           "Cadence is diagnostic and includes observation cost. Whole-route acceptance is separate.",
                           "Extrapolation removes the same sampled-compatible fraction of all four timed scopes on every frame, including necessary work. It is an optimistic scenario and assumes the sampled positions represent the scopes."]}
    output = root / "executable-span-summary.json"
    output.write_text(json.dumps(summary, indent=2)+"\n",encoding="utf-8")
    print(f"{receipt['save']} frames {first}–{last}, {wall/1e9:.3f}s diagnostic wall")
    for level, item in reports.items():
        counts = item["counts"]
        print(f"{level}: {counts['draws']:,}/{counts['candidates']:,} watched; {counts['compared']:,} repeats, "
              f"{counts['observed_equal']:,} matching observed closure, {counts['owner_or_patch']:,} include owner/patch, "
              f"{item['optimistic_covered_share_of_observed_work']:.1%} of sampled timed work compatible")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("route", type=Path)
    score(parser.parse_args().route)
