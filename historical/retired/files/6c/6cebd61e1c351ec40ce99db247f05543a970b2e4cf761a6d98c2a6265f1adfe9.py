"""Verify native image-plane authority, queue disposition, guarded bytes and retained regressions."""
import argparse
import ast
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parent))
from stage import FOCUS, STAGE, RECIPE


def rows(lines, prefix):
    return [
        dict(part.split("=", 1) for part in line.split(prefix, 1)[1].split() if "=" in part)
        for line in lines if prefix in line
    ]


def triple(row):
    return tuple(int(row[key], 16 if key == "buffer" else 0) for key in ("buffer", "offset", "range"))


def verify(lines, mode):
    require = RECIPE["require"]
    phases = ("first-snapshot", "snapshot-reuse", "snapshot-after-eviction", "canceled-old-arena-and-index", "native-u16", "native-u32")
    if mode == "direct":
        phases = ("direct-aligned", "direct-misaligned")
    issues = rows(lines, "resource-core regular-buffer issued ")
    retires = rows(lines, "resource-core regular-buffer retire ")
    packed = rows(lines, "focused-regular: packed ")
    indices = rows(lines, "focused-regular: index-bind ")
    arenas = rows(lines, "focused-regular: arena ")
    imports = {item["name"]: {**item, "range": item["bytes"]} for item in rows(lines, "focused-regular: import ")}
    require(all(row["raw"] == "1" for row in imports.values()), "Control test requires actual raw imported read sources")

    results = {}
    for phase in phases:
        observed, = rows(lines, f"focused-regular: {phase} ")
        scene = observed["scene"]
        canceled = phase == "canceled-old-arena-and-index"
        require((observed["pixels"], observed["guards"], observed["last-part"]) ==
                ("512", "576", "0" if canceled else "1"), f"Incomplete pixels/guard or wrong queue disposition for {phase}")
        live = [row for row in issues if row["scene"] == scene]
        ubo = [row for row in live if row["role"] == "ubo"]
        ssbo = [row for row in live if row["role"] == "ssbo"]
        index, = [row for row in live if row["role"] == "index"]
        actual, = [row for row in indices if row["scene"] == scene]
        expected = (12, 12, 0, "prepared-immutable") if phase == "native-u16" else (
            (24, 24, 1, "prepared-immutable") if phase == "native-u32" else (36, 72, 0, "raw-capture"))
        require((int(index["bytes"]), int(index["range"]), int(index["index_type"]), index["provider"]) == expected and
                all(index[key] == actual[key] for key in ("buffer", "offset", "index_type")),
                f"Original index bytes and exact actual Vulkan bind differ for {phase}")
        actual_ubo = [row for row in packed if row["scene"] == scene and row["set"] == "1" and row["binding"] in {"1", "4"}]
        require(len(actual_ubo) == 2 and triple(actual_ubo[0]) == triple(actual_ubo[1]) and triple(actual_ubo[0])[2] == 960,
                f"Two actual UBO references must reuse one 960-byte physical read for {phase}")
        aligned_ssbo = [row for row in packed if row["scene"] == scene and row["set"] == "1" and row["binding"] == "2"]
        require(len(aligned_ssbo) == 1 and triple(aligned_ssbo[0]) == triple(imports["aligned-ssbo"]),
                f"Aligned readonly storage should remain the actual original raw buffer for {phase}")
        if phase == "direct-aligned":
            require(not ubo and triple(actual_ubo[0]) == triple(imports["aligned-ubo"]),
                    "Aligned uniform control should remain the original buffer with no new admission")
        else:
            once, = ubo
            require(triple(once) == triple(actual_ubo[0]) and int(once["bytes"]) == 960 and int(once["part"]) > 0,
                    f"Original UBO was not admitted once against the actual packed range for {phase}")
            if mode == "direct":
                require(once["provider"] == "raw-capture" and triple(once) != triple(imports["unaligned-ubo"]),
                        "Misaligned uniform control must consume the normal immutable scratch payload")
            else:
                require(once["provider"] == "submit-snapshot" and int(once["snapshot"]) > 0,
                        f"Uniform read was not the original submission snapshot for {phase}")
        if phase in {"native-u16", "native-u32"}:
            readonly, = ssbo
            require(readonly["provider"] == "prepared-immutable" and int(readonly["bytes"]) >= 4,
                    f"Original readonly storage in the independent vertex effect must use its proved capture for {phase}")
        else:
            require(not ssbo, f"Aligned live readonly storage should not require extra materialization for {phase}")
        expected_uses = {(row["part"], row["buffer"]) for row in live}
        actual_uses = [row for row in retires if row["scene"] == scene]
        require(len(actual_uses) == len(expected_uses) and
                {(row["part"], row["buffer"]) for row in actual_uses} == expected_uses and
                all(row["disposition"] == ("canceled" if canceled else "completed") for row in actual_uses),
                f"Expected one correctly settled physical lease per actual part and buffer for {phase}")
        results[phase] = {"pixels": observed, "reads": live, "physical_uses": actual_uses}

    if mode == "snapshot":
        cooldown, = rows(lines, "focused-regular: original-index-cooldown ")
        require(cooldown == {"freeze": "denied", "bytes": "36"}, "First actual original U8 read needs thaw-hold evidence")
        mutate, = rows(lines, "focused-regular: post-capture mutation ")
        require(mutate["scene"] == results[phases[0]]["pixels"]["scene"] and mutate["original-bytes"] == "36",
                "Source change must follow the original capture")
        expected_reuse = ("0", "1", "0")
        for phase, reuse in zip(phases, expected_reuse):
            arena, = [row for row in arenas if row["scene"] == results[phase]["pixels"]["scene"]]
            require(arena["reused"] == reuse, f"{phase} did not exercise expected real arena creation or reuse")
        reclaimed, = rows(lines, "focused-regular: arena-reclaimed ")
        require(int(reclaimed["count"]) > 0, "Idle snapshot eviction was not observed")
    return results


