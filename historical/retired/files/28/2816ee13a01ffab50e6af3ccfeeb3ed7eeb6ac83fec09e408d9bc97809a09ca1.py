"""Prepare the ordinary protected pair parser for the retained depth-copy packet."""
from pathlib import Path
import shutil

HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / "resource-core-hybrid-budget-on-device"
PARENT_ID = "60e58dbbf16e7ca52022b628bfac5e01dc862aca375b563f18399ffc38b3ddb1"


def replace(text, old, new):
    assert text.count(old) == 1, old
    return text.replace(old, new, 1)


def main():
    dst = HERE / "gameplay"
    dst.mkdir(exist_ok=True)
    for name in ("launch_pair.py", "run_native_game_aa.py", "preflight.py", "route_review.py", "terminal_report_native_aa.py",
                 "fg_companion.py", "compact_wsi.py", "resource-path-game-stage.json"):
        shutil.copyfile(PARENT / "gameplay" / name, dst / name)
    file = dst / "launch_pair.py"
    text = file.read_text(encoding="utf-8")
    text = replace(text, 'working_parent = "08ae78f2eaed0fbc7ee72a61b5b99e7663696ca2eca3e0f3e443a804d09e2fa3"',
                   f'working_parent = "{PARENT_ID}"')
    text = replace(text, 'with_name("resource-core-hybrid-device-buffer-on-11d")', 'with_name("resource-core-hybrid-budget-on-device")')
    file.write_text(replace(text, "Concrete budget must descend from verified 08ae78f2",
                            "Direct transfer must descend from verified 60e58dbb"), encoding="utf-8")
    file = dst / "run_native_game_aa.py"
    source = file.read_text(encoding="utf-8")
    file.write_text(replace(source, '    settings["CONCRETE_BUDGET_TRACE"] = "1"\n',
                                '    settings["CONCRETE_BUDGET_TRACE"] = "1"\n    settings["NATIVE_TRANSFER_TRACE"] = "1"\n'), encoding="utf-8")
    file = dst / "route_review.py"
    text = file.read_text(encoding="utf-8")
    text = replace(text, 'SETTING_DIAGNOSTICS = {"CONCRETE_BUDGET_TRACE",',
                   'SETTING_DIAGNOSTICS = {"NATIVE_TRANSFER_TRACE", "CONCRETE_BUDGET_TRACE",')
    text = replace(text, "    device_rows, transfer_rows = [], []", "    device_rows, transfer_rows, transferred, operands, depth_writers = [], [], [], [], []")
    hook = '        if world_line and (match := re.search(r"resource-core native-attachment load-issued (.*)", line)):'
    text = replace(text, hook, r'''        if match := re.search(r"resource-core transfer-plane (issued|qualification|operand|depth-write) (.*)", line):
            fields = dict(re.findall(r"(\w+)=([^\s]+)", match[2]))
            row = {"phase": match[1], "log_line": num, **fields}
            if match[1] == "operand":
                operands.append(row)
            elif match[1] == "depth-write":
                depth_writers.append(row)
            elif fields.get("world") == "1" or match[1] == "qualification":
                transferred.append(row)
''' + hook)
    hook = "def load_run(root):"
    text = replace(text, hook, '''def transfer_projection(rows, physical, projected, operands, depth_writers):
    domain_count = Counter()
    declined = Counter()
    joined = []
    valid = []
    for row in rows:
        if row["phase"] == "qualification":
            declined[row["result"]] += 1
            continue
        if row.get("copy") != "t2t" or row.get("format") != "126" or row.get("aspect") != "2" or row.get("world") != "1":
            continue
        if row.get("domain") not in ("mapped", "native-only"):
            continue
        keys = ("scene", "ordinal", "part", "source_scene", "source_ordinal", "source_owner",
                "destination_owner", "source_birth", "destination_birth", "source_mapping", "destination_mapping",
                "w", "h", "full", "source_version")
        try:
            n = {k: int(row[k], 0) for k in keys}
            si, di = [int(row[k], 16) for k in ("source_image", "destination_image")]
        except (KeyError, ValueError):
            continue
        required = ("scene", "ordinal", "part", "source_owner", "destination_owner", "source_birth",
                    "destination_birth", "source_mapping", "destination_mapping", "w", "h")
        if (any(n[k] <= 0 for k in required) or si <= 0 or di <= 0 or si == di or
                n["source_owner"] == n["destination_owner"] or n["full"] not in (0, 1) or n["ordinal"] % 2 != 1 or
                (n["source_scene"], n["source_ordinal"]) >= (n["scene"], n["ordinal"]) or
                (row["domain"] == "native-only" and not n["source_version"])):
            continue
        domain_count[row["domain"]] += 1
        valid.append(row)
    consumers = []
    for row in physical:
        consumers.append(("native-depth-load", row["prior_scene"], row["prior_ordinal"], row["owner"], row["birth"], row))
    for entry in projected:
        row = entry["fields"]
        if entry["phase"] in ("load-issued", "sample-issued") and entry["in_world"]:
            keys = ("producer_scene", "producer_ordinal", "owner", "birth")
            if all(key in row for key in keys):
                consumers.append((entry["phase"], *(row[key] for key in keys), row))
    for copy in valid:
        identity = tuple(copy[key] for key in ("scene", "ordinal", "destination_owner", "destination_birth"))
        for role, producer_scene, producer_ordinal, owner, birth, consumer in consumers:
            if identity == (producer_scene, producer_ordinal, owner, birth):
                joined.append({"destination": copy, "consumer_role": role, "consumer": consumer})
    predecessor = {}
    for operand in operands:
        if operand.get("side") != "source" or operand.get("birth") in ("", "0"):
            continue
        for row in depth_writers:
            if (row.get("image") == operand.get("image") and row.get("birth") == operand.get("birth") and
                    (int(row["scene"]), int(row["ordinal"])) < (int(operand["scene"]), int(operand["ordinal"]))):
                predecessor.setdefault(f'{operand["scene"]}/{operand["ordinal"]}', row)
    return {"actual_native_depth_outputs": len(valid), "by_domain": dict(domain_count),
                        "declines": dict(declined), "earliest_outputs": valid[:6], "later_consumers": joined[:6],
            "exact_declined_operands": operands[:16], "first_native_depth_writers": depth_writers[:12],
            "earliest_observed_declined_source_writers": predecessor}


''' + hook)
    hook = '                 "recorded_transfer_census": transfer_rows,'
    text = replace(text, hook, '                 "retained_transfer_projection": transfer_projection(transferred, physical_attachment, image_planes, operands, depth_writers),\n' + hook)
    hook = '            record.update(concrete_budget_checks='
    text = replace(text, hook, '''            transfer = observed["retained_transfer_projection"]
            record.update(retained_transfer_migration_checks={
                              "actual_world_same_format_depth_copy": transfer["actual_native_depth_outputs"] > 0,
                          }, concrete_budget_checks=''')
    file.write_text(text, encoding="utf-8")
    for file in dst.glob("*.py"):
        compile(file.read_bytes(), str(file), "exec")


if __name__ == "__main__":
    main()
