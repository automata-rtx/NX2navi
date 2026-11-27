"""Join bounded prior-result, fence, and prefix observations to app and host returns."""
from bisect import bisect_right
from collections import Counter
from struct import Struct


HEADER = Struct("<8sII")
ROW = Struct("<9Q")
ROLES = {1:"completed_fence",2:"executed_gpu",3:"descriptor_prefix",4:"publish_results",5:"present_return"}
CAPACITY = 8192


def need(ok, error):
    if not ok:
        raise ValueError(error)


def score(blob, apps, hosts):
    need(len(blob) >= HEADER.size,"truncated wait header")
    magic,attempted,stored = HEADER.unpack_from(blob)
    need(magic == b"NX2WAIT\0" and stored == min(attempted,CAPACITY) and len(blob) == HEADER.size + ROW.size*stored,
         "invalid wait capture layout")
    times = [row[1] for row in apps]
    app_first, app_last = apps[0][0], apps[-1][0]
    delivered = {(row[0],row[1]) for row in hosts if app_first <= row[0] <= app_last}
    present_fences = {}
    totals = Counter()
    counts = Counter()
    waits = []
    for frame,thread,role,begin,end,fence,point,handed,done in ROW.iter_unpack(blob[HEADER.size:]):
        need(role in ROLES and end >= begin and fence, "invalid wait record")
        if role == 5:
            if app_first <= frame <= app_last:
                need((frame,end) in delivered and frame not in present_fences and (not point or point == fence),
                     "present return or timeline differs")
                present_fences[frame] = fence
            continue
        interval = bisect_right(times,end)
        if not (0 < interval < len(apps)):
            continue
        app_row = apps[interval]
        target = ROLES[role]
        totals[target] += end-begin
        counts[target] += 1
        if role in (1,2):
            counts[target+"_handed_before_entry"] += fence <= handed
        if role == 3:
            need(point > 0,"descriptor wait lost queue-point provenance")
        waits.append(dict(thread=thread,role=target,app_frame=app_row[0],runtime_frame=frame,
                          wait_ns=end-begin,target_fence=fence,point=point,handed_at_begin=handed,
                          completed_at_begin=done))
    danger = sorted(waits,key=lambda row:-row["wait_ns"])[:18]
    for row in danger:
        row["matching_present_fence"] = present_fences.get(row["app_frame"])
    return dict(samples=stored, attempted=attempted, overflow=attempted-stored, scoped_present_fences=len(present_fences),
                scoped_waits=dict(counts), scoped_wall_ns=dict(totals), longest_waits=danger)
