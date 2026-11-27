"""Join WIP17 shadow binding samples to the scored Field movement intervals."""

import argparse
from collections import Counter, defaultdict
import csv
from dataclasses import dataclass
import gzip
import json
import math
from pathlib import Path
import random
import re
import sys


HERE = Path(__file__).resolve().parent
INTEGER_COLUMNS = (
    "frame", "world_us", "scene", "ordinal", "program", "calls", "named_calls",
    "plan_ns", "shadow_ns", "handles", "failure_stage",
)
OUTCOMES = frozenset((
    "resolved", "plan-failed", "no-named-cut", "scope-changed", "unsupported-layout", "inventory",
    "shader-identity", "recipe-missing", "shader-unresolved", "effect-shader", "source-begin",
    "source-missing", "binding-missing", "outside", "unordered", "lease-stale", "non-host",
    "not-frozen", "source-changed", "evaluator",
))
HEX = re.compile(r"[a-f0-9]{64}")
LATE = frozenset(("no-pool", "scope-changed", "pipeline-changed", "indirect",
                  "original-fallback", "original-named", "original-compatibility"))
SOURCE_COLUMNS = ("refusal_kind", "refusal_set", "refusal_binding", "guest_slot", "backing", "producer_gate", "carrier")
EXTENDED_COLUMNS = {*SOURCE_COLUMNS, "late_selection", "issued", "plan_detail", "next_same_pool_plan", "next_crossed_plans"}
SOURCE_KINDS = {0: "ubo", 1: "ssbo"}
BACKINGS = ("unknown", "zero", "driver", "snapshot", "immutable", "raw-import", "device-mirror",
            "shadow", "private", "cpu-inaccessible", "unmatched")
PRODUCER_GATES = ("unchecked", "open", "current-write", "ordered-producer-or-unsealed", "authority-changed")
CARRIERS = ("unchecked", "physical", "ordered-result")


@dataclass(frozen=True)
class Stage:
    stage: int
    pooled: bool
    identity: tuple[str, ...]

@dataclass(frozen=True)
class Plan:
    count: int
    full: int
    prefix_reason: int
    resolve_ns: int
    pool: int
    cut: int

@dataclass(frozen=True)
class Sample:
    frame: int
    world_us: int
    scene: int
    ordinal: int
    program: int
    calls: int
    named_calls: int
    plan_ns: int
    shadow_ns: int
    handles: int
    failure_stage: int
    outcome: str
    stages: tuple[Stage, ...]
    late_selection: str = ""
    issued: bool | None = None
    refusal: tuple[int, ...] = ()
    plans: tuple[Plan, ...] = ()
    next_plan: Plan | None = None
    next_crossed_plans: int | None = None


def need(predicate, message):
    if not predicate:
        raise ValueError(message)


def text_open(path):
    return gzip.open(path, "rt", encoding="utf-8") if path.suffix == ".gz" else path.open(encoding="utf-8")

def read_plan(value):
    plan = Plan(*map(int, value.split(":")))
    need(0 <= plan.count <= 32768 and plan.full in (0, 1) and 0 <= plan.prefix_reason <= 12 and
         min(plan.resolve_ns, plan.pool, plan.cut) >= 0 and (not plan.cut or plan.pool), "invalid named plan detail")
    return plan


def read_extended(row, calls):
    late = row["late_selection"]
    issued = int(row["issued"])
    need(late in LATE and issued in (0, 1), "invalid late selection or issue status")
    need(not issued or late in {"indirect", "original-fallback", "original-named", "original-compatibility"},
         "issued draw lacks a joined final binding")
    refusal = tuple(int(row[field]) for field in SOURCE_COLUMNS)
    kind, set_, binding, slot, backing, gate, carrier = refusal
    need((kind == set_ == binding == -1 or kind in SOURCE_KINDS and set_ >= 0 and binding >= 0) and
         slot >= -2 and 0 <= backing < len(BACKINGS) and 0 <= gate < len(PRODUCER_GATES) and
         0 <= carrier < len(CARRIERS), "invalid source refusal metadata")
    plans = tuple(read_plan(item) for item in row["plan_detail"].split("|"))
    need(len(plans) == calls, "planning detail count disagrees with calls")
    following = read_plan(row["next_same_pool_plan"]) if row["next_same_pool_plan"] else None
    crossed = int(row["next_crossed_plans"]) if row["next_crossed_plans"] else None
    need((following is None and crossed is None) or
         (following is not None and crossed is not None and crossed >= 0 and following.pool and
          any(plan.pool == following.pool for plan in plans)), "invalid same-pool plan join")
    return dict(late_selection=late, issued=bool(issued), refusal=refusal if kind in SOURCE_KINDS else (),
                plans=plans, next_plan=following, next_crossed_plans=crossed)


