"""Apply zero-cost scope counterfactuals to exact frozen route intervals."""
from bisect import bisect_right
from collections import Counter
import json
from pathlib import Path
import runpy


OUT = Path(__file__).resolve().parent
STOCK = OUT.parents[1] / "resource-core-hybrid-player-partial-prefix"
SCORER = runpy.run_path(str(STOCK / "offline/score_bundle.py"))
CAD = SCORER["CAD"]


def metrics(series):
    return {name: [(entry if name == "whole" else entry["worst"])[key]
                   for key in ("p99_ns", "p1_low_fps", "samples")]
            for name, entry in series.items()}


def wait_summary(run, rows):
    parser = runpy.run_path(str(STOCK / "offline/score_waits.py"))
    blob = SCORER["read_bytes"](run / "waits.bin.gz")
    header = parser["HEADER"]
    magic, attempted, stored = header.unpack_from(blob)
    entries = list(parser["ROW"].iter_unpack(blob[header.size:]))
    assert magic == b"NX2WAIT\0" and attempted == stored == len(entries)
    ends = [row[1] for row in rows]
    by_frame = [{} for _ in rows]
    pending = Counter()
    roles = parser["ROLES"]
    for _, thread, role, begin, end, target, _, handed, done in entries:
        if role == 5 or end <= ends[0] or begin >= ends[-1]:
            continue
        if role in (1, 2):
            pending[(roles[role], "handed" if target <= handed else "unhanded")] += 1
        name = roles[role]
        for i in range(max(1, bisect_right(ends, begin)), min(len(ends), bisect_right(ends,end)+1)):
            lo, hi = max(begin, ends[i-1]), min(end, ends[i])
            if lo < hi:
                by_frame[i].setdefault(name, []).append((lo, hi))

    def union(intervals):
        stop = total = 0
        for lo, hi in sorted(intervals):
            total += max(0, hi - max(lo, stop))
            stop = max(hi, stop)
        return total

    result = {name: [union(frame.get(name, [])) for frame in by_frame[1:]] for role,name in roles.items() if role != 5}
    result["all_wait_roles"] = [union([value for same in frame.values() for value in same]) for frame in by_frame[1:]]
    ranked = sorted(range(1,len(rows)), key=lambda i: -(ends[i] - ends[i-1]))[:(len(rows)-1)//10]
    adjusted = [max(1, b[1]-a[1]-sum(b[12:16])-wait)
                for a,b,wait in zip(rows,rows[1:],result["all_wait_roles"])]
    return {"union_ns": {key:[sum(v), max(v), sum(v[i-1] for i in ranked)] for key,v in result.items()},
            "handed_observations": {f"{role} {state}": n for (role,state),n in pending.items()},
            "optimistic_residual_p99_ns_after_all_scopes_and_all_waits": CAD["score_values"](adjusted)["p99_ns"]}


def sample_ranks(run, rows, residual_ids):
    points, label, _ = SCORER["point_rows"](run / "replay-points.txt.gz", STOCK / "ocarina.exe")
    ends = [row[1] for row in rows]
    states = Counter()
    inclusive = Counter()
    waits = Counter()
    declare = Counter()
    stages = Counter()
    sites = {"plat_mem_state": Counter(), "placed_overlap_written": Counter(),
             "vk_texture_publication_has_retired": Counter(), "results_run": Counter()}
    important = ("vk_texture_publication_has_retired", "placed_overlap_written", "plat_mem_state",
                 "results_run", "vk_sync_exec_wait", "vk_sync_descriptor_prefix", "rc_registry_declare_through",
                 "vk_native_effect_publish", "native_output_cut", "mem_backing_project",
                 "vk_native_effect_note_typed", "effect_target_projection", "resource_effects_create")
    for stamp, _, _, stack in points:
        i = bisect_right(ends, stamp)
        if not 0 < i < len(rows):
            continue
        chain = [label(pc) for pc in stack]
        hot = set(chain).intersection(important)
        stages.update(hot)
        for name in hot.intersection(sites):
            at = chain.index(name)
            sites[name][" <- ".join(chain[at:at+6])] += 1
        if any(x in chain for x in ("resource_declare", "vk_exec_effects_declare")):
            declare.update(set(chain))
        if rows[i][0] not in residual_ids:
            continue
        if not chain:
            states["missing"] += 1
        elif any(x in chain for x in ("resource_declare", "vk_exec_effects_declare", "prepare_draw_ex",
                                     "named_table_prepare", "named_table_install", "bind_resources")):
            states["subtracted ancestry"] += 1
        else:
            states["other ancestry"] += 1
            inclusive.update(set(chain))
            if chain[0].split("!",1)[-1].startswith(("ZwWait", "NtWait", "NtGdiDdDDIWait")):
                waits[" <- ".join(chain[:9])] += 1
    return dict(states=states, inclusive=inclusive.most_common(20), waits=waits.most_common(8),
                important_inclusive=stages,
                sites={key:matches.most_common(4) for key,matches in sites.items()},
                declare_inclusive=declare.most_common(20))


def analyze(scene):
    run, = (STOCK / "gameplay/basics").glob(f"{scene}-*-clean-stack")
    first, last, receipts = SCORER["parse_receipts"](run)
    apps, hosts, _ = SCORER["read_capture"](run / "cadence.bin.gz")
    assert receipts["executable_sha256"].startswith("43768105")
    scores, _ = CAD["score"]([r[:12] for r in apps], hosts, first, last)
    app = metrics(scores["application"])
    host = metrics(scores["successful_host_call"])
    target = {stream: {span: [ms / 4, fps * 4] for span, (ms, fps, _) in times.items()}
              for stream, times in (("app", app), ("host", host))}
    rows = [x for x in apps if first <= x[0] <= last]
    result = {"base_app": app, "base_host": host, "fourfold_target": target}
    for name, indexes in {"drop_named": (12, 13), "drop_named_draw": (12, 13, 14),
                          "drop_all_four": (12, 13, 14, 15), "drop_declare": (15,)}.items():
        residual = []
        adjusted = [(rows[0][0], 0)]
        for before, after in zip(rows, rows[1:]):
            delta = max(1, after[1] - before[1] - sum(after[i] for i in indexes))
            residual.append(delta)
            adjusted.append((after[0], adjusted[-1][1] + delta))
        estimate, _ = CAD["score_stream"](adjusted, 0, adjusted[-1][1])
        result[name] = {"app": metrics(estimate), "intervals_still_over_4x_p99":
                        sum(x > target["app"]["whole"][0] for x in residual)}
    ranked = sorted(zip(rows, rows[1:]), key=lambda x: x[1][1]-x[0][1], reverse=True)
    result["top_tenth_aggregate_ns"] = [sum(a[1]-b[1] for b, a in ranked[:len(ranked)//10]),
                                       *[sum(a[i] for _, a in ranked[:len(ranked)//10]) for i in range(12,16)]]
    residual_ids = {after[0] for before, after in ranked
                    if after[1] - before[1] - sum(after[12:16]) > target["app"]["whole"][0]}
    result["residual_samples"] = sample_ranks(run, rows, residual_ids)
    result["waits_over_2ms"] = wait_summary(run, rows)
    return result


data = {scene: analyze(scene) for scene in ("kokiri", "field")}
(OUT / "opportunity.json").write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
for scene, trial in data.items():
    print(scene, "base / fourfold app and host p99 ms, whole/rolling1s/rolling5s",
          {str(k): [round(v[0]/1e6,3) for v in x.values()] for k,x in trial["fourfold_target"].items()})
    for name in ("drop_named", "drop_named_draw", "drop_all_four", "drop_declare"):
        print(name, round(trial[name]["app"]["whole"][0]/1e6,3), trial[name]["intervals_still_over_4x_p99"])
