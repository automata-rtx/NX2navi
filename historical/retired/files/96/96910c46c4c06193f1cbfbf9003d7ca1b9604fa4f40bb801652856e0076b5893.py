"""Run the private guarded-pixel Vulkan texture-table fixture and check actual issued publications."""

import argparse
from hashlib import file_digest
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from zipfile import ZipFile

FOCUS = Path(__file__).resolve().parent
BUILD = FOCUS.parents[1]
PROJECT = BUILD.parents[2]


def fields(line):
    return dict(re.findall(r"([a-z_]+)=([^\s]+)", line))


def analyze_pressure(body, rows=None, overflow=None):
    if rows is None:
        tag = "resource-core texture-table issued "
        rows = [fields(line.split(tag, 1)[1]) for line in body.splitlines() if tag in line]
    if overflow is None:
        tag = "focused-texture-table: overflow "
        overflow, = [fields(line.split(tag, 1)[1]) for line in body.splitlines() if tag in line]
    active = [row for row in rows if row["scene"] == overflow["scene"]]
    replayed = [fields(line) for line in body.splitlines() if "descriptor-prefix replay " in line]
    requested = [fields(line) for line in body.splitlines() if "descriptor-prefix request " in line]
    mutated = [fields(line) for line in body.splitlines() if "focused-texture-table: prefix_mutation " in line]
    positions = {row["ordinal"]: row for row in active}
    primary = {row["ordinal"]: row for row in replayed if row["scene"] == overflow["scene"]}
    counter = {row["ordinal"]: row for row in requested if row["scene"] == overflow["scene"]}
    if len(active) != int(overflow["draws"]) or len(active) <= 32 or len({row["part"] for row in active}) <= 1 or \
        not replayed or len(primary) != int(overflow["prefixes"]) or set(primary) != set(counter) or \
        len(mutated) != len(primary) or not {row["preserve_target"] for row in mutated} == {"0", "1"} or \
        not all(int(row["queue_point"]) for row in primary.values()) or \
        any(len({row[key] for row in active}) != len(active) for key in ("authored", "set_gen", "ordinal")):
        raise ValueError("Physical bank did not replay all distinct originals through real earlier queue points")
    if len({row["set"] for row in active}) > 4 or any(int(row["set_index"]) >= 4 for row in active) or \
        any(positions[at]["authored"] != counter[at]["authored"] or positions[at]["part"] != receipt["part"]
            or positions[at]["set_index"] != receipt["set_index"] or positions[at]["queue_prefix"] != receipt["queue_point"]
            for at, receipt in primary.items()):
        raise ValueError("Prefix replay did not consume the frozen authored cut with a reused physical bank")
    return {"overflow": overflow, "prefixes": list(primary.values())}


