"""Compare executed original draw ranges in the two archived Kokiri captures."""

import argparse
from collections import Counter, defaultdict
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
from statistics import median
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from compare_guest import open_trace
from read_paired_guest import BINDING_FLAGS, BOUNDARY_KINDS, LANES, STAGES


@dataclass(slots=True)
class Stream:
    submit: object
    rows: list
    marks: list
    period: int
    words: list
    anchors: dict


@dataclass(frozen=True, slots=True)
class Range:
    old: int
    new: int
    size: int


def tagged(draw):
    return bool(draw.shader and draw.pass_id and not draw.conflicts)


def word(draw):
    # Geometry already includes the original SET_RT ordinal. Actual pass formats are separate.
    return (draw.kind, draw.shape, draw.shader, draw.pass_id)


def key(rows, words, begin, count):
    ordinal = rows[begin].original_ordinal
    return tuple((rows[i].original_ordinal - ordinal, words[i]) for i in range(begin, begin + count))


def streams(trace, width):
    boundaries = defaultdict(list)
    for boundary in trace.boundaries():
        boundaries[boundary.seq].append(boundary)
    results = []
    coverage = Counter()
    full = Counter()
    for submit in trace.submissions():
        marks = boundaries[submit.seq]
        names = {BOUNDARY_KINDS[b.kind] for b in marks}
        coverage['captured_submits'] += 1
        coverage['parked_submits'] += 'parked' in names
        coverage['unsupported_submits'] += 'unsupported' in names
        if not submit.draw_count:
            continue
        rows = list(trace.draws(submit))
        full[submit.opcode_hash, submit.original_ops, submit.draw_count] += 1
        coverage['draw_bearing_submits'] += 1
        coverage['parked_draw_bearing_submits'] += 'parked' in names
        coverage['original_draws'] += len(rows)
        for row in rows:
            executed = bool(sum(row.executions))
            issued = bool(sum(row.issues))
            coverage['executed_original_draws'] += executed
            coverage['issued_original_draws'] += issued
            coverage['executed_without_issue'] += executed and not issued
            coverage['tagged_original_draws'] += tagged(row)
            coverage['conflicting_tags'] += bool(row.conflicts)
            coverage['exact_alignment_eligible_draws'] += executed and issued and tagged(row)
            if executed and not issued:
                coverage[f'no_issue_kind_{row.kind}'] += 1
                coverage['no_issue_with_binding'] += bool(row.binding_flags)
                coverage['no_issue_with_retry'] += bool(sum(row.retries))
        words = [word(row) if tagged(row) and sum(row.executions) and sum(row.issues) else None for row in rows]
        anchors = {}
        passed = 0
        for i, token in enumerate(words):
            if token is None:
                passed = 0
                continue
            passed = passed + 1 if passed and words[i - 1][-1] == token[-1] else 1
            if passed >= width:
                start = i + 1 - width
                anchor = key(rows, words, start, width)
                # Repeated starts in the same original submission provide no unique local anchor.
                anchors[anchor] = start if anchor not in anchors else -1
        period = (submit.world_us - trace.config.begin_us) // trace.config.slice_period_us
        results.append(Stream(submit, rows, marks, period, words, anchors))
    return results, coverage, full


def extend(old, new, i, j, width):
    delta = old.rows[i].original_ordinal - new.rows[j].original_ordinal
    pass_id = old.words[i][-1]

    def follows(a, b):
        return (0 <= a < len(old.rows) and 0 <= b < len(new.rows) and old.words[a] is not None
                and old.words[a][-1] == pass_id and old.words[a] == new.words[b]
                and old.rows[a].original_ordinal - new.rows[b].original_ordinal == delta)

    begin = 0
    while follows(i + begin - 1, j + begin - 1):
        begin -= 1
    end = width
    while follows(i + end, j + end):
        end += 1
    return Range(i + begin, j + begin, end - begin)


