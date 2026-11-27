"""Verify native regular-buffer byte, descriptor and queue-use evidence."""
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


def verify_regression(lines, mode, work):
    build = STAGE.parent
    if mode == "c0":
        path = build / "resource-core-hybrid-09/focused-native/run.py"
        wanted = {"rows", "verify"}
        namespace = {"RECIPE": RECIPE}
    else:
        path = build / "resource-core-hybrid-08/focused-native/run.py"
        wanted = {"sampler_rows", "core_receipts", "shader_uses_cell"}
        import struct
        namespace = {"build": SimpleNamespace(require=RECIPE["require"]), "struct": struct}
    tree = ast.parse(path.read_text(encoding="utf-8"), filename=str(path))
    selected = [node for node in tree.body if isinstance(node, ast.FunctionDef) and node.name in wanted]
    if {node.name for node in selected} != wanted:
        raise ValueError(f"Missing accepted verification entry points in {path}")
    exec(compile(ast.Module(body=selected, type_ignores=[]), str(path), "exec"), namespace)
    if mode == "c0":
        return namespace["verify"](lines)
    RECIPE["require"](any("sampler-native: passed" in row for row in lines), "Retained sampler driver pixels were not proved")
    witness = namespace["core_receipts"](lines)
    usable = [(str(p.relative_to(work)), RECIPE["file_hash"](p)) for p in (work / "modules").glob("*.spv")
              if namespace["shader_uses_cell"](p)]
    RECIPE["require"](any(f"module_sha256={digest}" in row and "slots=4096" in row
                          for _, digest in usable for row in lines), "Retained sampler exact issued shader did not read original table")
    return {"core": witness, "issued_shader_witnesses": usable}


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
                 "sampler-native:", "sampler-pool ", "probe-vkexec: FAILED"))]
    measured = {}
    error = None
    try:
        require(result.returncode == 0, f"Native driver process exited {result.returncode}")
        if mode in {"c0", "sampler"}:
            measured = verify_regression(evidence, mode, out)
        elif mode == "mirror":
            measured = verify_mirror(evidence)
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
    subprocess.run([sys.executable, "-B", str(build / "resource-core-thread-storage/cleanup.py"), "--stage-end", "10c"], check=True)
    require(not error, f"{error}. Native regular-buffer receipts are in {out}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("label")
    parser.add_argument("mode", choices=("snapshot", "direct", "c0", "sampler", "mirror"))
    args = parser.parse_args()
    run(args.label, args.mode)
