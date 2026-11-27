"""Read bounded original NVN selector receipts. Report partial input agreement explicitly."""
import argparse
from collections import Counter
import gzip
import json
from pathlib import Path
import re


ROW = re.compile(r"submission fixture: row (.*)$")
END = re.compile(r"submission fixture: end window=(\d+) count=(\d+) cutoff=(\d+) last_app=(\d+) next=(\d+) configured=(\d+)$")
HEX = {"shape", "commands", "source_digest"}
NVN = ("queue", "queue_flags", "ops", "shape", "commands", "draws", "producers", "reports", "conditions", "events")
CPU = ("snapshot", "captures", "captured", "unobserved", "source_bytes", "source_digest")
WORK = ("ops", "draws", "producers", "reports", "conditions", "events")
ROW_FIELDS = {"app", "guest", "window", "relative", "index", "world_us", "invalid", "unavailable",
              "source_overflow", "issued", "total_ns", "probe_ns", *NVN, *CPU}
ROW_BOUNDS = {"issue_limits", "command_limits", "handles", "command_bytes", "command_scanned_bytes", "source_eligible_bytes"}
COMMAND_OP_CAP = 32768
COMMAND_LIMITS = ("handle_count_cap", "command_byte_cap", "prepared_handle_missing", "malformed_recording")
ISSUE_LIMITS = ("submit_or_present_overlap", "queue_role_changed_or_unknown", "app_epoch_changed", "no_issued_fence")


def observe(path):
    """Read and verify the submit sequence independently of individual input coverage."""
    opener = gzip.open if path.suffix == ".gz" else open
    rows, ends = [], {}
    with opener(path, "rt", encoding="utf-8", errors="replace") as source:
        for line in source:
            if marker := ROW.search(line):
                pairs = [word.split("=", 1) for word in marker[1].split()]
                row = {key: value if key in HEX else int(value) for key, value in pairs}
                if set(row) not in (ROW_FIELDS, ROW_FIELDS | ROW_BOUNDS) or len(pairs) != len(row) or any(
                    (not re.fullmatch(r"[0-9a-f]{32}" if key == "source_digest" else r"[0-9a-f]{16}", value))
                    if key in HEX else value < 0 for key, value in row.items()
                ):
                    raise ValueError("Malformed submission row")
                if not row["app"] or not row["guest"] or not row["total_ns"] or row["probe_ns"] > row["total_ns"] or any(
                    row[key] not in (0, 1) for key in ("invalid", "source_overflow", "issued")
                ):
                    raise ValueError("Invalid submission clocks or disposition")
                if "issue_limits" in row and (
                    row["issue_limits"] >> len(ISSUE_LIMITS) or row["command_limits"] >> len(COMMAND_LIMITS) or
                    row["invalid"] != bool(row["issue_limits"] | row["command_limits"]) or
                    row["issued"] == bool(row["issue_limits"] & 8) or
                    row["command_scanned_bytes"] > row["command_bytes"] or
                    (not row["command_limits"] and row["command_scanned_bytes"] != row["command_bytes"]) or
                    row["source_bytes"] > row["source_eligible_bytes"] or
                    (not row["source_overflow"] and row["source_bytes"] != row["source_eligible_bytes"])
                ):
                    raise ValueError("Inconsistent issue gates or byte coverage")
                rows.append(row)
            elif marker := END.search(line):
                window, count, cutoff, last_app, next_window, configured = map(int, marker.groups())
                if window in ends or next_window != window + 1 or cutoff:
                    raise ValueError("Repeated, malformed, or truncated selector endpoint")
                ends[window] = count, last_app, configured
    if sorted(ends) != list(range(len(ends))) or not 1 <= len(ends) <= 2 or not 1 <= len(rows) <= 48:
        raise ValueError("Missing, truncated, or over-capacity selector window")
    rows.sort(key=lambda row: row["guest"])
    if len({row["guest"] for row in rows}) != len(rows):
        raise ValueError("Duplicate original guest submit")
    if set(ends) != {row["window"] for row in rows}:
        raise ValueError("Missing selector window")
    for window, (count, last_app, configured) in ends.items():
        group = [row for row in rows if row["window"] == window]
        if configured != len(ends) or len(group) != count or group[0]["relative"] != 0:
            raise ValueError("Missing or truncated selector window")
        if any(b["guest"] != a["guest"] + 1 for a, b in zip(group, group[1:])):
            raise ValueError("Guest submit sequence has a gap")
        for n, row in enumerate(group):
            first = n == 0 or row["app"] != group[n - 1]["app"]
            wanted = 0 if first else group[n - 1]["index"] + 1
            if row["index"] != wanted or row["app"] != group[0]["app"] + row["relative"]:
                raise ValueError("App-relative submission order is incomplete")
            if first and n and row["app"] != group[n - 1]["app"] + 1:
                raise ValueError("App epoch jumped inside selector window")
        if last_app != group[-1]["app"] + 1:
            raise ValueError("Selector endpoint is not the next app epoch")
    return rows


def command_reasons(row):
    if "command_limits" in row:
        return [reason for index, reason in enumerate(COMMAND_LIMITS) if row["command_limits"] & (1 << index)] + (
            ["undecoded_command_operands"] if row["unavailable"] else [])
    return (["unissued_submission"] if not row["issued"] else []) + (
        ["command_operation_cap" if row["ops"] == COMMAND_OP_CAP else "invalid_cause_not_recorded"]
        if row["invalid"] else []) + (["undecoded_command_operands"] if row["unavailable"] else [])


