"""Score original issued image edges and named-consumer unknowns from a bounded capture."""

import argparse
from collections import Counter, defaultdict
import gzip
import json
from pathlib import Path
import re
import runpy


HERE = Path(__file__).resolve().parent
INPUT = runpy.run_path(str(HERE.parent / "submission-fixture" / "score_inputs.py"))
RECORD = re.compile(r"submission output: (edge|total|missing) (.*)$")
COUNTS = (
    "draws", "owner_draws", "workers", "unsupported", "inspected", "linked", "first", "lost",
    "owner_bind_ns", "linked_bind_ns", "named_unknown", "indirect_unknown", "owner_named", "owner_indirect",
    "named_bind_ns", "indirect_bind_ns", "owner_inspect_ns",
)
PROOF = {1: "registry-native-version", 2: "native-plane-observation", 3: "last-emitted-effect"}


def need(ok, text):
    if not ok:
        raise ValueError(text)


def read(path):
    original = INPUT["observe"](path)
    opener = gzip.open if path.suffix == ".gz" else open
    with opener(path, "rt", encoding="utf-8", errors="replace") as source:
        return score(original, source)


def score(original, lines):
    inputs = {row["guest"]: row for row in original}
    need(len(inputs) == len(original) and original, "Missing or ambiguous input submit")
    totals, missing, edges = {}, set(), defaultdict(list)
    for line in lines:
        match = RECORD.search(line)
        if not match:
            continue
        kind, fields = match.groups()
        row = {}
        for word in fields.split():
            key, value = word.split("=", 1)
            need(key not in row, "Duplicate output receipt field")
            row[key] = value if key == "values" else int(value)
        guest = row["guest"]
        need(guest in inputs and inputs[guest]["window"] == row["window"], "Output submit has no original token")
        if kind == "edge":
            edges[guest].append(row)
        else:
            need(guest not in totals and guest not in missing, "Repeated output endpoint")
            if kind == "missing":
                missing.add(guest)
            else:
                totals[guest] = row
    need(set(inputs) == set(totals) | missing, "Missing output submit totals")
    need(set(edges) <= set(totals), "Edge belongs to an incomplete submit")
    scenes = {row["scene"]: guest for guest, row in totals.items()}
    need(len(scenes) == len(totals) and all(scene > 0 for scene in scenes), "Bad renderer scene identities")
    by_window = defaultdict(Counter)
    edge_keys = set()
    cohorts = defaultdict(dict)
    for guest, source in inputs.items():
        w = by_window[source["window"]]
        w.update(submissions=1, submission_wall_ns=source["total_ns"], input_observer_ns=source["probe_ns"])
        if not INPUT["output_eligible"](source):
            need(guest in missing, "Invalid submit emitted output instead of a missing marker")
            w["invalid_input_submissions"] += 1
            w["invalid_input_submission_wall_ns"] += source["total_ns"]
            reasons = INPUT["issue_reasons"](source) if "issue_limits" in source else INPUT["command_reasons"](source)
            for reason in reasons:
                w["missing_" + reason] += 1
        if guest in missing:
            w["unmatched_submissions"] += 1
            w["unmatched_submission_wall_ns"] += source["total_ns"]
            continue
        w["output_submissions"] += 1
        w["output_submission_wall_ns"] += source["total_ns"]
        if "issue_limits" in source:
            if INPUT["command_reasons"](source):
                w["output_with_incomplete_command_input"] += 1
            if INPUT["snapshot_reasons"](source):
                w["output_with_partial_cpu_input"] += 1
        summary = totals[guest]
        need(all(summary[k] >= 0 for k in COUNTS) and summary["capped"] in (0, 1) and summary["gap"] >= 0,
             "Invalid observed totals")
        need(summary["owner_draws"] + summary["workers"] == summary["draws"] and
             summary["indirect_unknown"] <= summary["named_unknown"] <= summary["draws"] and
             summary["owner_indirect"] <= summary["owner_named"] <= summary["owner_draws"] and
             summary["linked"] <= summary["draws"], "Inconsistent draw accounting")
        need(summary["indirect_bind_ns"] <= summary["named_bind_ns"] <= summary["owner_bind_ns"] and
             summary["linked_bind_ns"] <= summary["owner_bind_ns"], "Overlapping or invalid bind clocks")
        need(summary["first"] == len(edges[guest]), "Truncated edge rows")
        w.update({k: summary[k] for k in COUNTS})
        w["capped_submissions"] += summary["capped"]
        w["noncontiguous_fences"] = max(w["noncontiguous_fences"], summary["gap"])
        timed = {}
        for edge in edges[guest]:
            writer = scenes.get(edge["writer"])
            need(writer is not None and inputs[writer]["window"] == source["window"] and
                 edge["reader"] == summary["scene"], "Edge crosses unobserved submit or window")
            for prefix, sub in (("reader", source), ("writer", inputs[writer])):
                need((edge[prefix + "_app"], edge[prefix + "_index"]) == (sub["relative"], sub["index"]),
                     "Edge original operation scope disagrees with submit")
            resolved = (edge["writer"], edge["writer_op"])
            consumer = (edge["reader"], edge["reader_op"])
            need(resolved < consumer and edge["writer_op"] & 1 and edge["reader_op"] % 2 == 0,
                 "Edge producer does not precede original consumer")
            need(edge["proof"] in PROOF and edge["values"] == "unknown" and
                 edge["first_tracked"] == 1 and edge["first_closed"] == 0,
                 "Unexpected output observation or unsupported proof")
            need(edge["birth"] and edge["bytes"] and edge["mapping"] and edge["backing"] and
                 edge["levels"] and edge["layers"], "Unqualified range/view observation")
            key = (*resolved, edge["birth"])
            need(key not in edge_keys, "Repeated first tracked edge")
            edge_keys.add(key)
            ns = edge["owner_bind_ns"]
            need(0 <= ns <= summary["linked_bind_ns"], "Invalid edge binder duration")
            need(timed.setdefault(consumer, ns) == ns, "Different binder times for one original operation")
            shape = tuple(edge[k] for k in ("window", "proof", "opcode", "kind", "path", "stage", "set",
                                           "binding", "format", "view_type", "aspect", "feedback"))
            cohorts[shape][consumer] = ns
            w[PROOF[edge["proof"]]] += 1
        w["first_tracked_draw_bind_ns"] += sum(timed.values())
        need(sum(timed.values()) <= summary["linked_bind_ns"], "More first-use work than all linked draw work")
    return {"scope": "issued-direct-image-observation",
            "named_sample_indices": "unknown", "actual_first_shader_consumer": "unknown",
            "output_bytes_and_query_values": "unknown",
            "windows": dict(sorted(by_window.items())),
            "direct_shapes": [
                {"shape": list(shape), "draws": len(rows), "owner_bind_ns": sum(rows.values())}
                for shape, rows in sorted(cohorts.items(), key=lambda row: -sum(row[1].values()))
            ]}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    print(json.dumps(read(parser.parse_args().log), indent=2))
