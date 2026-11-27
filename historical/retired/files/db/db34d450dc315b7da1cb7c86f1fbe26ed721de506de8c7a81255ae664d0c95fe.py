from pathlib import Path
import shutil

LEAF = Path(__file__).resolve().parent
PARENT = LEAF.with_name("resource-core-hybrid-converted-segments-on-mesh")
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
launch = edit(launch, "24713ae8a49042396cf4741ad8707a72a399240eb3867c05c528c7d0ffb474b1",
              "fdd563ad3a40a3a9882e25296dc8017901889d59ac4f3cbfc764a73fedd2f955")
launch = edit(launch, "resource-core-hybrid-mesh-indirect-on-readback", PARENT.name)
launch = edit(launch, "Converted 90-layer arrays must descend from verified 24713ae8",
              "Placed physical effects must descend from verified fdd563ad")
write("launch_pair.py", launch)

run = source("run_native_game_aa.py")
run = edit(run, '    settings["NATIVE_TRANSFER_TRACE"] = "1"',
           '    settings["NATIVE_TRANSFER_TRACE"] = "1"\n'
           '    settings["PLACED_PHYSICAL_TRACE"] = "1"\n'
           '    settings["EFFECT_ORIGIN_TRACE"] = "1"')
run = edit(run, "placed-image|transfer-plane) ", "placed-image|transfer-plane|placed-physical|opaque-origin) ")
write("run_native_game_aa.py", run)

review = source("route_review.py")
review = edit(review, 'SETTING_DIAGNOSTICS = {', 'SETTING_DIAGNOSTICS = {"PLACED_PHYSICAL_TRACE", "EFFECT_ORIGIN_TRACE", ')
review = edit(review, "    buffer_image_emissions = []", "    buffer_image_emissions = []\n"
              "    physical_origins, placed_decisions = [], []")
anchor = '        if "resource-core buffer-image emitted" in line:'
review = edit(review, anchor, r'''        if match := re.search(r"resource-core opaque-origin (unresolved|finite-gpa|explicit-buffer) (.*)", line):
            fields = dict(re.findall(r"(\w+)=([^\s]+)", match[2]))
            physical_origins.append({"log_line": num, "phase": match[1], **fields})
        if world_line and (match := re.search(r"resource-core placed-physical decision (.*)", line)):
            fields = dict(re.findall(r"(\w+)=([^\s]+)", match[1]))
            placed_decisions.append({"log_line": num, **fields})
''' + anchor)

anchor = '                 "mesh_arguments": mesh_argument_observations(mesh_argument_rows),'
review = edit(review, anchor, '''                 "placed_physical_authority": physical_authority(physical_origins, placed_decisions, gpa_tables, settled),
''' + anchor)
anchor = 'def load_run(root):'
review = edit(review, anchor, '''def physical_authority(origins, decisions, tables, dispositions):
    def cut(row):
        return row.get("scene"), row.get("ordinal")
    by_cut = {(*cut(row), row.get("part")): row for row in tables}
    table_at = {cut(row): row for row in tables}
    origins_at = {cut(row): row for row in origins}
    settlements = {cut(row): row for row in dispositions if row.get("role") == "gpa"}
    stages = {}
    for world, label in (("0", "startup"), ("1", "world")):
        rows = [row for row in origins if row.get("world") == world]
        finite = [row for row in rows if row["phase"] == "finite-gpa" and row["attached"] == "1"]
        buffer = [row for row in rows if row["phase"] == "explicit-buffer" and row["attached"] == "1"]
        unresolved = [row for row in rows if row["phase"] == "unresolved"]
        joins = []
        for row in finite:
            table = by_cut.get((row["scene"], row["ordinal"], row["part"]))
            if table and table.get("physical_complete") == "1" and table.get("physical_ranges") == row["native_ranges"]:
                joins.append({"guard": row, "physical_table": table})
        stages[label] = {
            "finite_scopes_attached": len(finite), "explicit_buffer_scopes_attached": len(buffer),
            "first_exact_original_finite_joins": joins[:3], "first_buffer_scopes": buffer[:4],
            "unresolved_opcode_and_reason": dict(Counter(
                f"{row.get('opcode')}:{row.get('reason')}" for row in unresolved)),
            "first_unresolved_linear": next((row for row in unresolved if int(row["reasons"]) & 128), None),
        }
    blockers = {}
    for row in decisions:
        if row["gate"] != "3":
            continue
        at = row.get("blocker_scene"), row.get("blocker_ordinal")
        origin, table, fate = origins_at.get(at), table_at.get(at), settlements.get(at)
        key = (row["bytes"], origin and origin.get("opcode"), origin and origin.get("reasons"),
               table and table.get("physical_complete"))
        blockers.setdefault(key, {"decision": row, "emitted_original": origin,
                            "actual_gpa_table": table, "gpa_disposition": fate})
    stages["placed"] = {
        "decision_gates": dict(Counter(row["gate"] for row in decisions)),
        "first_scope_blocker": next((row for row in decisions if row["gate"] == "3"), None),
        "first_disjoint_queries": [row for row in decisions if int(row["disjoint"]) > 0][:4],
        "first_residual_by_extent_and_origin": list(blockers.values())[:12],
    }
    return stages


''' + anchor)
anchor = '                          large_converted_checks={'
review = edit(review, anchor, '''                          placed_physical_checks={
                              "world_finite_guard_attached": observed["placed_physical_authority"]["world"]["finite_scopes_attached"] > 0,
                              "startup_explicit_buffer_guard_attached": observed["placed_physical_authority"]["startup"]["explicit_buffer_scopes_attached"] > 0,
                              "actual_pool_native_copy_2580x1080": transfer["placed_shape_counts"].get("2580x1080", 0) > 0,
                              "actual_pool_native_copy_1290x540": transfer["placed_shape_counts"].get("1290x540", 0) > 0,
                          },
''' + anchor)
write("route_review.py", review)
