from pathlib import Path
import shutil

LEAF = Path(__file__).resolve().parent
PARENT = LEAF.with_name("resource-core-hybrid-admission-residual-on-resident")
OLD = LEAF.with_name("resource-core-hybrid-native-physical-guards-on-segments-buffer-output") / "gameplay"
OUT = LEAF / "gameplay"
OUT.mkdir(exist_ok=True)
for name in ("preflight.py", "compact_wsi.py", "fg_companion.py", "terminal_report_native_aa.py",
             "resource-path-game-stage.json"):
    shutil.copyfile(PARENT / "gameplay" / name, OUT / name)


def edit(source, before, after):
    if source.count(before) != 1:
        raise ValueError(f"Ambiguous gameplay source anchor {before!r}")
    return source.replace(before, after)


def source(name):
    return (PARENT / "gameplay" / name).read_text(encoding="utf-8")


def write(name, value):
    (OUT / name).write_text(value, encoding="utf-8")
    compile(value, name, "exec")


launch = source("launch_pair.py")
launch = edit(launch, "0645592ed40deb7d856f5a67c3a0fb09829c6d7157fb625447c5d092d330ec69",
              "938557ff80bf042289ab96929b449a578169bb093d44b83be347e4771d208708")
launch = edit(launch, "resource-core-hybrid-converted-resident-on-segments", PARENT.name)
launch = edit(launch, "Driver-cache and helper admission must descend from verified 0645592e",
              "Combined physical writer sets must descend from verified 938557ff")
write("launch_pair.py", launch)

run = source("run_native_game_aa.py")
run = edit(run, '    settings["NATIVE_TRANSFER_TRACE"] = "1"',
           '    settings["NATIVE_TRANSFER_TRACE"] = "1"\n'
           '    settings["PLACED_PHYSICAL_TRACE"] = "1"\n'
           '    settings["PLACED_LIFECYCLE_TRACE"] = "1"\n'
           '    settings["EFFECT_ORIGIN_TRACE"] = "1"')
run = edit(run, "placed-image|transfer-plane|", "placed-image|transfer-plane|placed-lifecycle|placed-physical|opaque-origin|")
write("run_native_game_aa.py", run)

review = source("route_review.py")
review = edit(review, 'SETTING_DIAGNOSTICS = {', 'SETTING_DIAGNOSTICS = {"PLACED_PHYSICAL_TRACE", "PLACED_LIFECYCLE_TRACE", "EFFECT_ORIGIN_TRACE", ')
review = edit(review, "    buffer_image_emissions = []", "    buffer_image_emissions = []\n"
              "    physical_origins, placed_decisions, placed_lifecycle = [], [], []")
anchor = '        if "resource-core buffer-image emitted" in line:'
review = edit(review, anchor, r'''        if match := re.search(r"resource-core opaque-origin (unresolved|finite-gpa|explicit-buffer|writer-set) (.*)", line):
            fields = dict(re.findall(r"(\w+)=([^\s]+)", match[2]))
            physical_origins.append({"log_line": num, "phase": match[1], **fields})
        if world_line and (match := re.search(r"resource-core placed-physical decision (.*)", line)):
            fields = dict(re.findall(r"(\w+)=([^\s]+)", match[1]))
            placed_decisions.append({"log_line": num, **fields})
        if match := re.search(r"resource-core placed-lifecycle copy (.*)", line):
            fields = dict(re.findall(r"(\w+)=([^\s]+)", match[1]))
            placed_lifecycle.append({"log_line": num, **fields})
''' + anchor)

anchor = '                 "mesh_arguments": mesh_argument_observations(mesh_argument_rows),'
review = edit(review, anchor, '''                 "placed_physical_authority": physical_authority(physical_origins, placed_decisions, gpa_tables, settled),
                 "actual_composite_writers": composite_writer_evidence(physical_origins, placed_lifecycle, gpa_tables, settled),
''' + anchor)
old_text = (OLD / "route_review.py").read_text(encoding="utf-8")
old_func = old_text[old_text.index("def physical_authority("):old_text.index("def load_run(")]
anchor = "def load_run(root):"
review = edit(review, anchor, old_func + '''def composite_writer_evidence(origins, lifecycle, gpa_tables, settled):
    def at(row):
        return row.get("scene"), row.get("ordinal"), row.get("part")
    tables = {at(row): row for row in gpa_tables}
    fate = {at(row): row for row in settled if row.get("role") == "gpa"}
    by_shape = {}
    for row in lifecycle:
        if row.get("world") != "1":
            continue
        shape = f"{row.get('width')}x{row.get('height')}"
        by_shape.setdefault(shape, {}).setdefault((row.get("shape"), bool(int(row.get("version",0))), row.get("loss")), row)
    admissions = [row for row in origins if row["phase"] == "writer-set" and row["world"] == "1" and row["attached"] == "1"]
    refusals = [row for row in origins if row["phase"] == "writer-set" and row["world"] == "1" and row["attached"] != "1"]
    return {
        "actual_world_joint_writer_scopes": len(admissions),
        "companion_buffer_counts": dict(Counter(row["buffers"] for row in admissions)),
        "companion_image_counts": dict(Counter(row["images"] for row in admissions)),
        "issued_with_original_table_and_part_completed": [
           {"writer":row,"actual_table":tables[at(row)],"actual_fate":fate[at(row)]}
           for row in admissions if at(row) in tables and at(row) in fate and
                 fate[at(row)].get("disposition") == "completed" and tables[at(row)].get("physical_complete") == "1"
        ][:8],
        "first_actual_world_accept": admissions[0] if admissions else None,
        "first_refusal_per_reason": list({row["state"]:row for row in reversed(refusals)}.values())[:10],
        "first_copy_decisions_per_shape_and_cause": {shape:list(rows.values())[:8] for shape, rows in by_shape.items()},
    }


''' + anchor)
anchor = '                          residual_budget_checks={'
review = edit(review, anchor, '''                          joint_physical_writer_checks={
                              "mixed_actual_world_scope": observed["actual_composite_writers"]["actual_world_joint_writer_scopes"] > 0,
                              "mixed_actual_world_original_table_and_part": bool(observed["actual_composite_writers"]["issued_with_original_table_and_part_completed"]),
                              "actual_pool_native_copy_2580x1080": transfer["placed_shape_counts"].get("2580x1080", 0) > 0,
                              "actual_pool_native_copy_1290x540": transfer["placed_shape_counts"].get("1290x540", 0) > 0,
                          },
''' + anchor)
write("route_review.py", review)
