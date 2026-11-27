"""Count sampled residence at the WIP26 short-write host mapping lock."""
from bisect import bisect_right
from collections import Counter
import json
import math
from pathlib import Path
import re
import struct
import sys

MATCH = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(MATCH))
from match_score import BUNDLE, CAD, sha

WIP26 = "fcb11ef81ea4d1d11b94cd13324676bed00cae3175da3da30aea5460cdcf59cf"


def score(folder):
    receipt = json.loads((folder / "run.json").read_bytes())
    exe = Path(receipt["exe"])
    if not receipt["timing_scored"] or receipt["exe_sha256"] != WIP26 or sha(exe) != WIP26:
        raise ValueError("The pinned WIP26 capture and binary are required")
    with exe.open("rb") as stream:
        stream.seek(60)
        header, = struct.unpack("<I", stream.read(4))
        stream.seek(header + 48)
        preferred, = struct.unpack("<Q", stream.read(8))
    metrics = receipt["metrics"]
    app, host, _ = BUNDLE["read_capture"](folder / "cadence.bin.gz")
    _, streams = CAD["score"]([row[:12] for row in app], host, metrics["first_present"], metrics["last_present"])
    intervals = streams[2]
    ends = [end for _, end, _ in intervals]
    if len(ends) != metrics["fps_distributions"]["successful_host_call"]["frames"]:
        raise ValueError("Wrong delivery denominator")
    slow = set(sorted(range(len(ends)), key=lambda i: ends[i] - intervals[i][0], reverse=True)[:math.ceil(len(ends)/100)])
    points, label, raw = BUNDLE["point_rows"](folder / "replay.profile.gz", exe)
    load = int(re.search(rb"(?m)^base (\w+)", raw)[1], 16)
    period_us = int(re.search(rb"(?m)^period_us (\d+)", raw)[1])
    by_window = {name: Counter() for name in ("all", "slowest_1pct")}
    for stamp, _, _, pcs in points:
        frame = bisect_right(ends, stamp)
        if not pcs or frame >= len(ends) or stamp < intervals[frame][0]:
            continue
        names = [label(pc) for pc in pcs]
        selected = [by_window["all"]] + ([by_window["slowest_1pct"]] if frame in slow else [])
        locked_path = tuple(address in {pc - load + preferred for pc in pcs} for address in
                            (0x150943C0F, 0x150800F36))
        xfer = locked_path[0] and "vk_native_effect_note_typed" in names and "mem_backing_project" in names
        for counter in selected:
            counter["owner_points"] += 1
            counter["report_or_event_projection"] += xfer
            counter["host_lock_callsite"] += xfer and locked_path[1]
            counter["host_wait_for_alert"] += xfer and locked_path[1] and names[0] == "ntdll.dll!ZwWaitForAlertByThreadId"
    result = {}
    for name, deliveries in (("all", len(ends)), ("slowest_1pct", len(slow))):
        counter = by_window[name]
        result[name] = dict(counter, deliveries=deliveries, period_us=period_us,
                            sampled_wait_ms_per_delivery=counter["host_wait_for_alert"]*period_us/1000/deliveries)
    return dict(scene=receipt["scene"], windows=result)


if __name__ == "__main__":
    print(json.dumps([score(Path(path)) for path in sys.argv[1:]], indent=2))