def analyze(body, binding_retry=False):
    tag = "resource-core texture-table issued "
    rows = [fields(line.split(tag, 1)[1]) for line in body.splitlines() if tag in line]
    checks = {}
    for name in ("cold", "handed", "replay", "canceled", "typed", "overflow", "default"):
        anchor = f"focused-texture-table: {name} "
        row, = [fields(line.split(anchor, 1)[1]) for line in body.splitlines() if anchor in line]
        checks[name] = row
    if not rows or any(row["descriptor_set"] != "2" or not int(row["set_gen"]) or
                       not int(row["part"]) or not int(row["pool_id"]) or not int(row["generation"]) or
                       not int(row["authored"]) or not int(row["ordinal"]) for row in rows):
        raise ValueError("Incomplete actual issued-table provenance")

    def scene(value):
        return [row for row in rows if row["scene"] == value]

    mixed_frames = [fields(line.split("focused-texture-table: mixed ", 1)[1]) for line in body.splitlines()
                    if "focused-texture-table: mixed " in line]
    mixed_scenes = set()
    if mixed_frames:
        mixed, = mixed_frames
        mixed_scenes.update((mixed["resumed_scene"], mixed["next_scene"]))
        old, = scene(mixed["resumed_scene"])
        new, = scene(mixed["next_scene"])
        direct = [fields(line.split("resource-core cpu-sample issued ", 1)[1]) for line in body.splitlines()
                  if "resource-core cpu-sample issued " in line]
        exact = [row for row in direct if row.get("scene") == mixed["resumed_scene"] and row.get("slot") == mixed["direct"]]
        retained, = exact
        mutation, = [fields(line) for line in body.splitlines() if "focused-texture-table: mutate-before-real-retry " in line
                     and fields(line).get("scene") == old["scene"] and fields(line).get("ordinal") == old["ordinal"]]
        expected_replay = "0" if binding_retry else "1"
        if old["replay"] != "1" or new["replay"] != "0" or old["authored"] == new["authored"] or \
            retained["ordinal"] != old["ordinal"] or retained["conversion_replay"] != expected_replay or \
            retained["class"] != "native-single-mip" or retained["reads"] != "1" or not int(mutation["high"]):
            raise ValueError("Mixed replay lacked its earlier ordinary directly bound CPU read")
        checks["mixed"] = {**mixed, "retry_phase": "binding" if binding_retry else "opcode", "held_input": retained}

    default, = scene(checks["default"]["scene"])
    overflow = checks["overflow"]
    pressure_scenes = {overflow["warm"], overflow["scene"]}
    if any(row["active"] != (overflow["active"] if row["scene"] in pressure_scenes else
                            "1" if row is default else "3" if row["scene"] in mixed_scenes else "2") for row in rows):
        raise ValueError("Actual tables did not cover the full registered population and typed defaults")

    cold = checks["cold"]
    old, = scene(cold["old_scene"])
    new, = scene(cold["new_scene"])
    if int(cold["low"]) != 17 or int(cold["high"]) != 16381 or old["pool_id"] == new["pool_id"] or not int(old["cold"]):
        raise ValueError("Cold retained original identity did not survive same-pointer replacement")

    handed = checks["handed"]
    first, = scene(handed["old_scene"])
    successor, = scene(handed["new_scene"])
    if first["pool_id"] != successor["pool_id"] or first["authored"] == successor["authored"] or first["set"] == successor["set"]:
        raise ValueError("Both actual simultaneously handed publications did not have distinct exact sets")

    replay = checks["replay"]
    original, = scene(replay["old_scene"])
    later, = scene(replay["new_scene"])
    if original["replay"] != "1" or later["replay"] != "0" or original["ordinal"] != replay["ordinal"] or \
        original["authored"] == later["authored"] or original["pool_id"] != later["pool_id"]:
        raise ValueError("Replay did not consume the exact older original publication once")
    canceled, = scene(checks["canceled"]["scene"])

    typed = checks["typed"]
    graphics, = scene(typed["graphics_scene"])
    compute, = scene(typed["compute_scene"])
    if graphics["consumer"] != "graphics" or compute["consumer"] != "compute" or \
        graphics["pool_id"] != compute["pool_id"] or graphics["authored"] != compute["authored"] or \
        int(graphics["kinds"], 0) != 1 << int(typed["graphics_binding"]) or \
        int(compute["kinds"], 0) != 1 << int(typed["compute_binding"]):
        raise ValueError("Compute and graphics did not use their distinct typed array projections")

    checks.update(analyze_pressure(body, rows, overflow))
    checks["issues"] = rows
    checks["known_unhanded"] = canceled
    event_rows = [fields(line.split("focused-texture-table: event ", 1)[1]) for line in body.splitlines()
                  if "focused-texture-table: event " in line]
    if event_rows:
        event, = event_rows
        resumed, = scene(event["resumed_scene"])
        following, = scene(event["next_scene"])
        if scene(event["stopped_scene"]) or resumed["pool_id"] == following["pool_id"]:
            raise ValueError("Event resume lost the stopped original pool or issued before the event")
        checks["event"] = event
    return checks


def analyze_budget(body):
    marker = "focused-texture-table: budget "
    result, = [fields(line.split(marker, 1)[1]) for line in body.splitlines() if marker in line]
    issue_marker = "resource-core texture-table issued "
    issues = [fields(line.split(issue_marker, 1)[1]) for line in body.splitlines() if issue_marker in line]
    bound = {row["scene"]: row for row in issues}
    initial, same, capacity, recovered = (bound[result[tag]] for tag in ("initial", "same_frame", "capacity", "recovered"))
    if len(issues) != 4 or any(row["active"] != "620" or row["descriptor_set"] != "2" for row in issues):
        raise ValueError("The Vulkan test did not issue every complete 620-member original publication")
    if initial["authored"] != recovered["authored"] or initial["pool_id"] != recovered["pool_id"]:
        raise ValueError("Budget recovery selected a different authored table")
    if not (initial["pending"] == same["pending"] and initial["native_views"] == same["native_views"]
            and initial["frame"] == same["frame"] and capacity["pending"] == "1"
            and recovered["pending"] == "0" and recovered["native_views"] == "620"):
        raise ValueError("Cold time limit, native refusal or eventual retry did not use the exact observed table")
    failures = [fields(line) for line in body.splitlines() if "texture-table outcome=native-missing " in line]
    if not any(row.get("cell") == "16381" and row.get("scene") == capacity["scene"] for row in failures):
        raise ValueError("Actual native failure did not retain the known authored high cell")
    return {"cold_policy": result, "issues": issues}