def verify_mirror(lines):
    require = RECIPE["require"]
    source, = rows(lines, "focused-regular: mirror ")
    cooldown, = rows(lines, "focused-regular: original-index-cooldown ")
    mutation, = rows(lines, "focused-regular: post-capture mutation ")
    require(cooldown == {"freeze": "denied", "bytes": "36"} and source["mirror"] != source["guest"] and
            int(source["vertex"], 0) - int(source["original"], 0) == 256 and source["room"] == "192",
            "Original 36-byte CPU input must coexist with an adjacent, distinct native mirrored VBO")
    issues = rows(lines, "resource-core regular-buffer issued ")
    declines = rows(lines, "resource-core regular-buffer declined ")
    retires = rows(lines, "resource-core regular-buffer retire ")
    binds = rows(lines, "focused-regular: index-bind ")
    vertices = rows(lines, "focused-regular: vertex-bind ")
    fill, = rows(lines, "focused-regular: gpu-fill ")
    guards, = rows(lines, "focused-regular: mirror-overlap-bytes ")
    result = {}
    for phase, expected in (("mirror-held-original", "left"), ("mirror-later-original", "right"),
                            ("mirror-overlapping-gpu-write", "right")):
        pixels, = rows(lines, f"focused-regular: {phase} ")
        scene = pixels["scene"]
        vertex, = [row for row in vertices if row["scene"] == scene]
        require(pixels["geometry"] == expected and
                (pixels["pixels"], pixels["guards"], pixels["last-part"]) == ("512", "576", "1"),
                f"Expected guarded graphics output for {phase}")
        require((vertex["address"], vertex["buffer"], vertex["offset"], vertex["range"]) ==
                (source["vertex"], source["mirror"], source["vertex_offset"], source["room"]),
                f"Actual vertex shader input did not bind the same adjacent live mirror in {phase}")
        index = [row for row in issues if row["scene"] == scene and row["role"] == "index"]
        if phase == "mirror-overlapping-gpu-write":
            require(not index, "Actual overlapping original GPU writer must deny scoped U8 capture")
            decline, = [row for row in declines if row["scene"] == scene and row["role"] == "index"]
            require(decline["reason"] == "earlier-or-overlapping-authority" and decline["address"] == source["original"] and
                    decline["bytes"] == "36" and decline["device_alloc"] == "0" and
                    fill == {"scene": scene, "address": source["original"], "buffer": source["mirror"], "bytes": "36"} and
                    guards == {"filled": "36", "adjacent-guards": "32"},
                    "Must prove the real exact-range mirrored writer and its guards plus the precise refusal")
            result[phase] = {"pixels": pixels, "vertex": vertex, "fill": fill, "decline": decline, "guards": guards}
        else:
            selected, = index
            native, = [row for row in binds if row["scene"] == scene]
            retire, = [row for row in retires if row["scene"] == scene and row["part"] == selected["part"] and
                       row["buffer"] == selected["buffer"]]
            require((selected["address"], selected["bytes"], selected["range"], selected["index_type"],
                     selected["provider"], selected["cpu_origin"]) ==
                    (source["original"], "36", "72", "0", "raw-capture", "mirrored-import") and
                    all(native[key] == selected[key] for key in ("buffer", "offset", "index_type")) and
                    selected["buffer"] not in {source["mirror"], source["guest"]} and retire["disposition"] == "completed",
                    "Actual native draw must use a distinct retained widened payload from the imported CPU view")
            result[phase] = {"pixels": pixels, "vertex": vertex, "index": selected, "retire": retire}
    require(result["mirror-held-original"]["pixels"]["scene"] == mutation["scene"] and
            result["mirror-held-original"]["index"]["ordinal"] == mutation["ordinal"] and mutation["index"] == source["original"],
            "Mutation needs to follow the exact original positive capture")
    return result


