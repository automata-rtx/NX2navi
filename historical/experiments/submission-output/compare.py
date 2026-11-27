"""Compare completed, normalized producer-to-consumer receipts."""

import argparse
from collections import Counter
import json
from pathlib import Path
import re
from statistics import median


def require(test, reason):
    if not test:
        raise ValueError(reason)


def digest(value):
    return isinstance(value, str) and re.fullmatch(r"[0-9a-f]{64}", value)


def position(value):
    require(isinstance(value, list) and len(value) == 2 and
            all(type(v) is int and v >= 0 for v in value), "Invalid original submit/operation")
    return tuple(value)


def check_case(row, candidate):
    key = row["case"]
    require(isinstance(key, str) and key, "Missing case identity")
    require(digest(row["input_sha256"]), f"{key}: missing frozen input receipt")
    require(row["complete"] is True and row["overflow"] is False, f"{key}: incomplete observation")
    producer = position(row["producer"])
    first_sample = position(row["first_sample"])
    require(producer < first_sample, f"{key}: sample precedes production")
    require(row["edge"] == {"issued": True, "dependency": "ordered", "writer": row["producer"]},
            f"{key}: first sample lacks an exact issued producer edge")
    require(digest(row["ordered_operations_sha256"]), f"{key}: missing ordered operation receipt")
    require(row["warm_prefix"] == "verified-independent", f"{key}: warm prefix needs independent verification")
    require(row["outcome"] in ({"adopted", "fallback"} if candidate else {"baseline"}),
            f"{key}: invalid disposition")
    if row["outcome"] == "adopted":
        require(row["candidate_source"] == "producer-owned", f"{key}: adopted source is unproved")
    elif row["outcome"] == "fallback":
        require(isinstance(row["fallback"], str) and row["fallback"], f"{key}: missing fallback reason")
    require(row["end_observable"] in {"consumer-submit-return", "natural-fence", "natural-host-read"},
            f"{key}: invalid timing endpoint")
    t = row["timing"]
    stamps = [t[name] for name in ("producer_enter", "producer_handed", "consumer_handed", "end")]
    require(all(type(v) is int and v > 0 for v in stamps) and stamps == sorted(stamps) and
            stamps[-1] > stamps[0], f"{key}: broken timing chain")
    require(row["outputs"], f"{key}: no observable output")
    roles = set()
    for output in row["outputs"]:
        role = output["role"]
        require(isinstance(role, str) and role and role not in roles, f"{key}: ambiguous output role")
        roles.add(role)
        require(type(output["bytes"]) is int and output["bytes"] > 0 and digest(output["sha256"]),
                f"{key}: missing exact output for {role}")
    require("first-sample-readback" in roles, f"{key}: no first-sample output witness")
    return key, stamps[-1] - stamps[0]


def compare(baseline, candidate):
    require(baseline["schema"] == candidate["schema"] == 1, "Unsupported receipt")
    require(baseline["trial"] == candidate["trial"], "Receipts belong to different experiments")
    require(digest(baseline["executable"]) and digest(candidate["executable"]), "Missing executable identity")
    roles = ("input_sha256", "producer", "first_sample", "edge", "ordered_operations_sha256",
             "end_observable", "outputs")
    runs = []
    for data, is_candidate in ((baseline, False), (candidate, True)):
        rows = {}
        for row in data["rows"]:
            key, ns = check_case(row, is_candidate)
            require(key not in rows, f"{key}: repeated case")
            rows[key] = (row, ns)
        runs.append(rows)
    old, new = runs
    require(old and old.keys() == new.keys(), "The candidate must include every selected baseline case")
    dispositions = Counter()
    pairs = []
    for key, (before, old_ns) in old.items():
        after, new_ns = new[key]
        for role in roles:
            require(before[role] == after[role], f"{key}: differs in {role}")
        dispositions[after["outcome"]] += 1
        pairs.append({"case": key, "baseline_ns": old_ns, "candidate_ns": new_ns,
                      "delta_ns": new_ns - old_ns, "outcome": after["outcome"]})
    require(dispositions["adopted"] > 0, "No candidate path executed")
    return {"paired_cases": len(pairs), "disposition": dict(dispositions),
            "baseline_total_ns": sum(row["baseline_ns"] for row in pairs),
            "candidate_total_ns": sum(row["candidate_ns"] for row in pairs),
            "median_paired_delta_ns": median(row["delta_ns"] for row in pairs), "pairs": pairs}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    args = parser.parse_args()
    print(json.dumps(compare(json.loads(args.baseline.read_bytes()),
                             json.loads(args.candidate.read_bytes())), indent=2))