def analyze_marks(body):
    marker = "focused-texture-table: marks "
    result, = [fields(line.split(marker, 1)[1]) for line in body.splitlines() if marker in line]
    issue_marker = "resource-core texture-table issued "
    issues = [fields(line.split(issue_marker, 1)[1]) for line in body.splitlines() if issue_marker in line]
    bound = {row["scene"]: row for row in issues}
    earlier, later, harvested, reclaimed = (bound[result[tag]] for tag in ("earlier", "later", "harvested", "reclaimed"))
    canceled = bound[result["canceled"]] if "canceled" in result else later
    if (earlier["pool_id"] == later["pool_id"] or canceled["pool_id"] != later["pool_id"] or later["pool_id"] != reclaimed["pool_id"]
            or later["native_views"] != "3" or harvested["native_views"] != "3"
            or reclaimed["native_views"] != "2" or reclaimed["active"] != "3"):
        raise ValueError("Original marked set publication and retirement are not evidenced")
    return {"marks": result, "issues": issues}


def analyze_remap(body):
    marker = "focused-texture-table: remap "
    result, = [fields(line.split(marker, 1)[1]) for line in body.splitlines() if marker in line]
    issue_marker = "resource-core texture-table issued "
    issues = [fields(line.split(issue_marker, 1)[1]) for line in body.splitlines() if issue_marker in line]
    bound = {row["scene"]: row for row in issues}
    old, gap, before, paused, following = (bound[result[tag]] for tag in ("old", "gap", "before", "paused", "following"))
    mappings = {int(result[tag]) for tag in ("old_mapping", "before_mapping", "following_mapping")}
    if len(issues) != 5 or len(mappings) != 3 or not all(mappings) or not int(result["held"], 16):
        raise ValueError("Native test lacks three actual GPU mappings and a held original low cell")
    if old["authored"] != gap["authored"] or gap["authored"] != before["authored"] or \
        old["pool_id"] != before["pool_id"] or paused["pool_id"] != following["pool_id"] or \
        paused["replay"] != "1" or paused["ordinal"] != result["ordinal"] or following["replay"] != "0" or \
        gap["native_views"] != "1" or any(row["native_views"] != "2" for row in (old, before, paused, following)):
        raise ValueError("Current authored cell/default/replay outcomes do not match the actual selected mappings")
    return {"remap": result, "issues": issues}


def analyze_stress(body):
    marker = "focused-texture-table: stress "
    result, = [fields(line.split(marker, 1)[1]) for line in body.splitlines() if marker in line]
    request_tag = "descriptor-prefix request "
    replay_tag = "descriptor-prefix replay "
    issued_tag = "resource-core texture-table issued "
    def rows(tag):
        return [row for line in body.splitlines() if tag in line
                and (row := fields(line.split(tag, 1)[1])).get("scene") == result["scene"]]
    requested, replayed, issued = rows(request_tag), rows(replay_tag), rows(issued_tag)
    if int(result["prefixes"]) <= 92 or len(requested) != int(result["prefixes"]) or len(replayed) != len(requested):
        raise ValueError("Stress did not complete every original prefix at the stock failure scale")
    materials = int(result["materials"])
    if materials < 2944 or int(result["active"]) < 2946 or int(result["max_nodes"]) >= 16384:
        raise ValueError("Actual distinct native materials lack bounded publication custody")
    if materials * len(replayed) <= 262144:
        raise ValueError("The same native fixture would not exceed the historical recording use-node budget")
    ordinal = result["replay_ordinal"]
    resumed, = [row for row in issued if row["ordinal"] == ordinal]
    prefix, = [row for row in replayed if row["ordinal"] == ordinal]
    if resumed["replay"] != "1" or resumed["queue_prefix"] != prefix["queue_point"] or resumed["part"] != prefix["part"]:
        raise ValueError("The exact resumed draw did not keep its later-cell deferral after a real prefix")
    if len({row["set"] for row in issued}) != 4 or any(int(row["limit"]) != 4 for row in requested):
        raise ValueError("The stress scene did not use exactly the four regular named table banks")
    retire_tag = "resource-core recording-part retired "
    queue_points = {row["queue_point"] for row in replayed}
    retired = [row for line in body.splitlines() if retire_tag in line
               and (row := fields(line.split(retire_tag, 1)[1]))["queue_point"] in queue_points]
    if not any(int(row["prefix"]) >= 64 and int(row["parts_total"]) >= 64 for row in retired):
        raise ValueError("Real queue markers did not retire prior physical parts during the original scene")
    if any(int(row["remaining_sealed_material"]) or int(row["peak_single"]) >= materials for row in retired):
        raise ValueError("Named previews accumulated material recordings across an actual queue marker")
    return {"stress": result, "resumed": resumed, "prefixes": len(requested), "retirement": retired[-1]}


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def analyze_effect_inputs(body):
    effect, = [fields(line) for line in body.splitlines() if "focused-texture-table: effect scene=" in line]
    scratch, = [fields(line) for line in body.splitlines() if "focused-texture-table: effect-scratch " in line]
    issue, = [fields(line) for line in body.splitlines() if "resource-core texture-table issued " in line
              and (row := fields(line))["scene"] == effect["scene"] and row["ordinal"] == effect["ordinal"]]
    if issue["replay"] != "1" or issue["queue_prefix"] != scratch["point"] or scratch["original"] == scratch["scratch"]:
        raise ValueError("Actual resumed operation lost its original physical readonly effect input")
    if (scratch["scene"], scratch["ordinal"]) != (issue["scene"], issue["ordinal"]) or int(effect["prefixes"]) < 2:
        raise ValueError("Guarded control check lacked its exact original marker and same-cut issue")
    return {"effect_input": effect, "scratch_reuse": scratch, "issue": issue}