def verify_c0(lines):
    # Reuse the accepted original C0 bank, exact rectangles, actual native bind and guard checks.
    # This stage adds a different positive consumer receipt, so take only the original writer checks.
    path = STAGE.parent / "resource-core-hybrid-09/focused-native/run.py"
    tree = ast.parse(path.read_text(encoding="utf-8"), filename=str(path))
    verify, = [node for node in tree.body if isinstance(node, ast.FunctionDef) and node.name == "verify"]
    head = []
    for step in verify.body:
        if (isinstance(step, ast.Assign) and isinstance(step.targets[0], ast.Name) and
                step.targets[0].id == "reads"):
            break
        head.append(step)
    else:
        raise ValueError("No exact boundary in accepted C0 writer checker")
    head.extend(ast.parse('return {"writes": writes, "settlements": fates, "pixels": pixels, "sampled": sampled}').body)
    verify.body = head
    namespace = {"RECIPE": RECIPE, "rows": rows}
    module = ast.fix_missing_locations(ast.Module(body=[verify], type_ignores=[]))
    exec(compile(module, str(path), "exec"), namespace)
    facts = namespace["verify"](lines)
    require = RECIPE["require"]
    outputs = facts["pixels"]
    writer = facts["writes"][0]
    plane = rows(lines, "resource-core image-plane issued ")
    carrier, = [item for item in plane if item["scene"] == writer["scene"] and item["ordinal"] == writer["ordinal"]]
    require(all(carrier[key] == writer[key] for key in ("image", "mapping", "backing")) and
            carrier["part"] == writer["batch"] and carrier["role"] == "initialize",
            "Generated C0 writer must publish the exact common carrier at its actual cut")
    samples = rows(lines, "resource-core image-plane sample-issued ")
    joined = {item["scene"]: item for item in samples}
    expected = ("seed", "full-after-push-change", "after-unhanded-foreign-alias")
    require(set(joined) == {outputs[name]["reader"] for name in expected} and len(samples) == len(expected),
            "Only original whole and uncanceled registry writes may be selected")
    for name in expected[1:]:
        read = joined[outputs[name]["reader"]]
        require(all(read[key] == carrier[key] for key in ("owner", "birth", "image", "mapping", "backing")) and
                (read["producer_scene"], read["producer_ordinal"], read["producer_part"]) ==
                (carrier["scene"], carrier["ordinal"], carrier["part"]) and
                (read["set"], read["binding"], read["format"]) == ("1", "5", "122") and
                int(read["scene"]) >= int(writer["scene"]) + 7,
                f"{name} missed the actual retained common C0 version")
        if name == "after-unhanded-foreign-alias":
            require(int(outputs[name]["after"]) < int(read["scene"]), "Expected separate abandoned alias batch")
    fallback, = rows(lines, "resource-core native-output sample-issued ")
    require(fallback["scene"] == outputs["same-recording-authoritative"]["reader"] and
            fallback["producer_scene"] == fallback["scene"] and fallback["producer_fate"] == "active",
            "The same recording still uses existing Stage09 ownership authority")
    alias = rows(lines, "focused-c0: alias-write ")
    require(len(alias) == 8 and [row["discard"] for row in alias] == ["0"] * 6 + ["1", "0"] and
            int(alias[6]["value"], 0) == 0xacacacac and int(alias[-1]["value"], 0) == 0x7b3c5926,
            "Real handed and known-unhanded canonical writes did not produce the independently guarded bytes")
    return {**facts, "settlements": list(facts["settlements"].values()), "common_plane_reads": samples,
            "same_recording_stage09": fallback, "alias_writes": alias}