def read_sample_row(row, extended):
    need(None not in row and all(value is not None for value in row.values()), "invalid shadow CSV row width")
    values = {key: int(row[key]) for key in INTEGER_COLUMNS}
    need(all(x >= 0 for key, x in values.items() if key != "failure_stage"), "invalid unsigned shadow field")
    need(1 <= values["calls"] <= 2 and 0 <= values["named_calls"] <= values["calls"], "invalid plan counts")
    outcome = row["outcome"]
    need(outcome in OUTCOMES, f"invalid shadow outcome {outcome!r}")
    need((outcome == "resolved") == (values["handles"] > 0), "outcome and handle count disagree")
    stages = []
    for item in row["stages"].split("|") if row["stages"] else ():
        stage, pooled, *identity = item.split(":")
        stage, pooled = int(stage), int(pooled)
        need(0 <= stage <= 7 and pooled in (0, 1), "invalid stage flags")
        if identity == ["-"]:
            identity = []
        need(not identity or len(identity) == 3 and all(HEX.fullmatch(x) for x in identity),
             "invalid stage identity")
        stages.append(Stage(stage, bool(pooled), tuple(identity)))
    need(len(stages) <= 3 and len({x.stage for x in stages}) == len(stages), "invalid stage inventory")
    need(values["failure_stage"] in {-1, *(x.stage for x in stages)}, "unknown failure stage")
    details = read_extended(row, values["calls"]) if extended else {}
    return Sample(**values, outcome=outcome, stages=tuple(stages), **details)


def read_samples(path):
    with text_open(path) as stream:
        reader = csv.DictReader(stream)
        fields = set(reader.fieldnames or ())
        base = {*INTEGER_COLUMNS, "outcome", "stages"}
        need(fields in (base, base | EXTENDED_COLUMNS), "invalid shadow CSV header")
        for row in reader:
            yield read_sample_row(row, fields != base)


def interval_totals(rows, names):
    totals = Counter()
    for row in rows:
        totals.update(dict(zip(names, row[12:-2])))
    need("named_plan_calls" in totals and "named_plan_ns" in totals, "cadence has no planning denominator")
    return totals


def scope(app, first, last):
    rows = [row for row in app if first <= row[0] <= last]
    need(first < last and [row[0] for row in rows] == list(range(first, last + 1)),
         "missing, repeated, or reordered frame in movement cadence")
    need(all(a[1] < b[1] and a[2] <= b[2] for a, b in zip(rows, rows[1:])), "invalid movement clocks")
    return {row[0]: row for row in rows}


def fraction(a, b):
    return a / b if b else None


def wilson(successes, n):
    if not n:
        return None
    p = successes / n
    z = 1.959963984540054
    z2 = z * z
    width = z * math.sqrt(p * (1 - p) / n + z2 / (4 * n * n))
    center = p + z2 / (2 * n)
    adjust = 1 + z2 / n
    return [max(0.0, (center - width) / adjust), min(1.0, (center + width) / adjust)]


def time_interval(rows_by_second):
    # Time samples can be extremely skewed. Resample one-world-second blocks
    # and withhold the interval when success/failure has no observed time.
    blocks = list(rows_by_second.values())
    successes = sum(row[0] for row in blocks)
    total = sum(row[1] for row in blocks)
    if len(blocks) < 8 or not 0 < successes < total:
        return None
    rng = random.Random(1701)
    outcomes = []
    for _ in range(3000):
        draw = rng.choices(blocks, k=len(blocks))
        cost = sum(x[1] for x in draw)
        if cost:
            outcomes.append(sum(x[0] for x in draw) / cost)
    outcomes.sort()
    return [outcomes[round((len(outcomes) - 1) * p)] for p in (0.025, 0.975)] if outcomes else None


