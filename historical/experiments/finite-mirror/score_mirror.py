"""Score exact failed-word provenance alongside the Field shadow workload."""

import argparse
from collections import Counter, defaultdict
import csv
from dataclasses import dataclass
import json
from pathlib import Path
import re
import sys


HERE = Path(__file__).resolve().parent
BASE = HERE.parent / "finite-handles"
sys.path.insert(0, str(BASE))
from score_shadow import (BACKINGS, CARRIERS, EXTENDED_COLUMNS, INTEGER_COLUMNS, PRODUCER_GATES,
                          SOURCE_KINDS, archive, fraction, need, read_report, read_sample_row,
                          text_open, time_interval)


MIRROR_COLUMNS = (
    "mirror_interval", "mirror_ticket", "mirror_status", "mirror_generation", "mirror_source", "mirror_outcome",
    "copy_joined", "copy_generation", "copy_source", "copy_outcome", "copy_stability",
)
STATUS = ("none", "pending", "ready", "history-gap", "unknown")
SOURCE = ("unknown", "import", "cpu-snapshot", "mixed")
OUTCOME = ("unknown", "awaiting", "recorded-unhanded", "handed", "completed", "discarded", "partial", "superseded")
STABILITY = ("unknown", "same-tracked-producer", "different-tracked-producer")


@dataclass(frozen=True)
class MirrorWord:
    interval: int = 0
    ticket: int = 0
    status: int = 0
    generation: int = 0
    source: int = 0
    outcome: int = 0
    joined: int = 0
    copy_generation: int = 0
    copy_source: int = 0
    copy_outcome: int = 0
    stability: int = 0

    def validate(self):
        need(self.status in range(len(STATUS)) and self.source in range(len(SOURCE)) and
             self.copy_source in range(len(SOURCE)) and self.outcome in range(len(OUTCOME)) and
             self.copy_outcome in range(len(OUTCOME)) and self.stability in range(len(STABILITY)) and
             self.joined in (0, 1), "invalid numeric mirror evidence")
        need(min(self.interval, self.ticket, self.generation, self.copy_generation) >= 0,
             "negative mirror identity")
        need(not self.ticket or self.interval and self.status, "ticket lacks an exact probed word")
        need(not self.joined or self.ticket, "joined result lacks a ticket")
        need(self.joined or not any((self.copy_generation, self.copy_source, self.copy_outcome, self.stability)),
             "producer result lacks an exact join")

    def disposition(self):
        if self.status == 0:
            return "no-inspection"
        if self.status == 2:
            return "previous-copy-ready-on-device"
        if self.status == 3:
            return "history-gap"
        if self.status == 4:
            return "unknown-at-observer"
        if self.joined and self.copy_outcome in (3, 4):
            if self.copy_source == 1:
                return "later-import-copy"
            if self.copy_source == 2:
                return "later-cpu-snapshot-copy"
            return "later-copy-unproved-source"
        if self.joined and self.copy_outcome in (5, 6, 7):
            return OUTCOME[self.copy_outcome]
        return "pending-without-handed-copy"


def read_packets(path):
    fields = {*INTEGER_COLUMNS, "outcome", "stages", *EXTENDED_COLUMNS, *MIRROR_COLUMNS}
    packets = []
    with text_open(path) as stream:
        reader = csv.DictReader(stream)
        need(set(reader.fieldnames or ()) == fields, "invalid mirror shadow CSV header")
        for row in reader:
            sample = read_sample_row(row, True)
            word = MirrorWord(*(int(row[column]) for column in MIRROR_COLUMNS))
            word.validate()
            if word.status or word.interval or word.ticket or word.generation:
                need(sample.outcome == "non-host" and len(sample.refusal) == 7 and sample.refusal[4] == 6,
                     "mirror evidence is not attached to a failed device mirror word")
            packets.append((sample, word))
    return packets


def timing(sample):
    return Counter(samples=1, calls=sample.calls, plan_ns=sample.plan_ns,
                   pending_resolve_ns=sum(plan.resolve_ns for plan in sample.plans),
                   plan_cells=sum(plan.count for plan in sample.plans), issued=int(sample.issued or False))


def rank(groups, keys, cost="plan_ns", n=12):
    return [dict(zip(keys, key), **measures) for key, measures in
            sorted(groups.items(), key=lambda item: (-item[1][cost], item[0]))[:n]]


