"""Match original guest submissions, or bounded sequences within the same guest pass."""
from collections import Counter, defaultdict
from contextlib import contextmanager
import argparse
import gzip
import hashlib
import json
from pathlib import Path
import shutil
from statistics import median
import struct
import tempfile

from read_paired_guest import BINDING_FLAGS, BOUNDARY_KINDS, LANES, STAGES, Trace


@contextmanager
def open_trace(path):
    with tempfile.TemporaryDirectory(dir=path.parent) as tmp:
        source = path
        if path.suffix == ".gz":
            source = Path(tmp) / "trace"
            with gzip.open(path, "rb") as inp, source.open("wb") as out:
                shutil.copyfileobj(inp, out)
        with Trace(source) as trace:
            trace.verify()
            yield trace


def identity(rows):
    signature = hashlib.blake2b(digest_size=24)
    start = rows[0].original_ordinal
    for d in rows:
        signature.update(struct.pack("<IIQQQ", d.original_ordinal-start, d.kind, d.shape, d.shader, d.pass_id))
    return signature.digest()


def sequences(trace, mode):
    boundaries = defaultdict(list)
    for event in trace.boundaries():
        boundaries[event.seq].append(event)
    index = defaultdict(list)
    for submit in trace.submissions():
        if not submit.draw_count:
            continue
        if any(BOUNDARY_KINDS[b.kind] in ("unsupported", "parked") for b in boundaries[submit.seq]):
            continue
        rows = list(trace.draws(submit))
        period = (submit.world_us - trace.config.begin_us) // trace.config.slice_period_us
        if mode == "submission":
            portions = [(0, len(rows))]
        else:
            portions = []
            first = 0
            while first < len(rows):
                end = first + 1
                while end < len(rows) and rows[end].pass_id == rows[first].pass_id:
                    end += 1
                if mode == "pass":
                    portions.append((first,end))
                else:
                    portions.extend((start, start+8) for start in range(first,end-7,8))
                first = end
        for start, end in portions:
            chunk = rows[start:end]
            if any(d.conflicts or not (d.shader and d.pass_id and sum(d.executions)) for d in chunk):
                continue
            if mode != "submission" and len(chunk) < 2:
                continue
            key = (period, identity(chunk), len(chunk), submit.opcode_hash if mode == "submission" else None,
                   submit.original_ops if mode == "submission" else None,
                   chunk[0].original_ordinal if mode == "submission" else None)
            index[key].append((submit, chunk[0].id, len(chunk)))
    return index, boundaries


def match(old, new, mode):
    left, left_bounds = sequences(old,mode)
    right, right_bounds = sequences(new,mode)
    pairs = []
    for key in left.keys() & right.keys():
        # A repeated signature in one submission has ambiguous local identity.
        eligible = []
        for occurrences in (left[key], right[key]):
            counts = Counter(s.seq for s, _, _ in occurrences)
            eligible.append([r for r in occurrences if counts[r[0].seq] == 1])
        pool, targets = eligible
        for b in sorted(targets,key=lambda x:x[0].world_us):
            if not pool:
                break
            i = min(range(len(pool)),key=lambda j:abs(pool[j][0].world_us-b[0].world_us))
            pairs.append((pool.pop(i), b))
    summaries = []
    for arm, trace, boundaries in [(0,old,left_bounds),(1,new,right_bounds)]:
        times, work, retry, issues = Counter(), Counter(), Counter(), Counter()
        seen = {}; spans=[]; native=[]
        for pair in pairs:
            submit, first, length = pair[arm]
            seen[submit.seq] = submit
            for i in range(first, first+length):
                d = trace.draw(i)
                for lane,n in zip(LANES,d.executions): work[lane] += n
                for lane,n in zip(LANES,d.issues): issues[lane] += n
                for lane,n in zip(LANES,d.retries): retry[lane] += n
                for stage,n in zip(STAGES,d.owner_ns): times[stage] += n
        for seq, submit in seen.items():
            spans.append((submit.end_ns-submit.begin_ns)/1e6)
            calls = [b.ns for b in boundaries[seq] if BOUNDARY_KINDS[b.kind] == "host_submit" and b.ns>=submit.begin_ns]
            if calls: native.append((min(calls)-submit.begin_ns)/1e6)
        summaries.append(dict(original_submissions=len(seen), frames=len({s.frame for s in seen.values()}),
                              lane_executions=work, issues=issues, retries=retry,
                              owner_ms={k:round(v/1e6,5) for k,v in times.items() if v},
                              parent_median_replay_span_ms=median(spans) if spans else None,
                              parent_median_first_host_submit_ms=median(native) if native else None,
                              parents_with_host_submit=len(native)))
    mismatched = 0
    for a,b in pairs:
        for i in range(a[2]):
            if sum(old.draw(a[1]+i).issues) != sum(new.draw(b[1]+i).issues):
                mismatched += 1
    return dict(matching_sequences=len(pairs), matching_original_draws=sum(p[0][2] for p in pairs),
                differing_issue_count_draws=mismatched, earlier=summaries[0],wip27=summaries[1])