def check_hash(path, expected):
    if digest(path) != expected:
        raise ValueError(f"Input identity changed: {path}")


def binding_retry_probe(driver):
    with ZipFile(driver / "probe-sources.zip") as archive:
        draw = archive.read("runtime/vk_exec_draw.c")
    return (b"if (named.failure == VK_TEXTURE_SAMPLE_DEFERRED) vk_texture_deferred_take();\n"
            b"        plat_mutex_unlock(&named_table_planning);\n        vk_exec_turn();\n"
            b"        extern void focused_texture_table_replay" in draw)


def run(driver, label, event, mixed, cold_policy, marks, prefix_cancel, workers, pressure_only, async_replay, remap, stress, effect_input):
    if not re.fullmatch(r"[a-z0-9][a-z0-9-]*", label):
        raise ValueError("Invalid native fixture run label")
    exe = driver / "ocarina.exe"
    proof = json.loads((driver / "verified-build.json").read_text(encoding="utf-8"))
    check_hash(exe, proof["sha256"])
    check_hash(driver / "probe-sources.zip", proof["source_archive_sha256"])
    seed = json.loads((BUILD / "resource-core-hybrid-03/gameplay/resource-path-game-stage.json").read_text())
    for name, expected in seed["file_sha256"].items():
        if not re.fullmatch(r"sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll", name, re.I):
            continue
        original = Path(seed["stage"]) / name
        check_hash(original, expected)
        target = driver / name
        if not target.exists():
            shutil.copy2(original, target)
        check_hash(target, expected)
    out = driver / ("run-" + label)
    out.mkdir()
    profile = out / "profile"
    profile.mkdir()
    settings = {"PROBE_FOCUSED_TEXTURE_TABLE": "1", "TEXTURE_TABLE_TRACE": "1", "MEMORY": "mirror",
                "FIX_ZERO": "1", "FIX_C0": "1", "VK_VALIDATION": "1", "REPLAY_ASYNC": str(int(async_replay)), "REPLAY_PIPE": "0",
                "REPLAY_WORKERS": str(workers), "SUBMIT_BATCH": "1", "WB_SPLIT": "0", "SPLIT_DRAWS": "0",
                "RESOURCE_PREP": "0", "PIPE_PREBUILD": "0", "PIPE_SYNC": "1", "VK_RECORDER": "0", "DLAA": "0",
                "FSR4": "0", "FRAMEGEN": "off", "FULLSCREEN": "0", "INPUT": "none", "SHADER_CACHE": str(out / "shader-cache")}
    if cold_policy:
        settings.update(PROBE_TEXTURE_TABLE_COLD_POLICY="1", POOL_CREATE_BUDGET="16", POOL_CREATE_MS="1",
                        POOL_LOAD_BACKLOG="128", POOL_LOAD_MS="1")
    else:
        settings["POOL_CREATE_MS"] = "0"
    if marks:
        settings.update(PROBE_TEXTURE_TABLE_MARKS="1", TEX_DISUSE="1", TEX_DISUSE_EVICT="1")
    if event:
        settings.update(PROBE_TEXTURE_TABLE_EVENT="1", GATE_WAIT_MS="0")
    if mixed:
        settings["PROBE_TEXTURE_TABLE_MIXED"] = "1"
    if prefix_cancel:
        settings["PROBE_TEXTURE_TABLE_PREFIX_CANCEL"] = "1"
    if pressure_only:
        settings["PROBE_TEXTURE_TABLE_PRESSURE_ONLY"] = "1"
    if remap:
        settings.update(PROBE_TEXTURE_TABLE_REMAP="1", TEXTURE_TABLE_TRACE_CELL="17")
    if stress:
        settings.update(PROBE_TEXTURE_TABLE_STRESS="1", POOL_CREATE_BUDGET="4096", RECORDING_PART_TRACE="1")
    if effect_input:
        settings.update(PROBE_TEXTURE_TABLE_EFFECT="1", MEMORY="import", RECORDING_PART_TRACE="1")
    env = {key: value for key, value in os.environ.items() if not key.startswith("NX2NAVI_")}
    env.update({f"NX2NAVI_{key}": value for key, value in settings.items()})
    sys.path.insert(0, str(PROJECT / "tools"))
    import run_game

    run_game.GPU_LOCK = PROJECT / "build/.gpu-run.lock"
    lease = run_game.take_gpu_lock(out)
    log = out / "probe.log"
    try:
        with log.open("w", encoding="utf-8") as stream:
            result = subprocess.run([str(exe), "--profile", str(profile), "--probe-vkexec"], cwd=out,
                                    stdout=stream, stderr=subprocess.STDOUT, env=env, timeout=90 if stress else 55)
    finally:
        run_game.release_gpu_lock(lease)
    check_hash(exe, proof["sha256"])
    body = log.read_text(encoding="utf-8", errors="replace")
    for line in body.splitlines():
        if any(tag in line for tag in ("texture-table", "probe-vkexec: FAILED", "FATAL:", "VUID-")):
            print(line)
    if result.returncode:
        raise SystemExit(f"Actual Vulkan fixture failed ({result.returncode}). See {log}")
    if marks:
        evidence = analyze_marks(body)
    elif cold_policy:
        evidence = analyze_budget(body)
    elif pressure_only:
        evidence = analyze_pressure(body)
    elif remap:
        evidence = analyze_remap(body)
    elif stress:
        evidence = analyze_stress(body)
    elif effect_input:
        evidence = analyze_effect_inputs(body)
    else:
        evidence = analyze(body, binding_retry_probe(driver))
    if event and "event" not in evidence:
        raise ValueError("Requested event continuation proof did not execute")
    if mixed and "mixed" not in evidence:
        raise ValueError("Requested mixed ordinary-read control did not execute")
    if prefix_cancel and effect_input and (evidence["effect_input"]["canceled"] != "1" or
                                           int(evidence["effect_input"]["completed"]) >= 12):
        raise ValueError("Requested canceled control-input tail did not execute")
    if prefix_cancel and not effect_input and (evidence["stress" if stress else "overflow"]["canceled"] != "1" or
                          int(evidence["stress" if stress else "overflow"]["tail"]) < 1):
        raise ValueError("Requested canceled tail after a completed prefix did not execute")
    receipt = {"driver": proof["sha256"], "parent": proof["parent_exe_sha256"], "log_sha256": digest(log),
               "evidence": evidence}
    (out / "native-evidence.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("driver", type=Path)
    parser.add_argument("label")
    parser.add_argument("--event", action="store_true", help="also require the original event continuation control")
    parser.add_argument("--mixed", action="store_true", help="also require mixed pooled and direct CPU sample replay")
    parser.add_argument("--cold-policy", action="store_true", help="check the actual 620-cell cold policy and capacity")
    parser.add_argument("--marks", action="store_true", help="check actual sealed set marks and timed retirement")
    parser.add_argument("--prefix-cancel", action="store_true", help="cancel an actual unhanded tail after prefix completion")
    parser.add_argument("--workers", type=int, default=1)
    parser.add_argument("--pressure-only", action="store_true")
    parser.add_argument("--async-replay", action="store_true")
    parser.add_argument("--remap", action="store_true")
    parser.add_argument("--stress", action="store_true")
    parser.add_argument("--effect-input", action="store_true")
    args = parser.parse_args()
    run(args.driver.resolve(strict=True), args.label, args.event, args.mixed, args.cold_policy, args.marks,
        args.prefix_cancel, args.workers, args.pressure_only, args.async_replay, args.remap, args.stress, args.effect_input)