def summarize(packets, report):
    movement = report["movement"]
    first, last = report["first_present_exclusive"], report["last_present_inclusive"]
    first_world = movement["full_cadence"]["first_movement_world_us"]
    last_world = movement["full_cadence"]["last_movement_world_us"]
    disposition = defaultdict(Counter)
    failures = defaultdict(Counter)
    all_rows, mirror_rows, probe_rows, identified_rows = Counter(), Counter(), Counter(), Counter()
    resolved = Counter()
    by_word = defaultdict(Counter)
    word_draws, word_scenes = defaultdict(set), defaultdict(set)
    word_generations = defaultdict(lambda: defaultdict(set))
    later_import = defaultdict(lambda: [0, 0])
    for sample, word in packets:
        if not first <= sample.frame < last:
            continue
        measured = timing(sample)
        all_rows.update(measured)
        window = first_world <= sample.world_us <= last_world
        block = later_import[sample.world_us // 1000000]
        block[1] += sample.plan_ns
        if not window:
            continue
        if sample.outcome == "resolved":
            resolved.update(measured)
        if sample.outcome != "non-host" or not sample.refusal or sample.refusal[4] != 6:
            continue
        mirror_rows.update(measured)
        if word.status:
            probe_rows.update(measured)
        if word.interval:
            identified_rows.update(measured)
        state = word.disposition()
        disposition[state, STATUS[word.status], SOURCE[word.source], OUTCOME[word.outcome],
                    SOURCE[word.copy_source], OUTCOME[word.copy_outcome], STABILITY[word.stability]].update(measured)
        kind, set_, binding, slot, backing, gate, carrier = sample.refusal
        failures[sample.failure_stage, SOURCE_KINDS[kind], set_, binding, slot, BACKINGS[backing],
                 PRODUCER_GATES[gate], CARRIERS[carrier], state, SOURCE[word.copy_source],
                 OUTCOME[word.copy_outcome]].update(measured)
        if state in {"later-import-copy", "later-cpu-snapshot-copy"}:
            block[0] += sample.plan_ns
        if word.interval:
            by_word[word.interval].update(measured)
            if sample.scene and sample.ordinal:
                word_scenes[word.interval].add(sample.scene)
                word_draws[word.interval].add((sample.scene, sample.ordinal))
                generation = word.copy_generation or word.generation
                if generation:
                    word_generations[word.interval][generation].add(sample.scene)
    need(all_rows["samples"] == movement["samples"]["samples"] and all_rows["plan_ns"] == movement["samples"]["plan_ns"],
         "mirror and baseline movement denominators disagree")
    repeated_draw = [word_id for word_id in by_word if len(word_draws[word_id]) >= 2]
    repeated_submit = [word_id for word_id in repeated_draw if len(word_scenes[word_id]) >= 2]
    stable_submit = [word_id for word_id in repeated_submit
                     if any(len(scenes) >= 2 for scenes in word_generations[word_id].values())]
    disposition_keys = ("classification", "at_draw", "draw_copy_source", "draw_copy_outcome",
                        "joined_copy_source", "joined_copy_outcome", "observed_producer_stability")
    failure_keys = ("stage", "kind", "set", "binding", "guest_slot", "selected_backing", "producer_gate",
                    "carrier", "copy_disposition", "joined_copy_source", "joined_copy_outcome")
    top_repeats = sorted(repeated_submit, key=lambda word_id: -by_word[word_id]["plan_ns"])
    return {
        "all_movement": dict(all_rows),
        "refused_selected_mirror": dict(mirror_rows),
        "mirror_origin_inspected": dict(probe_rows),
        "mirror_exact_word_identity": dict(identified_rows),
        "resolved_source_policy_unchanged": dict(resolved),
        "later_host_sourced_copy_plan_time_share": fraction(sum(x[0] for x in later_import.values()), all_rows["plan_ns"]),
        "later_host_sourced_copy_block_interval_95_descriptive": time_interval(later_import),
        "copy_disposition": rank(disposition, disposition_keys, n=len(disposition)),
        "highest_refusal_costs_by_named_plan": rank(failures, failure_keys),
        "highest_refusal_costs_by_pending_resolution": rank(failures, failure_keys, "pending_resolve_ns"),
        "opaque_word_identity_repeats": {
            "distinct_word_ids": len(by_word), "distinct_words_seen_at_multiple_draws": len(repeated_draw),
            "distinct_words_seen_in_multiple_submits": len(repeated_submit),
            "distinct_words_with_same_tracked_producer_in_multiple_submits": len(stable_submit),
            "observations_on_words_in_multiple_submits": sum(by_word[word_id]["samples"] for word_id in repeated_submit),
            "top_repeated_words": [
                {"word_id": word_id, "draw_positions": len(word_draws[word_id]), "submits": len(word_scenes[word_id]),
                 "tracked_producers": len(word_generations[word_id]), **by_word[word_id]}
                for word_id in top_repeats[:12]
            ],
        },
        "admission": "producer metadata only. Device contents, host bytes, and a safe skip are unproved.",
    }


def mirror_receipt(log, packets):
    matches = re.findall(r"finite handle shadow: mirror_probes=(\d+) exact_joins=(\d+)", log)
    need(len(matches) == 1, "missing or repeated mirror observer receipt")
    probes, joins = map(int, matches[0])
    need(probes == sum(bool(word.status) for _, word in packets) and
         joins == sum(word.joined for _, word in packets), "mirror observer receipt mismatches stored rows")
    return {"origin_probes": probes, "exact_copy_joins": joins}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("--census", type=Path, default=BASE / "field-census.json")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    packets = read_packets(archive(args.run, "finite-handles.csv"))
    report = read_report(args.run, args.census, [sample for sample, _ in packets])
    with text_open(archive(args.run, "game.log")) as stream:
        report["mirror_exit_receipt"] = mirror_receipt(stream.read(), packets)
    report["mirror_word_provenance"] = summarize(packets, report)
    result = json.dumps(report, indent=2) + "\n"
    if args.output:
        args.output.write_text(result, encoding="utf-8")
    else:
        print(result, end="")


if __name__ == "__main__":
    main()