def verify_regression(lines, mode, work):
    if mode == "c0":
        return verify_c0(lines)
    path = STAGE.parent / "resource-core-hybrid-08/focused-native/run.py"
    wanted = {"sampler_rows", "core_receipts", "shader_uses_cell"}
    import struct
    namespace = {"build": SimpleNamespace(require=RECIPE["require"]), "struct": struct}
    tree = ast.parse(path.read_text(encoding="utf-8"), filename=str(path))
    selected = [node for node in tree.body if isinstance(node, ast.FunctionDef) and node.name in wanted]
    if {node.name for node in selected} != wanted:
        raise ValueError(f"Missing accepted verification entry points in {path}")
    exec(compile(ast.Module(body=selected, type_ignores=[]), str(path), "exec"), namespace)
    RECIPE["require"](any("sampler-native: passed" in row for row in lines), "Retained sampler driver pixels were not proved")
    witness = namespace["core_receipts"](lines)
    usable = [(str(p.relative_to(work)), RECIPE["file_hash"](p)) for p in (work / "modules").glob("*.spv")
              if namespace["shader_uses_cell"](p)]
    RECIPE["require"](any(f"module_sha256={digest}" in row and "slots=4096" in row
                          for _, digest in usable for row in lines), "Retained sampler exact issued shader did not read original table")
    return {"core": witness, "issued_shader_witnesses": usable}


HELD_MODES = {"ordered-b2t": "1", "clear": "2", "cancel": "3", "remap": "5", "foreign-between": "9",
              "foreign-after": "10", "disjoint": "11", "partial-clear": "12", "handed-clear": "13",
              "cancel-clear": "14", "opaque": "16"}


