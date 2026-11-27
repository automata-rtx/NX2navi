"""Exercise full-window scoring and failure cases without starting the game."""

import gzip
import json
from pathlib import Path
import sys

from summarize_field_replay import FOCUS, records, score


def expect_rejection(lines, basics, message):
    try:
        score(lines, basics)
    except ValueError as error:
        if message not in str(error):
            raise
    else:
        raise AssertionError(f"expected rejection for {message}")


marks = {"movement": {"movement_start": {"present": 100, "world_ms": 5000.0},
                      "movement_end": {"present": 1075, "world_ms": 70000.0}}}
lines = ["segment: 'movement-start' frames 101-1076, world 5.0 to 70.0 s: 975 frames in 117.0 s, mean 120.00 ms",
         "replay movement: first=101 next=1076 frames=975 start_us=5000100 end_us=70000100 present_ns=117000000000"]
for i, start in enumerate(range(5, 70, 5)):
    first = 101 + i * 75
    lines.append(f"replay route: start={start} end={start+5} start_us={start*1000000+100} end_us={(start+5)*1000000+100} "
                 f"first={first} next={first+75} wall_ns=9000000000 walk_ns=8000000000 setup_ns=200000000 "
                 "snapshot_ns=200000000 resume_ns=200000000 tail_ns=200000000 submits=200")
    phases = " ".join(f"{stage}={n*100000000}/50" for n, stage in enumerate(FOCUS, start=1))
    lines.append(f"replay route stages: start={start} kind=draw command=DRAW_IDX units=128 operations=128 samples=8 {phases}")
    lines.append(f"replay route stages: start={start} kind=transfer command=COPY_B2T units=3 operations=3 samples=0")
report = score(lines, marks)
assert len(report["windows"]) == 13 and report["sampling"]["samples"] == 104
assert report["sampling"]["units_without_sample"] == 39 and report["replay_endpoint_app_frame_offsets"] == [0, 0]
assert report["focused_texture_scopes"][0]["name"] == "selected_view_hold"
assert report["command_stages"][0]["ns"] == 13 * 16 * 6 * 100_000_000
expect_rejection(lines[:-3], marks, "missing or unordered")
expect_rejection([lines[0], *lines[2:]], marks, "exact present-to-present")
expect_rejection([*lines, lines[3]], marks, "duplicate DRAW_IDX")

field_run = Path(sys.argv[1])
real = json.loads((field_run / "basics.json").read_bytes())["movement"]
with gzip.open(field_run / "game.log.gz", "rt", encoding="utf-8", errors="replace") as stream:
    _, segment, _, _ = records(stream)
assert segment["first"] - real["movement_start"]["present"] in (0, 1)
assert segment["next"] - real["movement_end"]["present"] in (0, 1)
assert segment["frames"] == segment["next"] - segment["first"] == 976
assert 70000 <= real["movement_end"]["world_ms"] < 70200
print("Validated 13-window scoring, exact denominator, duplicate/missing rejection, and real Field markers (976 intervals).")