def arm_work(trace):
    totals = [Counter() for _ in range(3)]
    by_frame = Counter()
    outcomes = Counter()
    owner_binding = Counter()
    coverage = Counter()
    resolve = STAGES.index("draw_resolve")
    for s in trace.submissions():
        by_frame[s.frame] += 1
        for stage,ns in zip(STAGES,s.owner_ns):
            totals[0][stage] += ns
        seen = set()
        for d in trace.draws(s):
            coverage["original"] += 1
            coverage["executed"] += bool(sum(d.executions))
            coverage["issued"] += bool(sum(d.issues))
            coverage["tagged"] += bool(d.shader and d.pass_id and not d.conflicts)
            for dest,times in zip(totals[1:],(d.owner_ns,d.worker_ns)):
                for stage,ns in zip(STAGES,times):
                    dest[stage] += ns
            for i,name in enumerate(BINDING_FLAGS):
                if d.binding_flags & (1 << i):
                    outcomes[name] += 1
                    owner_binding[name] += d.owner_ns[resolve]
            guard = (d.shader,d.pass_id,d.binding_identity)
            if d.binding_identity and not d.binding_conflicts:
                if guard in seen:
                    outcomes["repeated_digest_same_submission"] += 1
                    owner_binding["repeated_digest_same_submission"] += d.owner_ns[resolve]
                seen.add(guard)
    return dict(captured_frames=len(by_frame), submissions_per_frame=Counter(by_frame.values()),coverage=coverage,
                total_ms={n:{s:round(v/1e6,4) for s,v in row.most_common() if v}
                          for n,row in zip(("submission_owner","draw_owner","draw_worker"),totals)},
                binding_outcomes=outcomes, owner_resolve_ms_by_outcome={s:round(v/1e6,4) for s,v in owner_binding.items()})


if __name__ == "__main__":
    p=argparse.ArgumentParser(description=__doc__)
    for name in ("old","new","output"):
        p.add_argument(name,type=Path)
    args=p.parse_args()
    with open_trace(args.old) as old, open_trace(args.new) as new:
        results={m:match(old,new,m) for m in ("submission","pass","slice")}
        results["captured_draws"]=[old.config.draw_count,new.config.draw_count]
        results["arm_work"]={"earlier":arm_work(old),"wip27":arm_work(new)}
        results["limits"]="Each matching method is independent and overlaps the others. Timing categories may nest. Parent host submit time includes other draws. Matching command structure does not establish equal texture contents or justify dropping a correctness check."
        args.output.write_text(json.dumps(results,indent=2)+"\n")
        for k in ("submission","pass","slice"):
            print(k,results[k]["matching_sequences"],results[k]["matching_original_draws"],results[k]["differing_issue_count_draws"])