def verify_plane(lines, mode):
    require = RECIPE["require"]
    writes = rows(lines, "resource-core image-plane issued ")
    sampled = rows(lines, "resource-core image-plane sample-issued ")
    loaded = rows(lines, "resource-core image-plane load-issued ")
    if mode == "attachment":
        initialized, = rows(lines, "focused-attachment: phase=full-clear ")
        altered, = rows(lines, "focused-attachment: phase=load-and-scissored-clear ")
        cached, = rows(lines, "focused-attachment: phase=cached-load-and-scissored-clear ")
        require(initialized["pixels"] == altered["pixels"] == cached["pixels"] == "1702" and
                initialized["guards"] == altered["guards"] == cached["guards"] == "1600" and
                altered["partial"] == cached["partial"] == "418" and
                altered["preserved"] == cached["preserved"] == "1284",
                "Both independently mapped pairs must pass guarded full and partial reads")
        for fmt in ("37", "126"):
            for phase, path in ((altered, "preselected"), (cached, "cached-target")):
                seed, = [row for row in writes if row["format"] == fmt and row["role"] == "initialize" and
                         row["scene"] == phase["prior_scene"]]
                read, = [row for row in loaded if row["format"] == fmt and row["scene"] == phase["scene"] and
                         row["path"] == path]
                later, = [row for row in writes if row["format"] == fmt and row["role"] == "preserve" and
                          row["scene"] == phase["scene"]]
                require(all(seed[key] == read[key] == later[key] for key in ("owner", "birth", "image", "mapping", "backing")) and
                        (seed["scene"], seed["ordinal"], seed["part"]) ==
                        (read["producer_scene"], read["producer_ordinal"], read["producer_part"]) and
                        (int(seed["scene"]), int(seed["ordinal"])) < (int(read["scene"]), int(read["ordinal"])) <
                        (int(later["scene"]), int(later["ordinal"])),
                        f"Actual {path} LOAD must read the retained Vk{fmt} image before its partial writer")
                if path == "cached-target":
                    require(seed["part"] == later["part"], "Cached-target producer and partial writer must share the actual part")
        watched_seeds = rows(lines, "resource-core image-plane-watch seed ")
        watched_loads = rows(lines, "resource-core image-plane-watch load ")
        require(len(watched_seeds) == len(watched_loads) == 2, "The observer must follow exactly one color and one depth birth")
        for slot, fmt in (("1", "37"), ("2", "126")):
            seed, = [row for row in watched_seeds if row["watch"] == slot]
            first, = [row for row in watched_loads if row["watch"] == slot]
            actual, = [row for row in loaded if row["scene"] == cached["scene"] and
                       row["path"] == "cached-target" and row["format"] == fmt]
            require(seed["format"] == fmt and seed["world_us"] == "0" and first["same_birth"] == "1" and
                    (seed["scene"], seed["ordinal"], seed["part"]) ==
                    (actual["producer_scene"], actual["producer_ordinal"], actual["producer_part"]) and
                    (first["scene"], first["ordinal"], first["view"]) ==
                    (actual["scene"], actual["ordinal"], actual["view"]) and
                    all(seed[key] == first[key] == actual[key] for key in ("image", "birth", "mapping", "backing")),
                    f"Observer slot {slot} must identify the earlier clear and actual cached LOAD")
        return {"full": initialized, "partial": altered, "cached": cached, "writes": writes, "loads": loaded,
                "watch_seeds": watched_seeds, "watch_loads": watched_loads}
    label = {"ordered-b2t": "ordered"}.get(mode, mode)
    output = rows(lines, f"held-rgba8: mode={label} passed ")
    require(len(output) == 1 and output[0]["seed-bytes"] == "2048", "Native ordered/retained output and guards not verified")
    if mode in {"clear", "disjoint", "handed-clear"}:
        candidates = [row for row in writes if row["opcode"] == "45" and row["role"] == "preserve"]
        writer, = candidates
        native, = [row for row in sampled if row["stage"] == "5" and row["producer_scene"] == writer["scene"] and
                   row["producer_ordinal"] == writer["ordinal"]]
        require(all(writer[key] == native[key] for key in ("owner", "birth", "image", "mapping", "backing")) and
                native["producer_part"] == writer["part"], "New native compute sample must consume the original preserved GPU version")
    if mode in {"foreign-between", "opaque", "partial-clear", "cancel", "cancel-clear", "remap"}:
        for sample in sampled:
            for writer in writes:
                if writer["opcode"] == "45" and (writer["scene"], writer["ordinal"]) == (
                        sample["producer_scene"], sample["producer_ordinal"]):
                    if mode not in {"cancel", "cancel-clear", "remap"} or sample["scene"] != writer["scene"]:
                        raise ValueError("Unsupported later consumer claimed a conflicting or abandoned writer")
    return {"pixels": output[0], "writes": writes, "samples": sampled}