def snapshot_reasons(row):
    reasons = []
    if row["snapshot"] != 1:
        reasons.append({0: "snapshot_observation_missing", 2: "no_cpu_copy", 3: "no_regions",
                        4: "snapshot_unavailable"}.get(row["snapshot"], "unknown_snapshot_status"))
    if row["captures"] != 1:
        reasons.append("capture_count_not_one")
    if row["unobserved"]:
        reasons.append("ranges_not_observed")
    if row["source_overflow"]:
        reasons.append("source_byte_cap")
    if row["snapshot"] == 1 and not row["source_bytes"]:
        reasons.append("no_snapshot_bytes_hashed")
    return reasons


def issue_reasons(row):
    if "issue_limits" not in row:
        return ["invalid_legacy_submit"] if row["invalid"] or not row["issued"] else []
    return [reason for index, reason in enumerate(ISSUE_LIMITS) if row["issue_limits"] & (1 << index)]


def output_eligible(row):
    return row["issued"] and not issue_reasons(row)


def read(path):
    rows = observe(path)
    invalid = [row for row in rows if row["invalid"] or not row["issued"]]
    if invalid:
        reason = Counter(r for row in invalid for r in command_reasons(row) + (
            issue_reasons(row) if "issue_limits" in row else []))
        raise ValueError(f"Input equality refused for {len(invalid)}/{len(rows)} submissions: {dict(reason)}")
    return rows


def windows(rows):
    result = {}
    for window in sorted({row["window"] for row in rows}):
        group = [row for row in rows if row["window"] == window]
        result[window] = dict(submissions=len(group), app_epochs=group[-1]["relative"] + 1,
            apps=[group[0]["app"], group[-1]["app"]], world_us=[group[0]["world_us"], group[-1]["world_us"]],
            totals={key: sum(row[key] for row in group) for key in (*WORK, "total_ns", "probe_ns")})
    return result


def partial(rows):
    result = windows(rows)
    for window, summary in result.items():
        group = [row for row in rows if row["window"] == window]
        valid = [row for row in group if not row["invalid"] and row["issued"]]
        incomplete = [row for row in group if command_reasons(row)]
        cpu_complete = [row for row in group if not snapshot_reasons(row)]
        summary.update(
            issued_submissions=sum(row["issued"] for row in group), valid_submissions=len(valid),
            complete_command_submissions=len(group) - len(incomplete), cpu_snapshot_complete_submissions=len(cpu_complete),
            incomplete_command_time_ns=sum(row["total_ns"] for row in incomplete),
            complete_command_time_ns=sum(row["total_ns"] for row in group if not command_reasons(row)),
            counts_include_command_prefixes=bool(incomplete),
            bytes_hashed=sum(row["source_bytes"] for row in group),
            complete_snapshot_bytes_hashed=sum(row["source_bytes"] for row in cpu_complete),
            declared_cpu_regions=sum(row["captured"] for row in group),
            unobserved_cpu_regions=sum(row["unobserved"] for row in group),
            reasons=dict(Counter(reason for row in group for reason in command_reasons(row) + snapshot_reasons(row))),
            rows=[dict(row, command_limits=command_reasons(row), snapshot_limits=snapshot_reasons(row)) for row in group],
        )
        if all("issue_limits" in row for row in group):
            summary.update(
                output_eligible_submissions=sum(bool(output_eligible(row)) for row in group),
                command_bytes_known=sum(row["command_bytes"] for row in group),
                command_bytes_scanned=sum(row["command_scanned_bytes"] for row in group),
                cpu_eligible_bytes=sum(row["source_eligible_bytes"] for row in group),
                issue_reasons=dict(Counter(reason for row in group for reason in issue_reasons(row))),
                rows=[dict(row, command_reasons=command_reasons(row), snapshot_limits=snapshot_reasons(row),
                           issue_reasons=issue_reasons(row)) for row in group],
            )
    return result


def common(a, b):
    if any(row["invalid"] or not row["issued"] for rows in (a, b) for row in rows):
        raise ValueError("Input equality requires all original submissions to be valid and issued")
    before = {(row["window"], row["relative"], row["index"]): row for row in a}
    after = {(row["window"], row["relative"], row["index"]): row for row in b}
    matched = []
    for key in sorted(before.keys() & after.keys()):
        old, new = before[key], after[key]
        shape = old["shape"] == new["shape"] and old["ops"] == new["ops"]
        operands = shape and not (old["unavailable"] or new["unavailable"]) and all(old[k] == new[k] for k in NVN)
        cpu = all(r["snapshot"] == 1 and r["captures"] == 1 and r["captured"] and not r["unobserved"] and
                  not r["source_overflow"] for r in (old, new)) and all(old[k] == new[k] for k in CPU)
        matched.append(dict(window_app_submit=list(key), shape_matches=shape, command_operands_match=operands,
                            event_gated_cpu_snapshot_matches=cpu))
    return dict(state="ordered_dynamic_sources_unverified", same_window_layout=before.keys() == after.keys(),
                coverage="selected_windows_only", baseline_windows=windows(a), candidate_windows=windows(b), matched=matched)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline_log", type=Path)
    parser.add_argument("candidate_log", type=Path, nargs="?")
    args = parser.parse_args()
    result = (common(read(args.baseline_log), read(args.candidate_log)) if args.candidate_log else
              {"coverage": "selected_windows_only", "windows": partial(observe(args.baseline_log))})
    print(json.dumps(result, indent=2))
