"""Rank the exact slow Field intervals and their replay sample paths."""
import argparse
from bisect import bisect_right
from collections import Counter
from pathlib import Path
from hashlib import file_digest
import json
import runpy


ROOT = Path(__file__).resolve().parents[1]
STOCK = ROOT.parent / "resource-core-hybrid-player-retained-heap-fixed"
PUBLISHED = ROOT.parent / "resource-core-hybrid-player-clean-delta"
SCORER = runpy.run_path(str(ROOT / "offline/score_bundle.py"))
PREFIX_SCOPE = ("named_plan_ns", "named_install_ns", "draw_prepare_ns", "declare_ns")


def route_samples(stage):
    run, = list((stage / "gameplay/basics").glob("field-*-clean-stack"))
    exe = stage / "ocarina.exe"
    first, last, info = SCORER["parse_receipts"](run)
    with exe.open("rb") as source:
        assert file_digest(source, "sha256").hexdigest() == info["executable_sha256"]
    rows, _, _ = SCORER["read_capture"](run / "cadence.bin.gz")
    app = [row for row in rows if first <= row[0] <= last]
    slow = sorted(((after[1]-before[1], after) for before, after in zip(app, app[1:])
                   if 24_000_000 <= after[2] < 27_000_000), reverse=True)[:4]
    points, label, _ = SCORER["point_rows"](run / "replay-points.txt.gz", exe)
    ids = {row[0] for _, row in slow}
    by_frame = {frame: [] for frame in ids}
    ends = [row[1] for row in app]
    for stamp, suspend, tid, stack in points:
        i = bisect_right(ends, stamp)
        if 0 < i < len(ends) and app[i][0] in by_frame:
            by_frame[app[i][0]].append((suspend,tuple(map(label,stack))))
    outputs = []
    for ns, row in slow:
        frame = row[0]
        records = by_frame[frame]
        leaf = Counter(x[1][0] for x in records if x[1])
        inclusive = Counter(k for _, stack in records for k in set(stack))
        wait = Counter(tuple(stack[:9]) for _, stack in records
                       if stack and stack[0].split("!",1)[-1].startswith(("NtWait", "ZwWait", "NtGdiDdDDIWait")))
        scopes = dict(zip(PREFIX_SCOPE, row[12:16]))
        kinds = SCORER["CAD"]["COUNTERS"] + SCORER["WORK"][:-2] + SCORER["EXTRA"] + SCORER["PRECISION"]
        work = dict(zip(kinds, row[4:-2]))
        outputs.append(dict(frame=frame,ms=ns/1e6,world_us=row[2], scopes_ns=scopes, work=work,
                            sampler_suspend_ns=sum(cost for cost,_ in records), attempts=len(records),
                            leaf=leaf.most_common(12), inclusive=inclusive.most_common(16),
                            wait_paths=wait.most_common(8)))
    return outputs


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.parse_args()
    data = dict(published=route_samples(PUBLISHED), retained=route_samples(STOCK), partial=route_samples(ROOT))
    (ROOT / "offline/field-tail.json").write_text(json.dumps(data,indent=2)+"\n", encoding="utf-8")
    for name, rows in data.items():
        for row in rows[:3]:
            print(name, row["frame"], round(row["ms"],1), row["scopes_ns"],
                  row["sampler_suspend_ns"], row["attempts"], row["leaf"][:6])
            print("Wait paths",[(count," <- ".join(path[:6])) for path,count in row["wait_paths"][:3]])


if __name__ == "__main__":
    main()