ATTACHMENT_ORDER = {"opaque-earlier": "1", "opaque-later": "2", "opaque-no-stamp": "3", "physical-cross-batch": "4"}


def verify_attachment_order(lines, mode):
    require = RECIPE["require"]
    wanted = ATTACHMENT_ORDER[mode]
    result, = rows(lines, "focused-attachment-order: mode=")
    dispatch, = rows(lines, "focused-attachment-order: dispatch=")
    seeds = rows(lines, "resource-core image-plane-watch seed ")
    watched = rows(lines, "resource-core image-plane-watch load ")
    admitted = rows(lines, "resource-core image-plane load-issued ")
    physical = rows(lines, "resource-core native-attachment load-issued ")
    scene = result["scene"]
    require(dispatch["scene"] == scene and dispatch["stamp"] == ("0" if wanted in ("3", "4") else "1") and
            (result["attachment_pixels"], result["compute_pixels"], result["guards"]) == ("1702", "551", "2272"),
            "Original replay dispatch and all three precise GPU byte reports are required")
    require({row["format"] for row in seeds} == {"37", "126"} and len(seeds) == len(watched) == 2,
            "The two full original attachment clears must be watched separately")
    for seed in seeds:
        load, = [row for row in watched if row["watch"] == seed["watch"]]
        require(load["same_birth"] == "1" and load["scene"] == seed["scene"] == scene and
                int(load["ordinal"]) > max(int(seed["ordinal"]), int(dispatch["ordinal"])) and
                (int(seed["ordinal"]) < int(dispatch["ordinal"])) == (wanted == "2"),
                "Demand, complete seed and actual dispatch must be at the intended original command cuts")
    writer = str(int(dispatch["ordinal"]) + 1)
    depth, = [row for row in watched if row["actual_format"] == "126"]
    require(depth["has_view"] == "1" and depth["view_levels"] == depth["view_layers"] == "0,0" and
            depth["type"] == "1" and depth["layer"] == depth["level"] == "0" and depth["layers"] == "1",
            "The authored array/default spelling must resolve to the actual one-layer 2D depth view")
    if wanted == "1":
        require(len(admitted) == 2 and all(row["path"] == "cached-target" for row in admitted) and
                all(row["result"] == "retained" and int(row["earlier_opaque"]) > 0 and
                    row["earlier_scene"] == scene and row["earlier_ordinal"] == writer for row in watched),
                "Both same-image cached attachment LOADs need the exact earlier command-local opaque writer")
    else:
        require(not [row for row in admitted if row["scene"] == scene] and all(
                    row["result"] != "retained" and row["block_scene"] == scene and
                    row["block_ordinal"] == writer and int(row["guard_reason"]) > 0 and
                    (row["block_command"] == row["read_command"] if wanted == "2" else
                     int(row["block_command"], 0) == int(row["block_part"]) == 0) for row in watched),
                "The later or unstamped actual opaque dispatch must block both original LOADs")
    if wanted != "1":
        original = [row for row in physical if row['scene'] == scene]
        require({row['format'] for row in original} == {'37', '126'} and all(
            row['part'] == row['prior_part'] and row['prior_completed'] == '0' and row['domain'] == 'native-only'
            for row in original), 'Both physical-only color/depth LOADs must use the actual same command seed')
    descendants = rows(lines, 'focused-native-attachment: ')
    if wanted == '4':
        cross, transfer = descendants
        require(cross['phase'] == 'completed-load' and transfer['phase'] == 'transfer-compat' and
                cross['prior_scene'] == cross['original_seed'] == scene and transfer['prior_scene'] == cross['scene'] and
                (cross['pixels'], cross['guards'], transfer['pixels'], transfer['guards']) == ('1702', '1600', '851', '800'),
                'The completed prior scene and the transfer replacement both need complete guarded readback')
        later = [row for row in physical if row['scene'] == cross['scene']]
        require({row['format'] for row in later} == {'37', '126'} and all(
            row['prior_scene'] == row['seed_scene'] == scene and row['prior_completed'] == '1' and
            row['part'] != row['prior_part'] and int(row['prior_ordinal']) > int(row['seed_ordinal'])
            for row in later), 'Actual later LOADs must preserve the native version after the previously executed scissor writes')
        require(not any(row['scene'] == transfer['scene'] and row['format'] == '37' for row in physical),
                'An unimported real upload must revoke the previously retained native color version')
    return {"result": result, "dispatch": dispatch, "seeds": seeds, "watch_loads": watched, "admitted": admitted,
            "native_only_loads": physical, "descendants": descendants}