def align(old, new, width):
    shared = old.anchors.keys() & new.anchors.keys()
    starts = sorted((old.anchors[token], new.anchors[token]) for token in shared
                    if old.anchors[token] >= 0 and new.anchors[token] >= 0)
    ranges = []
    covered_by_diagonal = {}
    for i, j in starts:
        if covered_by_diagonal.get(i - j, 0) >= i + width:
            continue
        item = extend(old, new, i, j, width)
        ranges.append(item)
        covered_by_diagonal[i - j] = item.old + item.size

    # Longest ordered, disjoint chain within this pair of original submits.
    ranges.sort(key=lambda item: (item.old, item.new))
    best = []
    for i, item in enumerate(ranges):
        candidates = (best[j] for j, other in enumerate(ranges[:i])
                      if other.old + other.size <= item.old and other.new + other.size <= item.new)
        size, chain = max(candidates, default=(0, ()), key=lambda item: item[0])
        best.append((size + item.size, (*chain, item)))
    return max(best, default=(0, ()), key=lambda item: item[0])


def pair_streams(old, new, width):
    windows = defaultdict(lambda: ([], []))
    for streams_in_arm, side in ((old, 0), (new, 1)):
        for stream in streams_in_arm:
            windows[stream.period][side].append(stream)
    pairs = []
    for period, (left, right) in sorted(windows.items()):
        # Match parents in order within each shared 250 ms sampling bin. Prefer the larger exact
        # range coverage, then the smaller world-time delta. A parent appears in at most one pair.
        previous = [(0, 0, ()) for _ in range(len(right) + 1)]
        for a in left:
            current = [(0, 0, ())]
            for j, b in enumerate(right):
                choices = [previous[j + 1], current[-1]]
                size, payload = align(a, b, width)
                if size:
                    count, distance, selected = previous[j]
                    delta = abs(a.submit.world_us - b.submit.world_us)
                    choices.append((count + size, distance - delta, (*selected, (period, a, b, payload))))
                current.append(max(choices, key=lambda item: item[:2]))
            previous = current
        pairs.extend(previous[-1][2])
    return pairs


def range_summary(rows):
    counters = [Counter() for _ in range(6)]
    executions, issues, retries, owner, worker, binding = counters
    bind_total, resolve_total = Counter(), Counter()
    bind_stage, resolve_stage = (STAGES.index(name) for name in ('draw_bind', 'draw_resolve'))
    for draw in rows:
        for lane, count in zip(LANES, draw.executions):
            executions[lane] += count
        for lane, count in zip(LANES, draw.issues):
            issues[lane] += count
        for lane, count in zip(LANES, draw.retries):
            retries[lane] += count
        for names, values in ((owner, draw.owner_ns), (worker, draw.worker_ns)):
            for stage, ns in zip(STAGES, values):
                names[stage] += ns
        for i, name in enumerate(BINDING_FLAGS):
            binding[name] += bool(draw.binding_flags & (1 << i))
            if draw.binding_flags & (1 << i):
                bind_total[name] += draw.owner_ns[bind_stage]
                resolve_total[name] += draw.owner_ns[resolve_stage]
        binding['conflicts'] += bool(draw.binding_conflicts)
    return dict(executions=+executions, issues=+issues, retries=+retries, binding=+binding,
                owner_ms={k: v / 1e6 for k, v in owner.items() if v},
                worker_ms={k: v / 1e6 for k, v in worker.items() if v},
                owner_binding_ms_by_recorded_outcome={k: v / 1e6 for k, v in bind_total.items() if v},
                owner_resolve_ms_by_recorded_outcome={k: v / 1e6 for k, v in resolve_total.items() if v})


def submit_info(stream):
    s = stream.submit
    first_host = min((b.ns for b in stream.marks if BOUNDARY_KINDS[b.kind] == 'host_submit' and b.ns >= s.begin_ns),
                     default=None)
    return dict(fence=s.seq, frame=s.frame, world_us=s.world_us, opcode_hash=f'{s.opcode_hash:016x}',
                original_ops=s.original_ops, original_draws=s.draw_count,
                replay_ms=(s.end_ns - s.begin_ns) / 1e6,
                registration_ms=s.owner_ns[STAGES.index('registration')] / 1e6,
                first_host_submit_ms=(first_host-s.begin_ns) / 1e6 if first_host is not None else None,
                boundaries=Counter(BOUNDARY_KINDS[b.kind] for b in stream.marks))


