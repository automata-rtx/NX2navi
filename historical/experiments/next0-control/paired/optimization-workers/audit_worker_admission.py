"""Bound possible ordinary-worker coverage using the archived Kokiri pair."""

import argparse
from collections import Counter
import json
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from compare_guest import open_trace
from read_paired_guest import LANES, STAGES


CHUNK_DRAWS = 32  # pinned WIP27 vk_exec.c::group_chunks
DIRECT = (1, 2)  # arrays and indexed, excluding indirect and mesh
STAGE = {name: STAGES.index(name) for name in STAGES}


def used_pool(draw):
    pool = STAGE['draw_pool']
    return bool(draw.owner_ns[pool] or draw.worker_ns[pool])


def upper_bound(trace, selected_id=None, prepared=False):
    qualifying = 0
    windows = []
    for submit in trace.submissions():
        span = []
        for draw in trace.draws(submit):
            valid = (draw.kind in DIRECT and draw.shader and draw.pass_id and not draw.conflicts
                     and sum(draw.issues) and not used_pool(draw)
                     and (selected_id is None or draw.id in selected_id)
                     and (not prepared or draw.binding_flags == 4))
            if span and (not valid or draw.pass_id != span[-1].pass_id):
                if len(span) >= 2 * CHUNK_DRAWS:
                    windows.append((submit.seq, span))
                span = []
            if valid:
                qualifying += 1
                span.append(draw)
        if len(span) >= 2 * CHUNK_DRAWS:
            windows.append((submit.seq, span))
    rows = [draw for _, span in windows for draw in span]
    owner = {name: sum(row.owner_ns[STAGE[name]] for row in rows) / 1e6
             for name in ('exec', 'signature', 'declare', 'draw_prep', 'draw_bind', 'draw_resolve')}
    return dict(individual_proxy_pass=qualifying, draws_in_stretches=len(rows), count=len(windows),
                owner_ms=owner, owner_exec_less_direct_signature_ms=owner['exec']-owner['signature'],
                path_flags=Counter(row.binding_flags for row in rows),
                stretches=[dict(fence=f, length=len(span), first_id=span[0].id, last_id=span[-1].id,
                                pass_tag=f'{span[0].pass_id:016x}') for f, span in windows])


def match_ids(comparison, arm):
    return [i for parent in comparison['matched']['parent_pairs'] for block in parent['ranges']
            for i in range(block[arm]['first_draw_id'], block[arm]['last_draw_id'] + 1)]


def summarize_ordinary(old, new, pair):
    old_ids, new_ids = match_ids(pair, 'old'), match_ids(pair, 'wip27')
    old_lanes, new_lanes, old_issues, new_issues = (Counter() for _ in range(4))
    counts = Counter()
    new_kind = Counter()
    new_pool = Counter()
    for old_id, new_id in zip(old_ids, new_ids, strict=True):
        a, b = old.draw(old_id), new.draw(new_id)
        if a.kind != b.kind:
            raise ValueError('Compared archived draws have different kinds')
        new_kind[b.kind] += 1
        if used_pool(b):
            new_pool[b.kind] += 1
        if b.kind in (1, 2, 3):
            counts['ordinary_pairs'] += 1
            counts['ordinary_issue_differences'] += sum(a.issues) != sum(b.issues)
            for counter, values in ((old_lanes, a.executions), (new_lanes, b.executions),
                                    (old_issues, a.issues), (new_issues, b.issues)):
                counter.update({name: count for name, count in zip(LANES, values) if count})
    return dict(counts=counts, original_draw_kind_counts=new_kind, wip27_positive_pool_scope_by_kind=new_pool,
                old_ordinary_lanes=old_lanes, wip27_ordinary_lanes=new_lanes,
                old_ordinary_issues=old_issues, wip27_ordinary_issues=new_issues)


def audit(old, new, comparison):
    selected = set(match_ids(comparison, 'wip27'))
    sampled = Counter()
    for submit in new.submissions():
        for row in new.draws(submit):
            sampled['original_draws'] += 1
            sampled['positive_pool_scope'] += used_pool(row)
    return dict(
        sampled=sampled,
        matched=summarize_ordinary(old, new, comparison),
        every_sampled_direct_range_proxy=upper_bound(new),
        every_sampled_prepared_direct_range_proxy=upper_bound(new, prepared=True),
        matched_direct_range_proxy=upper_bound(new, selected),
        matched_prepared_direct_range_proxy=upper_bound(new, selected, prepared=True),
        limits=[
            'Positive pool scope is evidence that the draw called the set-2 pool path. An absent timer cannot exclude direct texture, storage image, sampler, named dependencies or a scope below clock granularity.',
            'Ranges are optimistic within observed rows. Group boundaries can occur inside them and the trace omits intervening guest opcode identities. Matched ranges are sparse, so their bound does not apply to the full route.',
            'Shader tags include complete selected vertex/fragment stages for ordinary draws. Mesh stage 7 was not included by the capture fingerprint loop ending at task stage 6.',
            'The prepared binding outcome is not a resource dependency proof. Old worker work is compared only for observed source ranges. No candidate is admitted by this audit.',
        ],
    )


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('old', 'new', 'comparison', 'output'):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    comparison = json.loads(args.comparison.read_text(encoding='utf-8'))
    with open_trace(args.old) as old, open_trace(args.new) as new:
        result = audit(old, new, comparison)
    args.output.write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
