"""Run the save-free C0 output witness under the project's shared GPU lease."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from stage import FOCUS, STAGE, RECIPE


def rows(lines, prefix):
    return [
        dict(part.split("=", 1) for part in line.split(prefix, 1)[1].split() if "=" in part)
        for line in lines if prefix in line
    ]


def verify(lines):
    require = RECIPE["require"]
    writes = rows(lines, "resource-core native-output issued ")
    complete = rows(lines, "resource-core native-output completed ")
    canceled = rows(lines, "resource-core native-output canceled ")
    pixels = {}
    for phase in ("seed", "full-after-push-change", "shifted-partial", "after-unhanded-successor",
                  "after-unhanded-foreign-alias", "canonical-alias-private-plane", "same-recording-authoritative",
                  "same-recording-canonical-alias"):
        report, = rows(lines, f"focused-c0: {phase} ")
        require((report.get("pixels"), report.get("guards")) == ("551", "672"), f"{phase} did not read all pixels and guards")
        pixels[phase] = report
    require((len(writes), len(complete), len(canceled)) == (6, 5, 1), "Expected six issued cuts, five handed completions and one cancellation")
    expected_boxes = [(0, 0, 29, 19, 1), (3, 5, 13, 7, 0)] + [(0, 0, 29, 19, 1)] * 4
    identity_keys = ("native_owner", "image", "view", "mapping", "backing", "original_registration",
                     "original_serial", "selected_serial")
    cut_keys = ("scene", "ordinal", "batch", "fence")
    identity = tuple(writes[0][key] for key in identity_keys)
    fates = {tuple(row[key] for key in cut_keys): "completed" for row in complete}
    fates.update({tuple(row[key] for key in cut_keys): "canceled" for row in canceled})
    require(len(fates) == len(writes), "Every actual write must have a unique, settled recording ticket")
    for index, (row, expected) in enumerate(zip(writes, expected_boxes)):
        require(tuple(row[k] for k in identity_keys) == identity, "Writer changed its selected image or canonical owner")
        require(row["original_serial"] != row["selected_serial"], "Original RGB9E5F alias and selected Vk122 were not distinct")
        require(tuple(int(row[k], 0) for k in ("x", "y", "width", "height", "full")) == expected,
                f"Writer {index} rectangle mismatched its rendered pixels")
        require((row["opcode"], row["set"], row["binding"], row["format"], row["base_format"], row["c0_bytes"]) ==
                ("27", "0", "3", "98", "122", "2048"), "Exact Vk98 storage and generated C0 packet bind missing")
        fate = fates[tuple(row[key] for key in cut_keys)]
        require(fate == ("canceled" if index == 2 else "completed"), f"Unexpected actual queue disposition for writer {index}")
    mutation, = rows(lines, "focused-c0: mutate-after-capture ")
    require((mutation["original-max"], mutation["replay-max"], mutation["replay-origin"]) == ("28,18", "12,6", "3,5"),
            "Original packed observations did not survive a mutation of replay push state")
    require((int(mutation["buffer"], 16), int(mutation["offset"], 0), int(mutation["size"], 0)) ==
            (int(writes[0]["c0_buffer"], 16), int(writes[0]["c0_offset"], 0), int(writes[0]["c0_bytes"], 0)),
            "Mutation witness must name the exact packed C0 descriptor consumed by the admitted original writer")
    sampled = rows(lines, "focused-c0: actual-reader ")
    require(len(sampled) == len(pixels) and all(row["image"] == sampled[0]["image"] and row["view"] == sampled[0]["view"] and
            (row["opcode"], row["set"], row["binding"]) == ("26", "1", "5") for row in sampled),
            "Eight later native fragment reads must use one image and its exact sampled view")
    require(int(sampled[0]["image"], 16) == int(writes[0]["image"], 16) and
            int(sampled[0]["view"], 16) != int(writes[0]["view"], 16),
            "B3 Vk98 and B5 Vk122 must be distinct views of one carrier image")
    reads = rows(lines, "resource-core native-output sample-issued ")
    published = {row["scene"]: row for row in reads}
    positive = ("full-after-push-change", "same-recording-authoritative")
    require(set(published) == {pixels[phase]["reader"] for phase in positive} and len(reads) == len(positive),
            "Only the two proven full writer-to-reader cuts may use native content authority")
    for phase, producer in zip(positive, (writes[0], writes[4])):
        consumer = published[pixels[phase]["reader"]]
        require(consumer["producer_fate"] == ("active" if phase == positive[1] else "completed"),
                f"{phase} did not use the expected queue disposition")
        require((consumer["producer_scene"], consumer["producer_ordinal"], consumer["producer_batch"]) ==
                tuple(producer[key] for key in ("scene", "ordinal", "batch")) and
                all(consumer[key] == producer[key] for key in (
                    "image", "native_owner", "mapping", "backing", "content_epoch", "full", "width", "height",
                    "c0_offset", "c0_bytes", "max_x", "max_y", "origin_x", "origin_y")) and
                consumer["producer_view"] == producer["view"] and consumer["producer_fence"] == producer["fence"] and
                (consumer["set"], consumer["binding"], consumer["format"]) == ("1", "5", "122"),
                f"Actual {phase} reader did not bind its proved same-owner producer")
    full_reader = published[pixels["full-after-push-change"]["reader"]]
    require(int(full_reader["scene"]) >= int(full_reader["producer_scene"]) + 7,
            "Completed C0 authority did not survive the six actual intervening batches")
    alias_writes = rows(lines, "focused-c0: alias-write ")
    require(len(alias_writes) == 8 and [row["discard"] for row in alias_writes] == ["0"] * 6 + ["1", "0"] and
            int(alias_writes[6]["value"], 0) == 0xacacacac and int(alias_writes[-1]["value"], 0) == 0x7b3c5926,
            "Real handed and known-unhanded canonical writes did not yield distinct guarded reports")
    qualifications = rows(lines, "resource-core native-output consumer qualification ")
    require(any(row.get("reason") == "canonical-overlap" for row in qualifications),
            "Actual alias overlap needs typed rejection as well as unchanged private-plane bytes")
    return {"writes": writes, "settlements": list(fates.values()), "pixels": pixels, "sampled": sampled,
            "core_native_reads": reads, "refusals": qualifications}


def run(label):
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
    out = driver / ("run-" + label)
    out.mkdir()
    profile = out / "profile"
    profile.mkdir()
    settings = {"PROBE_FOCUSED_C0": "1", "MEMORY": "mirror", "FIX_ZERO": "1", "FIX_C0": "1",
                "VK_VALIDATION": "1", "REPLAY_ASYNC": "0", "REPLAY_PIPE": "0", "REPLAY_WORKERS": "0",
                "SUBMIT_BATCH": "1", "WB_SPLIT": "0", "UBO_SNAPSHOT": "1", "PIPE_PREBUILD": "0",
                "PIPE_SYNC": "1", "NATIVE_CUSTODY_LOG": "1", "VK_RECORDER": "0", "RESOURCE_PREP": "0",
                "DLAA": "0", "FSR4": "0", "FRAMEGEN": "off", "FULLSCREEN": "0", "INPUT": "none",
                "SHADER_CACHE": str(out / "shader-cache")}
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
                ("focused-c0:", "native-output ", "probe-vkexec: FAILED"))]
    measured = {}
    error = None
    try:
        require(result.returncode == 0, f"Native driver process exited {result.returncode}")
        measured = verify(evidence)
    except (KeyError, ValueError) as err:
        error = str(err)
    RECIPE["write_json"](out / "run.json", {
        "passed": not error, "error": error, "exit_code": result.returncode, "args": args,
        "verified_driver": proof["sha256"], "verified_candidate": proof["pinned_candidate_sha256"],
        "settings": settings, "exact_shader_ids": {"recipe_reference": proof["canonical_shader"], **proof["synthetic_shaders"]},
        "observed": measured, "lines": evidence, "log_sha256": RECIPE["file_hash"](log),
        "validation_layer_unavailable": "VK_LAYER_KHRONOS_validation is not installed" in body,
    })
    print(*evidence, sep="\n")
    subprocess.run([sys.executable, "-B", str(build / "resource-core-thread-storage/cleanup.py"), "--stage-end", "09"], check=True)
    require(not error, f"{error}. Native C0 receipts are in {out}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("label")
    run(parser.parse_args().label)
