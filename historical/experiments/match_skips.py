"""Decode explicit holds and join shader/pipeline holds to the visible cadence."""
from statistics import median
import struct
from match_score import need

REASONS = {1: "resize hold", 2: "area loading hold", 3: "pending draws hold",
           4: "no source image", 5: "non-color source"}
HEADER = struct.Struct("<8sII")
SKIP = struct.Struct("<QII")


def skips(data):
    magic, seen, stored = HEADER.unpack_from(data)
    need(magic == b"NX2SKP1\0" and seen == stored <= 8192 and
         len(data) == HEADER.size + stored * SKIP.size, "Incomplete skip recorder")
    result = {}
    for frame, reason, draws in SKIP.iter_unpack(data[HEADER.size:]):
        need(frame not in result and reason in REASONS, "Invalid skip record")
        result[frame] = (REASONS[reason], draws)
    return result


def held_hitches(host, decisions, first, last):
    shown = [r for r in host if first <= r[0] <= last and r[2]]
    pairs = [(a[0], b[0], (b[1]-a[1])/1e6) for a,b in zip(shown,shown[1:])]
    if not pairs:
        return []
    threshold = 1.5 * median(ms for _,_,ms in pairs)
    evidence = []
    for start,end,ms in pairs:
        if ms <= threshold or end <= start + 1:
            continue
        pending = [f for f in range(start+1,end) if decisions.get(f, (None,0))[0] == "pending draws hold"]
        if pending:
            evidence.append(dict(app_frame=end, successful_present_gap_ms=ms, held_frames=pending[:8],
                                 held_count=len(pending), reason="renderer withheld a frame for pending draws"))
    return evidence