def run(label, mode):
    build = STAGE.parent
    project = build.parents[2]
    require = RECIPE["require"]
    check = RECIPE["check_hash"]
    read = RECIPE["read_json"]
    require(re.fullmatch(r"[a-z0-9][a-z0-9-]*", label), "Invalid focused run label")
    driver = FOCUS / "driver"
    proof = read(driver / "verified-build.json")
    exe = driver / "ocarina.exe"
    check(exe, proof["sha256"])
    check(driver / "probe-sources.zip", proof["source_archive_sha256"])
    check(STAGE / "ocarina.exe", proof["pinned_candidate_sha256"])
    check(STAGE / "source-overlay.zip", proof["pinned_candidate_source_sha256"])
    seed = read(build / "resource-core-hybrid-03/gameplay/resource-path-game-stage.json")
    for name, digest in seed["file_sha256"].items():
        if re.fullmatch(r"sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll",
                        name, flags=re.IGNORECASE):
            dll = Path(seed["stage"]) / name
            check(dll, digest)
            target = driver / name
            if not target.is_file():
                shutil.copy2(dll, target)
            check(target, digest)
    out = driver / ("run-" + label + "-" + mode)
    out.mkdir()
    profile = out / "profile"
    profile.mkdir()
    settings = {"PROBE_FOCUSED_REGULAR": mode, "MEMORY": "import", "FIX_ZERO": "1", "FIX_C0": "1",
                "VK_VALIDATION": "1", "REPLAY_ASYNC": "0", "REPLAY_PIPE": "0", "REPLAY_WORKERS": "0",
                "SUBMIT_BATCH": "1", "WB_SPLIT": "0",
                "UBO_SNAPSHOT": "0" if mode == "direct" else "1", "PIPE_PREBUILD": "0",
                "PIPE_SYNC": "1", "REGULAR_BUFFER_TRACE": "1", "VK_RECORDER": "0",
                "DLAA": "0", "FSR4": "0", "FRAMEGEN": "off", "FULLSCREEN": "0", "INPUT": "none",
                "SHADER_CACHE": str(out / "shader-cache")}
    if mode == "mirror":
        settings.update(MEMORY="mirror", REGULAR_BUFFER_DECLINE_TRACE="1")
    if mode in HELD_MODES or mode == "attachment" or mode in ATTACHMENT_ORDER:
        del settings["PROBE_FOCUSED_REGULAR"]
        settings.update(MEMORY="mirror", NATIVE_CUSTODY_LOG="1", RESOURCE_PREP="0", BARRIER_GAME="0")
        if mode == "attachment":
            settings.update(PROBE_FOCUSED_ATTACHMENT="1", IMAGE_PLANE_WATCH="1")
        elif mode in ATTACHMENT_ORDER:
            settings.update(PROBE_ATTACHMENT_ORDER=ATTACHMENT_ORDER[mode], IMAGE_PLANE_WATCH="1")
            settings["NATIVE_ATTACHMENT_TRACE"] = "1"
        else:
            settings["PROBE_CUSTODY"] = HELD_MODES[mode]
    if mode in {"c0", "sampler"}:
        del settings["PROBE_FOCUSED_REGULAR"]
        del settings["REGULAR_BUFFER_TRACE"]
        settings["MEMORY"] = "mirror"
        if mode == "c0":
            settings.update(PROBE_FOCUSED_C0="1", NATIVE_CUSTODY_LOG="1", RESOURCE_PREP="0")
        else:
            (out / "modules").mkdir()
            settings.update(PROBE_SAMPLER_PUBLICATION="1", SAMPLER_PUBLICATION_TRACE="1",
                            SAMPLER_POOL_OBS="1", SAMPLER_POOL_OBS_DIR=str(out / "modules"))
    env = {key: value for key, value in os.environ.items() if not key.startswith("NX2NAVI_")}
    env.update({f"NX2NAVI_{key}": value for key, value in settings.items()})
    sys.path.insert(0, str(project / "tools"))
    import run_game

    run_game.GPU_LOCK = project / "build/.gpu-run.lock"
    args = [str(exe), "--profile", str(profile), "--probe-vkexec"]
    log = out / "probe.log"
    lease = run_game.take_gpu_lock(out)
    try:
        with log.open("w", encoding="utf-8") as stream:
            result = subprocess.run(args, cwd=out, stdout=stream, stderr=subprocess.STDOUT, env=env, timeout=55)
    finally:
        run_game.release_gpu_lock(lease)
    check(exe, proof["sha256"])
    body = log.read_text(encoding="utf-8", errors="replace")
    evidence = [line for line in body.splitlines() if any(tag in line for tag in
                ("focused-regular:", "regular-buffer ", "focused-c0:", "native-output ",
                 "sampler-native:", "sampler-pool ", "probe-vkexec: FAILED", "held-rgba8:",
                 "image-plane ", "image-plane-watch ", "focused-attachment:", "focused-attachment-order:", "resource-core native-attachment ", "focused-native-attachment:", "FATAL:"))]
    measured = {}
    error = None
    try:
        require(result.returncode == 0, f"Native driver process exited {result.returncode}")
        if mode in {"c0", "sampler"}:
            measured = verify_regression(evidence, mode, out)
        elif mode in ATTACHMENT_ORDER:
            measured = verify_attachment_order(evidence, mode)
        elif mode == "mirror":
            measured = verify_mirror(evidence)
        elif mode in HELD_MODES or mode == "attachment":
            measured = verify_plane(evidence, mode)
        else:
            measured = verify(evidence, mode)
    except (KeyError, ValueError) as err:
        error = str(err)
    RECIPE["write_json"](out / "run.json", {
        "passed": not error, "error": error, "exit_code": result.returncode, "args": args,
        "verified_driver": proof["sha256"], "verified_candidate": proof["pinned_candidate_sha256"],
        "settings": settings, "shader_hashes": proof["synthetic_shaders"], "mode": mode,
        "observed": measured, "lines": evidence, "log_sha256": RECIPE["file_hash"](log),
        "validation_layer_unavailable": "VK_LAYER_KHRONOS_validation is not installed" in body,
    })
    print(*evidence, sep="\n")
    subprocess.run([sys.executable, "-B", str(build / "resource-core-thread-storage/cleanup.py"), "--stage-end", STAGE.name.removeprefix("resource-core-hybrid-")], check=True)
    require(not error, f"{error}. Native regular-buffer receipts are in {out}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("label")
    parser.add_argument("mode", choices=("snapshot", "direct", "c0", "sampler", "mirror", "attachment", *ATTACHMENT_ORDER, *HELD_MODES))
    args = parser.parse_args()
    run(args.label, args.mode)
