"""Read original submission costs and naturally retired GPU descriptor-access marks."""

import argparse
from collections import Counter, defaultdict
import gzip
import json
from pathlib import Path
import re
import runpy


HERE = Path(__file__).resolve().parent
OLD = runpy.run_path(str(HERE.parent / "submission-output/score_output.py"))
INPUT = runpy.run_path(str(HERE.parent / "submission-fixture/score_inputs.py"))
COUNTS = OLD["COUNTS"]
ROW = re.compile(r"submission output: (total|coverage|gap|mark_member|mark|refusal) (.*)$")
REASONS = (
    "", "unresolved_guest_range", "no_eligible_prior_fact", "writer_outside_window",
    "unobserved_intervening_scene", "canonical_projection", "view_or_slot", "writer_corroboration",
    "cpu_visible_guest_range", "no_sampled_descriptor",
)
SOURCE_CLOCKS = ("cpu_neither_ns", "cpu_sample_ns", "cpu_uniform_ns", "cpu_both_ns")


def need(ok, message):
    if not ok:
        raise ValueError(message)


def read(path):
    source = INPUT["observe"](path)
    opener = gzip.open if path.suffix == ".gz" else open
    with opener(path, "rt", encoding="utf-8", errors="replace") as log:
        original_rows = [line for line in log if "submission output:" in line]
    return score(source, original_rows)


def score(source, lines):
    results = OLD["score"](source, lines)
    totals, cover, marks = {}, {}, {}
    details, refusals = defaultdict(list), defaultdict(list)
    gaps = []
    for line in lines:
        match = ROW.search(line)
        if not match:
            continue
        kind, payload = match.groups()
        row = {}
        for item in payload.split():
            key, value = item.split("=", 1)
            need(key not in row, "Duplicate observation field")
            row[key] = value if key == "producer" else int(value)
        if kind in ("total", "coverage", "mark"):
            group = {"total": totals, "coverage": cover, "mark": marks}[kind]
            key = row["id"] if kind == "mark" else row["guest"]
            need(key not in group, "Duplicate observation identity")
            group[key] = row
        elif kind == "mark_member":
            details[row["id"]].append(row)
        elif kind == "refusal":
            refusals[row["guest"]].append(row)
        else:
            gaps.append(row)
    need(totals.keys() == cover.keys() and refusals.keys() <= totals.keys(), "Missing coverage endpoint")
    need(details.keys() <= marks.keys(), "Marked member without completed harvest")
    by_window = defaultdict(Counter)
    rejected = defaultdict(lambda: defaultdict(Counter))
    valid_scenes = {row["scene"]: row for row in totals.values()}
    for guest, total in totals.items():
        c = cover[guest]
        need(c["window"] == total["window"], "Coverage from another window")
        need(c["direct_other_bind_ns"] == total["owner_bind_ns"] - total["named_bind_ns"],
             "Overlapping owner bind clocks")
        need(all(c[k] >= 0 for k in SOURCE_CLOCKS) and
             sum(c[k] for k in SOURCE_CLOCKS) == c["direct_other_bind_ns"], "Invalid CPU receipt draw-scope partition")
        need(all(0 <= c[k] <= total["owner_draws"] for k in ("cpu_draws", "snapshot_ubo_draws")),
             "Source receipt outside issued owner scope")
        w = by_window[total["window"]]
        w.update({k: c[k] for k in ("direct_other_bind_ns", "cpu_draws", "snapshot_ubo_draws",
                                  "set_issues", "root_issues", *SOURCE_CLOCKS)})
        seen = set()
        for r in refusals[guest]:
            reason = r["reason"]
            need(r["window"] == total["window"] and 0 < reason < len(REASONS) and reason not in seen,
                 "Invalid direct observation disposition")
            need(0 < r["draws"] <= min(r["members"], total["draws"]) and
                 0 <= r["bind_ns"] <= total["owner_bind_ns"], "Invalid disposition cost")
            seen.add(reason)
            rejected[r["window"]][REASONS[reason]].update(
                members=r["members"], represented_draws=r["draws"], overlapping_whole_draw_bind_ns=r["bind_ns"])
    for gap in gaps:
        prev, next_ = (valid_scenes.get(gap[k]) for k in ("previous", "next"))
        need(gap["previous"] < gap["next"] and
             sum(gap[k] for k in ("empty", "held", "replay", "other")) == gap["next"] - gap["previous"] - 1 and
             all(r is None or r["window"] == gap["window"] for r in (prev, next_)), "Malformed fence gap")
        gap["resource_effects"] = "unknown"
    mark_values = []
    mark_summary = defaultdict(Counter)
    for ident, m in sorted(marks.items()):
        members = details[ident]
        need(m["kind"] in (1, 2) and m["windows"] in (1, 2, 3) and
             0 < m["selected"] <= m["issued"] and m["valid"] in (0, 1), "Invalid mark generation")
        need(m["selected0"] + m["selected1"] == m["selected"] and
             m["windows"] == bool(m["selected0"]) + 2 * bool(m["selected1"]), "Invalid mark window ownership")
        need(len(members) <= min(4, m["identities"]) <= m["hits"] and
             (m["valid"] or m["hits"] == 0), "Invalid marked member accounting")
        need(m["sole"] in (0, 1) and (not m["sole"] or (m["valid"] and m["issued"] == 1)),
             "A shared mark cannot identify one draw")
        need(len({(member["cell"], member["family"]) for member in members}) == len(members) and
             all(member["producer"] in ("unknown", "completed_registry") and member["native"] > 0 and member["bytes"] > 0
                 for member in members), "Invalid marked image identity")
        current = valid_scenes.get(m["first_scene"])
        exact_draw = bool(m["sole"] and m["hits"] and current and current["guest"] == m["first_guest"] and
                          m["windows"] == 1 << current["window"])
        for member in members:
            writer = member["writer_scene"]
            if member["producer"] == "unknown":
                need(writer == member["writer_op"] == 0, "Unqualified writer position")
                continue
            need(exact_draw and member["gpu_only"] and member["writer_op"] % 2 == 1 and
                 (writer, member["writer_op"]) < (m["first_scene"], m["first_op"]) and
                 m["first_scene"] - writer < len(valid_scenes) and
                 all(at in valid_scenes and valid_scenes[at]["window"] == current["window"]
                     for at in range(writer, m["first_scene"] + 1)), "Writer crosses an unobserved scene")
        mark_values.append({**m, "scope": "one_issued_draw" if exact_draw else "mark_generation",
                            "first_consumer": "unknown", "members": members})
        for window, key in ((0, "selected0"), (1, "selected1")):
            if m[key]:
                mark_summary[window].update(
                    logged_generations=1, selected_issues_in_logged_generations=m[key],
                    positive_generations=bool(m["hits"]), one_draw_positive=exact_draw,
                    completed_writer_members=sum(v["producer"] == "completed_registry" for v in members))
    results.update(source_coverage=dict(by_window), direct_dispositions=dict(rejected),
                   gap_observations=gaps, gpu_mark_generations=mark_values,
                   gpu_mark_coverage=dict(mark_summary),
                   observed_mark_harvest_ns=sum(mark["harvest_ns"] for mark in mark_values),
                   direct_disposition_costs="whole draw binder clock, overlapping across reasons",
                   source_clocks="exclusive non-named binder scope classified by issued CPU or uniform receipts; no member timing",
                   mark_observation="positive executed descriptor-index access only, instrumented stages",
                   marks_capped=len(marks) < max((c["harvested"] for c in cover.values()), default=0))
    return results


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    print(json.dumps(read(parser.parse_args().log), indent=2))