def counts():
    return Counter(samples=0, calls=0, named_calls=0, plan_ns=0, shadow_ns=0)


def add(target, row):
    target.update(samples=1, calls=row.calls, named_calls=row.named_calls, plan_ns=row.plan_ns, shadow_ns=row.shadow_ns)


def coverage_for(row, cohort):
    pooled = [stage for stage in row.stages if stage.pooled]
    if not pooled or any(not stage.identity or any(x == "0" * 64 for x in stage.identity) for stage in pooled):
        return "unidentified"
    classes = [cohort.get(stage.identity) for stage in pooled]
    if any(x is None for x in classes):
        return "outside_census"
    return "all_finite" if all(x == "finite" for x in classes) else "known_unresolved"


def analyze(samples, app, work_names, first, last, rate, cohort, world_range=None):
    bounded = scope(app, first, last)
    world_first, world_last = bounded[first][2], bounded[last][2]
    need(0 <= world_first < world_last, "invalid movement world clock")
    frames = {frame: row for frame, row in bounded.items() if frame > first and (
        world_range is None or world_range[0] < row[2] <= world_range[1]
    )}
    totals = interval_totals(list(frames.values()), work_names)
    work = {name: 12 + work_names.index(name) for name in ("named_plan_calls", "named_plan_ns")}
    joined = counts()
    outcomes, identities, groups, layouts, late_selection, refusal_groups = (defaultdict(counts) for _ in range(6))
    repair, repair_by_source = Counter(), defaultdict(Counter)
    resolved_and_issued = counts()
    cost_blocks = defaultdict(lambda: [0, 0])
    by_frame = Counter()
    seen = Counter()
    rejected_by_frame = 0
    candidate_examples = []
    heaviest = 0
    for sample in samples:
        # In synchronous replay the counter is incremented immediately before
        # its present consumes cadence. A binding starts in the preceding count.
        present_frame = sample.frame + 1
        if present_frame not in frames:
            rejected_by_frame += 1
            continue
        seen[sample.scene, sample.ordinal] += 1
        by_frame[present_frame] += 1
        heaviest = max(heaviest, sample.plan_ns)
        outcome = sample.outcome
        identity = coverage_for(sample, cohort)
        in_world = world_first <= sample.world_us <= world_last
        if world_range is not None:
            in_world &= world_range[0] < sample.world_us <= world_range[1]
        if not in_world:
            outcome = "world-boundary-disagreement"
        elif outcome == "resolved" and identity != "all_finite":
            outcome = "resolved-identity-disagreement"
        add(joined, sample)
        add(outcomes[outcome], sample)
        add(identities[identity], sample)
        if outcome == "unsupported-layout":
            stages = tuple((s.stage, s.pooled) for s in sample.stages)
            add(layouts[stages, identity], sample)
        stages = tuple((s.stage, s.pooled, s.identity) for s in sample.stages if s.pooled)
        add(groups[outcome, sample.failure_stage, stages], sample)
        if sample.late_selection:
            add(late_selection[sample.late_selection, sample.issued], sample)
            if outcome == "resolved" and sample.issued:
                add(resolved_and_issued, sample)
        if sample.refusal:
            add(refusal_groups[outcome, sample.failure_stage, sample.refusal], sample)
        if sample.plans:
            observations = Counter(detail_rows=1, sampled_resolve_ns=sum(plan.resolve_ns for plan in sample.plans))
            baseline = sample.plans[-1]
            full = [plan for plan in sample.plans if plan.full]
            if full:
                observations.update(full_plan_rows=1, full_plan_calls=len(full), full_rows_plan_ns=sample.plan_ns,
                                    full_plan_cells=sum(plan.count for plan in full))
                for plan in full:
                    observations[f"prefix_reason_{plan.prefix_reason}"] += 1
                if sample.next_plan:
                    observations.update(full_rows_with_same_pool_successor=1,
                        same_pool_successor_plan_cells=sample.next_plan.count,
                        same_pool_successor_resolve_ns=sample.next_plan.resolve_ns,
                        same_pool_successor_full=sample.next_plan.full,
                        same_pool_successor_same_cut=int(baseline.cut == sample.next_plan.cut))
            repair.update(observations)
            repair_by_source[outcome].update(observations)
        block = cost_blocks[frames[present_frame][2] // 1000000]
        block[1] += sample.plan_ns
        if outcome == "resolved":
            block[0] += sample.plan_ns
            candidate_examples.append(sample.handles)
    candidates = outcomes["resolved"]
    present_count = len(frames)
    all_calls, all_time = totals["named_plan_calls"], totals["named_plan_ns"]
    unsampled_plan_ns = sum(row[work["named_plan_ns"]] for frame, row in frames.items() if frame not in by_frame)
    top = sorted(outcomes.items(), key=lambda item: (-item[1]["plan_ns"], -item[1]["calls"], item[0]))
    blocker = next((name for name, _ in top if name != "resolved"), None)
    top_groups = sorted(groups.items(), key=lambda item: (-item[1]["plan_ns"], -item[1]["calls"], item[0]))
    return {
        "samples": dict(joined),
        "full_cadence": {"presents": present_count, "plan_calls": all_calls, "plan_ns": all_time,
                         "plan_ms_per_present": fraction(all_time / 1e6, present_count),
                         "first_movement_world_us": world_first, "last_movement_world_us": world_last},
        "outcomes": {name: dict(measure, observed_plan_time_share=fraction(measure["plan_ns"], joined["plan_ns"]),
                                 expanded_sample_plan_ms_per_present=fraction(measure["plan_ns"] * rate / 1e6, present_count))
                     for name, measure in top},
        "pooled_stage_identity": dict(sorted(identities.items())),
        "late_selection": [
            {"selection": selection, "issued": issued, **measure}
            for (selection, issued), measure in sorted(late_selection.items())
        ],
        "pre_source_resolved_and_later_issued": dict(resolved_and_issued),
        "top_source_refusal_metadata": [
            {"outcome": reason, "stage": stage, "kind": SOURCE_KINDS[kind], "set": set_, "binding": binding,
             "guest_slot": slot, "backing": BACKINGS[backing], "producer_gate": PRODUCER_GATES[gate],
             "carrier": CARRIERS[carrier], **measure}
            for (reason, stage, (kind, set_, binding, slot, backing, gate, carrier)), measure in
                sorted(refusal_groups.items(), key=lambda item: (-item[1]["plan_ns"], item[0]))[:12]
        ],
        "named_repair_observations": dict(repair),
        "named_repair_by_pre_source_outcome": dict(sorted(repair_by_source.items())),
        "unsupported_layout_groups": [
            {"stages": stages, "identity_coverage": identity, **measure}
            for (stages, identity), measure in sorted(layouts.items(), key=lambda item: (-item[1]["plan_ns"], item[0]))
        ],
        "top_cost_groups": [
            {"outcome": name, "failure_stage": stage, "pooled_stage_identities": identity, **measure}
            for (name, stage, identity), measure in top_groups[:10]
        ],
        "highest_sampled_cost_blocker": blocker,
        "resolved": {
            "attempt_share": fraction(candidates["samples"], joined["samples"]),
            "attempt_share_wilson_95_nominal": wilson(candidates["samples"], joined["samples"]),
            "plan_call_share": fraction(candidates["calls"], joined["calls"]),
            "named_cut_call_share": fraction(candidates["named_calls"], joined["named_calls"]),
            "observed_plan_time_share": fraction(candidates["plan_ns"], joined["plan_ns"]),
            "block_bootstrap_time_share_95_descriptive": time_interval(cost_blocks),
            "expanded_sample_plan_ms_per_present": fraction(candidates["plan_ns"] * rate / 1e6, present_count),
            "maximum_distinct_handles_in_a_successful_sample": max(candidate_examples, default=None),
        },
        "sample_audit": {
            "started_outside_frame_window": rejected_by_frame,
            "presents_with_samples": len(by_frame),
            "world_second_blocks_with_samples": len(cost_blocks),
            "repeat_attempts_at_ordered_position": sum(n - 1 for (scene, ordinal), n in seen.items() if scene and ordinal),
            "expanded_sample_calls_divided_by_cadence_calls": fraction(joined["calls"] * rate, all_calls),
            "expanded_sample_time_divided_by_cadence_time": fraction(joined["plan_ns"] * rate, all_time),
            "highest_cost_row_share_of_sampled_time": fraction(heaviest, joined["plan_ns"]),
            "plan_time_share_in_frames_without_samples": fraction(unsampled_plan_ns, all_time),
            "world_boundary_disagreements": outcomes["world-boundary-disagreement"]["samples"],
            "resolved_identity_disagreements": outcomes["resolved-identity-disagreement"]["samples"],
        },
    }


def archive(run, name):
    candidates = [path for path in (run / name, run / (name + ".gz")) if path.is_file()]
    need(len(candidates) == 1, f"expected a single artifact named {name} or {name}.gz")
    return candidates[0]


def receipt(log, size):
    markers = re.findall(
        r"(?:route cadence marker: (movement-(?:start|end)) frame=|"
        r"segment: '(movement-(?:start|end))' starts at frame )(\d+)", log
    )
    need([a or b for a, b, _ in markers] == ["movement-start", "movement-end"], "missing or repeated route markers")
    captures = re.findall(r"finite handle shadow: rate=(\d+) attempted=(\d+) stored=(\d+) complete=([01]) written=([01])", log)
    need(len(captures) == 1, "missing or repeated shadow exit receipt")
    rate, attempted, stored, complete, written = map(int, captures[0])
    need(rate == 128 and stored == size and stored <= 8192 and attempted >= stored and written == 1,
         "shadow receipt disagrees with rows")
    need(bool(complete) == (attempted == stored), "shadow completeness flags disagree")
    need("overflow=0 complete=1" in log, "incomplete cadence recorder")
    need(re.search(r"NX2NAVI_REPLAY_ASYNC=0\b", log) and not re.search(r"NX2NAVI_REPLAY_ASYNC=1\b", log),
         "same-frame joining requires confirmed synchronous replay")
    return int(markers[0][2]), int(markers[1][2]), rate, attempted, stored, bool(complete)


def read_report(run, census, samples=None):
    # Use the benchmark's reader and shared work counter ordering.
    sys.path.insert(0, str(HERE.parent))
    from match_score import BUNDLE

    with text_open(archive(run, "game.log")) as stream:
        log = stream.read()
    if samples is None:
        samples = list(read_samples(archive(run, "finite-handles.csv")))
    first, last, rate, attempted, stored, complete = receipt(log, len(samples))
    app, _, _ = BUNDLE["read_capture"](archive(run, "cadence.bin"))
    names = BUNDLE["WORK"][:-2] + BUNDLE["EXTRA"] + BUNDLE["PRECISION"]
    rows = json.loads(census.read_bytes())["shaders"]
    cohort = {
        (row["input_id"], row["shader_cache_key"], row["translated_sha256"]): row["classification"]
        for row in rows if row["classification"] in ("finite", "fallback")
    }
    note = json.loads((run / "run.json").read_bytes())
    need(note.get("engine") == "nx" and note.get("scene") == "field", "expected NX Hyrule Field capture")
    movement = analyze(samples, app, names, first, last, rate, cohort)
    stress = analyze(samples, app, names, first, last, rate, cohort, (24000000, 32000000))
    return {
        "run": str(run),
        "exe_sha256": note["exe_sha256"],
        "route_sha256": note["route_sha256"],
        "timing_scored": note.get("timing_scored", False),
        "sample_rate": rate,
        "shadow_attempted": attempted,
        "shadow_stored": stored,
        "shadow_complete": complete,
        "scope_confirmed": complete and note.get("timing_scored", False) and bool(movement["samples"]["samples"])
            and not movement["sample_audit"]["world_boundary_disagreements"]
            and not movement["sample_audit"]["resolved_identity_disagreements"],
        "first_present_exclusive": first,
        "last_present_inclusive": last,
        "movement": movement,
        "field_stress_seconds_24_to_32": stress,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("--census", type=Path, default=HERE / "field-census.json")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    report = json.dumps(read_report(args.run, args.census), indent=2) + "\n"
    if args.output:
        args.output.write_text(report, encoding="utf-8")
    else:
        print(report, end="")


if __name__ == "__main__":
    main()