def summarize(pairs):
    summaries = []
    all_rows = ([], [])
    issue_differences = 0
    for period, old, new, ranges in pairs:
        run_summaries = []
        for item in ranges:
            sides = (old.rows[item.old:item.old + item.size], new.rows[item.new:item.new + item.size])
            differences = sum(sum(a.issues) != sum(b.issues) for a, b in zip(*sides))
            issue_differences += differences
            fingerprint = hashlib.sha256()
            ordinal = sides[0][0].original_ordinal
            for d in sides[0]:
                fingerprint.update(struct.pack('<IIQQQ', d.original_ordinal - ordinal, *word(d)))
            location = []
            for i, rows in enumerate(sides):
                all_rows[i].extend(rows)
                location.append(dict(first_draw_id=rows[0].id, last_draw_id=rows[-1].id,
                                     first_original_op=rows[0].original_ordinal,
                                     last_original_op=rows[-1].original_ordinal))
            run_summaries.append(dict(draws=item.size, signature=fingerprint.hexdigest(),
                                      old=location[0], wip27=location[1],
                                      differing_issue_counts=differences))
        summaries.append(dict(slice=period, old=submit_info(old), wip27=submit_info(new), ranges=run_summaries))
    totals = [range_summary(rows) for rows in all_rows]
    return dict(paired_parent_submits=len(pairs), shared_sample_bins=len({p[0] for p in pairs}),
                matched_ranges=sum(len(p[3]) for p in pairs), matched_original_draws_per_arm=len(all_rows[0]),
                differing_issue_counts=issue_differences, largest_range=max((r.size for p in pairs for r in p[3]), default=0),
                median_parent_world_delta_us=median(abs(p[1].submit.world_us - p[2].submit.world_us) for p in pairs) if pairs else None,
                old=totals[0], wip27=totals[1], parent_pairs=summaries)


def compare(old_trace, new_trace, width):
    old_config, new_config = old_trace.config, new_trace.config
    sampling = (old_config.begin_us, old_config.end_us, old_config.slice_period_us, old_config.slice_width_us)
    if sampling != (new_config.begin_us, new_config.end_us, new_config.slice_period_us, new_config.slice_width_us):
        raise ValueError('The captures used different sample clocks')
    old, old_coverage, old_full = streams(old_trace, width)
    new, new_coverage, new_full = streams(new_trace, width)
    old_bins, new_bins = {s.period for s in old}, {s.period for s in new}
    result = summarize(pair_streams(old, new, width))
    count = result['matched_original_draws_per_arm']
    return dict(sampling=dict(begin_us=sampling[0], end_us=sampling[1], period_us=sampling[2], width_us=sampling[3],
                              old_draw_sample_bins=sorted(old_bins), wip27_draw_sample_bins=sorted(new_bins),
                              bins_with_draw_samples_in_both=sorted(old_bins & new_bins)),
                unique_anchor_length=width, complete_heavy_opcode_shapes_shared=len(old_full.keys() & new_full.keys()),
                coverage=dict(old=old_coverage, wip27=new_coverage),
                out_of_alignment_eligible_draws=dict(old=old_coverage['exact_alignment_eligible_draws'] - count,
                                                     wip27=new_coverage['exact_alignment_eligible_draws'] - count),
                matched=result,
                limits=[
                    'Original submissions may park. Rows attributed to the original execution remain eligible before the park. Resumed effects and unrelated parked continuations have no original draw correspondence here.',
                    'Equal source ranges require tagged, issued, consecutive original draw rows, normalized relative original opcode positions, and exact kind/shape/shader/active-pass signatures. A repeated anchor within a parent is ambiguous and cannot seed alignment.',
                    'The original opcode hash is submission-wide. Opcodes between matched draws, resource bytes, dependency identity and final image equivalence are not established by the range fingerprint.',
                    'The two runs occupy the same route window, but durations and movement samples differ. Matching uses shared 250 ms clock bins, not equal frames or proof of identical position.',
                    'A missing native issue is separate from a missing or parked original draw. Generic recorder issues are producer requests, and named tape issues are consumer calls. Parent host-submit clocks cover more than the matched range.',
                    'Stage times can be nested. Worker time can overlap the owner. Probe time is measured separately, and the capture altered delivered timing.',
                ])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('old', 'new', 'output'):
        parser.add_argument(name, type=Path)
    parser.add_argument('--width', type=int, default=8)
    args = parser.parse_args()
    if args.width < 2:
        parser.error('--width must be at least two draws')
    with open_trace(args.old) as older, open_trace(args.new) as newer:
        report = compare(older, newer, args.width)
    args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print({name: value for name, value in report['matched'].items() if not isinstance(value, (list, dict))})
