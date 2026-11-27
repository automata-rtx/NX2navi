from pathlib import Path
import shutil

LEAF = Path(__file__).resolve().parent
PARENT = LEAF.with_name("resource-core-hybrid-converted-resident-on-segments")
OUT = LEAF / "gameplay"
OUT.mkdir(exist_ok=True)
for name in ("preflight.py", "compact_wsi.py", "fg_companion.py", "terminal_report_native_aa.py", "resource-path-game-stage.json"):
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
launch = edit(launch, "fdd563ad3a40a3a9882e25296dc8017901889d59ac4f3cbfc764a73fedd2f955",
              "0645592ed40deb7d856f5a67c3a0fb09829c6d7157fb625447c5d092d330ec69")
launch = edit(launch, "resource-core-hybrid-converted-segments-on-mesh", PARENT.name)
launch = edit(launch, "Resident source preservation must descend from verified fdd563ad",
              "Driver-cache and helper admission must descend from verified 0645592e")
write("launch_pair.py", launch)

run = source("run_native_game_aa.py")
run = edit(run, '    settings["VOLUME_SAMPLE_OBS"] = "1"',
           '    settings["VOLUME_SAMPLE_OBS"] = "1"\n    settings["RESIDUAL_BUDGET_OBS"] = "1"')
run = edit(run, "volume-sample) ", "volume-sample|pool-marks) |vk_pipeline: cache admission |vk: ASTC helper admission ")
write("run_native_game_aa.py", run)

review = source("route_review.py")
review = edit(review, 'SETTING_DIAGNOSTICS = {', 'SETTING_DIAGNOSTICS = {"RESIDUAL_BUDGET_OBS", ')
review = edit(review, "    resident_releases, volume_reads = [], []",
              "    resident_releases, volume_reads = [], []\n    budget_cache, budget_astc, budget_marks = [], [], []")
anchor = '        if "resource-core buffer-image emitted" in line:'
review = edit(review, anchor, r'''        if match := re.search(r"vk_pipeline: cache admission (create|merge|destroyed) (.*)", line):
            fields = dict(re.findall(r"(\w+)=([^\s]+)", match[2]))
            budget_cache.append({"log_line": num, "world": bool(world_line), "phase": match[1], **fields})
        if match := re.search(r"vk: ASTC helper admission (.*)", line):
            fields = dict(re.findall(r"(\w+)=([^\s]+)", match[1]))
            budget_astc.append({"log_line": num, "world": bool(world_line), **fields})
        if match := re.search(r"resource-core pool-marks (materialized|destroyed)(.*)", line):
            fields = dict(re.findall(r"(\w+)=([^\s]+)", match[2]))
            budget_marks.append({"log_line": num, "world": bool(world_line), "phase": match[1], **fields})
''' + anchor)

anchor = '                 "mesh_arguments": mesh_argument_observations(mesh_argument_rows),'
review = edit(review, anchor, '''                 "residual_budget": residual_budget_observations(budget_cache, budget_astc, budget_marks),
''' + anchor)
anchor = 'def load_run(root):'
review = edit(review, anchor, '''def residual_budget_observations(cache_rows, astc_rows, marks):
    create = [row for row in cache_rows if row["phase"] == "create" and row["result"] == "0"]
    merge = [row for row in cache_rows if row["phase"] == "merge" and row["result"] == "0"]
    used = sorted({row["role"] for row in astc_rows if row["result"] == "0"})
    materialized = [row for row in marks if row["phase"] == "materialized"]
    retired = [row for row in marks if row["phase"] == "destroyed"]
    return {
        "cache_operations": cache_rows,
        "cached_input_create_sizes": sorted(int(row["file_bytes"]) for row in create),
        "nonempty_cache_merge_sizes": sorted(int(row["file_bytes"]) for row in merge),
        "cache_destroys": sum(row["phase"] == "destroyed" for row in cache_rows),
        "driver_cache_estimate_formula_matches": bool(create or merge) and all(
            int(row["estimated_bytes"]) == 2**26 + int(row["file_bytes"]) + int(row["file_bytes"]) // 2
            for row in create + merge),
        "actual_astc_helper_roles": used, "astc_rows": astc_rows,
        "marks_real_five_buffers": any(row.get("buffers") == "5" and row.get("requested_bytes") == "655360"
                                      for row in materialized),
        "marks_explicit_destroy_observed": any(row.get("buffers") == "5" and row.get("requested_bytes") == "655360" and
                                              any(fate["log_line"] > row["log_line"] for fate in retired)
                                              for row in materialized),
        "marks": marks,
    }


''' + anchor)
anchor = '                          large_converted_checks={'
review = edit(review, anchor, '''                          residual_budget_checks={
                              "actual_initial_base_and_play_cache_create": len(observed["residual_budget"]["cached_input_create_sizes"]) >= 2,
                              "actual_startup_cache_merge": bool(observed["residual_budget"]["nonempty_cache_merge_sizes"]),
                              "opaque_create_merge_estimates_measured": observed["residual_budget"]["driver_cache_estimate_formula_matches"],
                              "actual_astc_helpers_used": bool(observed["residual_budget"]["actual_astc_helper_roles"]),
                              "actual_pool_mark_buffers_materialized": observed["residual_budget"]["marks_real_five_buffers"],
                          },
''' + anchor)
write("route_review.py", review)
