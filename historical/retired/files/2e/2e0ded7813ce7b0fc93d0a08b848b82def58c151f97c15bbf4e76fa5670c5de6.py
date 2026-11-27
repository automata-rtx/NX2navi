"""Analyze immutable replay work budgets and readiness links; never run the renderer."""
import argparse
from collections import Counter, defaultdict
import gzip
import hashlib
import json
from pathlib import Path
import re


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    args = parser.parse_args()
    source = args.run / "game.log.gz"
    if source.exists():
        raw = gzip.open(source, "rb").read()
    else:
        source = args.run / "game.log"
        raw = source.read_bytes()
    lines = raw.decode(errors="replace").splitlines()
    units, scopes, ready_links, ready_times = {}, {}, {}, {}
    timeline, gpu, presents, errors, meta = [], [], [], [], None
    for line_no, line in enumerate(lines, 1):
        m = re.search(r"rw unit id (\d+) role (\S+) tid (\d+) replay (\d+) parent (\d+) fence (\d+) group (\d+) chunk (\d+) begin ([\d.-]+) end ([\d.-]+) invalid (\d+)", line)
        if m:
            u = dict(zip(("id", "role", "tid", "replay", "parent", "fence", "group", "chunk", "begin", "end", "invalid"), m.groups()))
            u = {k: (v if k == "role" else float(v) if k in ("begin", "end") else int(v)) for k, v in u.items()}
            u.update(regions={}, sampled_stages=defaultdict(dict), line=line_no)
            units[u["id"]] = u
        m = re.search(r"rw budget unit (\d+) (.*)", line)
        if m:
            units[int(m[1])]["budget"] = {k: int(v) for k, v in re.findall(r"(\S+) (\d+)", m[2])}
        m = re.search(r"rw region unit (\d+) phase (\S+) exclusive-ns (\d+) inclusive-ns (\d+) calls (\d+)", line)
        if m:
            units[int(m[1])]["regions"][m[2]] = dict(exclusive_ns=int(m[3]), inclusive_ns=int(m[4]), calls=int(m[5]))
        m = re.search(r"rw stage unit (\d+) kind (\S+) stage (\S+) sampled-ns (\d+) calls (\d+)", line)
        if m:
            units[int(m[1])]["sampled_stages"][m[2]][m[3]] = dict(sampled_ns=int(m[4]), calls=int(m[5]))
        m = re.search(r"rw meta (.*)", line)
        if m:
            meta = {k: int(v) for k, v in re.findall(r"(\S+) (\d+)", m[1])}
        if any(x in line for x in ("rw incomplete:", "rw unscoped", "timeline overflow:", "timeline incomplete:", "rp invalid scope")):
            errors.append(dict(line=line_no, text=line))
        m = re.search(r"vk: rp\s+([\d.-]+) t(\d+)\s+(.*)", line)
        if m:
            time, tid, text = float(m[1]), int(m[2]), m[3]
            b = re.match(r"begin id (\d+) parent (\d+) phase (\S+)", text)
            if b:
                scopes[int(b[1])] = dict(id=int(b[1]), parent=int(b[2]), phase=b[3], tid=tid, begin=time, values={})
            e = re.match(r"end id (\d+)", text)
            if e and int(e[1]) in scopes:
                scopes[int(e[1])]["end"] = time
            v = re.match(r"value id (\d+) key (\S+) value (\d+)", text)
            if v and int(v[1]) in scopes:
                scopes[int(v[1])]["values"][v[2]] = int(v[3])
            l = re.match(r"ready (\d+) replay (\d+)", text)
            if l:
                ready_links[int(l[1])] = int(l[2])
        m = re.search(r"vk: tl\s+([\d.-]+) (?:t(\d+)\s+|gpu\s+)(.*)", line)
        if m:
            ev = dict(time=float(m[1]), tid=int(m[2]) if m[2] else None, text=m[3], line=line_no)
            timeline.append(ev)
            r = re.match(r"part ready, value (\d+), ready (\d+)", m[3])
            if r:
                ready_times[int(r[2])] = dict(time=ev["time"], fence=int(r[1]), tid=ev["tid"])
            g = re.match(r"part runs ([\d.]+) ms .*ready (\d+)", m[3])
            if g:
                gpu.append(dict(begin=ev["time"], end=ev["time"] + float(g[1]), ready=int(g[2]), line=line_no))
            p = re.match(r"present, frame (\d+)", m[3])
            if p:
                presents.append(dict(time=ev["time"], frame=int(p[1])))
    if not units or not meta or len(presents) < 2:
        raise SystemExit("Capture not yet complete")
    window_end = presents[-1]["time"]
    invalid_budgets = []
    for u in units.values():
        b = u.get("budget", {})
        exclusive = sum(x["exclusive_ns"] for x in u["regions"].values())
        if (not b or u["invalid"] or exclusive != b["exclusive-wall-ns"] or
                b["inclusive-wall-ns"] != b["exclusive-wall-ns"] + b["children-wall-ns"] or
                abs((u["end"] - u["begin"]) * 1e6 - b["inclusive-wall-ns"]) > 2):
            invalid_budgets.append(u["id"])
    contained = [u for u in units.values() if u["begin"] >= 0 and u["end"] <= window_end]
    role_totals = {}
    for role in sorted({u["role"] for u in contained}):
        selected = [u for u in contained if u["role"] == role]
        budget, regions = Counter(), Counter()
        for u in selected:
            budget.update({k: v for k, v in u["budget"].items() if k != "cpu-valid"})
            regions.update({k: v["exclusive_ns"] for k, v in u["regions"].items()})
        role_totals[role] = dict(units=len(selected), cpu_valid=sum(u["budget"]["cpu-valid"] for u in selected),
                                budget_ns=dict(budget), exclusive_regions_ns=dict(regions))

    def brief(u):
        if not u:
            return None
        return {k: u[k] for k in ("id", "role", "tid", "replay", "fence", "group", "chunk", "begin", "end", "budget", "regions")}

    owners = {u["replay"]: u for u in units.values() if u["role"] == "owner-serial"}
    chunks = defaultdict(list)
    for u in units.values():
        if u["group"]:
            chunks[(u["replay"], u["group"])].append(u)
    groups = []
    for (replay, group), members in chunks.items():
        last = max(members, key=lambda u: u["end"])
        owner = owners.get(replay)
        spins = [s for s in scopes.values() if s["phase"] == "group-final-spin" and "end" in s and owner and
                 s["tid"] == owner["tid"] and s["begin"] <= last["end"] + .002 and s["end"] >= last["end"] - .002]
        groups.append(dict(replay=replay, group=group, members=[brief(u) for u in members], last_observed=last["id"],
                           final_spins=spins))
    gaps, previous_end = [], None
    for g in sorted(gpu, key=lambda g: g["begin"]):
        if previous_end is not None and g["begin"] > previous_end:
            ready = ready_times.get(g["ready"])
            replay = ready_links.get(g["ready"])
            owner = owners.get(replay)
            members = [u for u in units.values() if u["group"] and u["replay"] == replay and ready and u["end"] <= ready["time"] + .002]
            latest = max(members, key=lambda u: u["end"], default=None)
            gaps.append(dict(begin=previous_end, end=g["begin"], duration_ms=g["begin"]-previous_end,
                             ready=g["ready"], ready_info=ready, replay=replay, owner=brief(owner),
                             waiting_for_ready_ms=max(0, min(g["begin"], ready["time"])-previous_end) if ready else None,
                             latest_completed_chunk=brief(latest),
                             latest_chunk_to_ready_ms=ready["time"]-latest["end"] if ready and latest else None))
        previous_end = max(previous_end or g["end"], g["end"])
    complete_scopes = [s for s in scopes.values() if "end" in s]
    scope_totals = Counter()
    for s in complete_scopes:
        scope_totals[s["phase"]] += s["end"] - s["begin"]
    result = dict(source=str(source), decompressed_sha256=hashlib.sha256(raw).hexdigest(), meta=meta,
                  window=presents, window_ms=window_end, emitted_units=len(units), contained_units=len(contained),
                  invalid_budgets=invalid_budgets, diagnostic_errors=errors,
                  coverage_valid=not errors and not invalid_budgets and meta["reserved"] <= meta["capacity"] and
                                 meta["reserved"] == meta["committed"] and meta["emitted"] == len(units),
                  role_totals=role_totals, groups=groups, gpu_gaps=sorted(gaps, key=lambda g: -g["duration_ms"]),
                  scopes=complete_scopes, scope_inclusive_totals_ms=dict(scope_totals), units=list(units.values()),
                  limitations=["Unit region totals have no phase start/end offsets; do not assign them to a particular subinterval.",
                               "Different worker units overlap. Parent wall/CPU excludes nested helper units only; cross-thread totals are not elapsed time.",
                               "CPU clocks use coarse GetThreadTimes accounting; busy spins count as CPU, not useful work.",
                               "Publication create/release/use totals include their internal texture-lock waits.",
                               "The latest observed chunk is linked by replay and completion time; it is not necessarily the exclusive cause of an earlier GPU gap.",
                               "RP phase totals are inclusive and overlap; sampled draw stages are a separate measurement layer."])
    output = args.run / "work-analysis.json"
    output.write_text(json.dumps(result, indent=2))
    report = [f"Capture {presents[0]['frame']}-{presents[-1]['frame']}: {window_end:.3f} ms; coverage valid={result['coverage_valid']}; units {len(units)}."]
    for role, t in role_totals.items():
        b = t["budget_ns"]
        report.append(f"{role}: {t['units']} units; own wall {b['exclusive-wall-ns']/1e6:.3f} ms, CPU {b['exclusive-cpu-ns']/1e6:.3f} ms ({t['cpu_valid']} valid).")
        report.append("  " + "; ".join(f"{k} {v/1e6:.3f} ms" for k,v in sorted(t['exclusive_regions_ns'].items(),key=lambda x:-x[1])[:7]))
    report.append("Largest GPU idle gaps (unit phases are whole-unit aggregates):")
    for g in result["gpu_gaps"][:6]:
        last, owner = g["latest_completed_chunk"], g["owner"]
        report.append(f"  {g['begin']:.3f}-{g['end']:.3f} ({g['duration_ms']:.3f} ms), ready {g['ready']} at {g['ready_info']}, replay {g['replay']}, owner {owner['id'] if owner else None}, latest chunk {last['id'] if last else None}, chunk-to-ready {g['latest_chunk_to_ready_ms']} ms.")
    report.append("Longest observed recording groups (members overlap; do not sum their durations):")
    for g in sorted(groups, key=lambda g: max(m['end'] for m in g['members'])-min(m['begin'] for m in g['members']), reverse=True)[:3]:
        report.append(f"  Group {g['group']}, replay {g['replay']}, last chunk {g['last_observed']}, owner final-spin spans " +
                      str([(s['begin'], s['end']) for s in g['final_spins']]))
        for u in g['members']:
            top = sorted(u['regions'].items(), key=lambda x: -x[1]['exclusive_ns'])[:3]
            report.append(f"    Unit {u['id']} {u['role']} {u['begin']:.3f}-{u['end']:.3f}; CPU " +
                          f"{u['budget']['exclusive-cpu-ns']/1e6:.3f} ms; " +
                          "; ".join(f"{k} {v['exclusive_ns']/1e6:.3f} ms" for k,v in top))
    report.extend(result["limitations"])
    (args.run / "work-analysis.txt").write_text("\n".join(report)+"\n")
    print("\n".join(report[:14]))
    print(output)


if __name__ == "__main__":
    main()
