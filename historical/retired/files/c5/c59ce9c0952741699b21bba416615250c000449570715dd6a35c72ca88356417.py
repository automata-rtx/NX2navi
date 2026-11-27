"""Run the private sampler pool fixture in a clean offscreen profile."""

import argparse
from pathlib import Path
import os
import re
import shutil
import struct
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from stage import FOCUS, PROJECT, STAGE, build


def shader_uses_cell(path):
    data = path.read_bytes()
    if len(data) % 4:
        return False
    words = struct.unpack(f"<{len(data) // 4}I", data)
    if len(words) < 5 or words[0] != 0x07230203:
        return False
    sets, bindings, constants, accesses = {}, {}, {}, []
    pos = 5
    while pos < len(words):
        count, op = words[pos] >> 16, words[pos] & 0xffff
        if not count or pos + count > len(words):
            return False
        args = words[pos + 1:pos + count]
        if op == 71 and len(args) == 3:
            if args[1] == 33:
                bindings[args[0]] = args[2]
            if args[1] == 34:
                sets[args[0]] = args[2]
        if op == 43 and len(args) == 3:
            constants[args[1]] = args[2]
        if op == 65 and len(args) == 4:
            accesses.append((args[2], args[3]))
        pos += count
    return any(sets.get(variable) == 2 and bindings.get(variable) == 16 and constants.get(cell) == 3
               for variable, cell in accesses)


def sampler_rows(lines, prefix):
    return [dict(word.split("=", 1) for word in line.split(prefix, 1)[1].split() if "=" in word)
            for line in lines if prefix in line]


def core_receipts(lines):
    issues = sampler_rows(lines, "resource-core sampler-pool issued ")
    retired = sampler_rows(lines, "resource-core sampler-pool retire ")
    native = sampler_rows(lines, "sampler-native: issued ")
    canceled, = sampler_rows(lines, "sampler-native: known-unhanded ")
    overflow, = sampler_rows(lines, "sampler-native: overflow ")
    reinit, = sampler_rows(lines, "sampler-native: reinit ")
    by_position = {(row["scene"], row["ordinal"]): row for row in issues}
    settled = {(row["set_gen"], row["scene"], row["part"]): row["disposition"] for row in retired}
    build.require(len(by_position) == len(issues) and len(settled) == len(retired),
                  "Duplicate selected original position or actual settlement")
    build.require(len(native) >= 4 and issues and all(row["n"] == "4096" and row["populated"] == "1" and
                  row["descriptor_set"] == "2" and row["binding"] == "16" and int(row["pool_id"]) and int(row["part"])
                  and int(row["set_gen"]) for row in issues), "Missing exact 4096-cell selected native publications")
    first = [by_position[(row["scene"], row["ordinal"])] for row in native]
    for witness, selected in zip(native, first):
        build.require(int(witness["set"], 16) == int(selected["set"], 16) and
                      int(witness["original_pool"], 16) == int(selected["pool"], 16),
                      "Typed publication differs from the actual bound set or original NVN sampler pool")
    a, b, c, replacement = first[:4]
    build.require(len({row["pool_id"] for row in first}) == 1 and len({row["version"] for row in (a, b, c, replacement)}) == 4 and
                  a["set"] != b["set"] and a["set_gen"] != b["set_gen"] and c["scene"] == canceled["fence"] and
                  replacement["part"] != c["part"] and first[-1]["set"] == a["set"] and first[-1]["set_gen"] != a["set_gen"],
                  "Different original revisions must retain separate physical publications and recycle only after completion")
    for row in first:
        disposition = "canceled" if row is c else "completed"
        build.require(settled.get((row["set_gen"], row["scene"], row["part"])) == disposition,
                      f"Wrong typed disposition on exact sampler generation {row['set_gen']}")
    many = [row for row in issues if row["scene"] == overflow["fence"]]
    build.require(len(many) == int(overflow["draws"]) and len(many) > 4 and
                  len({row["part"] for row in many}) == 1 and len({row["version"] for row in many}) == len(many) and
                  len({row["set"] for row in many}) == len({row["set_gen"] for row in many}) == len(many) and
                  any(int(row["set_index"]) >= 4 for row in many) and all(row["pool_id"] == a["pool_id"] and
                  settled.get((row["set_gen"],row["scene"],row["part"])) == "completed" for row in many),
                  "More than four original revisions need distinct physical leases in one real recording part")
    prior, = [row for row in issues if row["scene"] == reinit["old_fence"]]
    current, = [row for row in issues if row["scene"] == reinit["new_fence"]]
    build.require(prior["pool_id"] == a["pool_id"] and prior["version"] == many[-1]["version"] and
                  current["pool_id"] != prior["pool_id"] and int(current["pool"],16) == int(prior["pool"],16) ==
                  int(reinit["original"],16), "Deferred command must retain original incarnation across same-address reinitialize")
    return {"pending_a_and_b": first[:2], "confirmed_canceled": c, "reused_physical_a": first[-1],
            "single_part_overflow": many, "same_pointer_old_and_new": [prior, current]}


def run(label, run_label):
    out = FOCUS / label
    proof = build.read_json(out / "verified-probe.json")
    exe = out / "ocarina.exe"
    build.check_hash(exe, proof["exe_sha256"])
    work = out / ("run-" + run_label)
    work.mkdir()
    seed = build.read_json(STAGE.parent / "resource-core-hybrid-03" / "gameplay" / "resource-path-game-stage.json")
    for name, digest in seed["file_sha256"].items():
        if re.fullmatch(r"sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll",
                        name, flags=re.IGNORECASE):
            source = Path(seed["stage"]) / name
            build.check_hash(source, digest)
            target = out / name
            if not target.is_file():
                shutil.copy2(source, target)
            build.check_hash(target, digest)
    profile = work / "profile"
    sidecars = work / "modules"
    profile.mkdir()
    sidecars.mkdir()
    settings = {"PROBE_SAMPLER_PUBLICATION": "1", "SAMPLER_PUBLICATION_TRACE": "1", "MEMORY": "mirror", "REPLAY_ASYNC": "0", "REPLAY_PIPE": "0",
                "REPLAY_WORKERS": "0", "SUBMIT_BATCH": "1", "WB_SPLIT": "0", "PIPE_PREBUILD": "0", "PIPE_SYNC": "1",
                "SAMPLER_POOL_OBS": "1", "SAMPLER_POOL_OBS_DIR": str(sidecars), "DLAA": "0", "FSR4": "0",
                "FRAMEGEN": "off", "FULLSCREEN": "0", "INPUT": "none", "VK_VALIDATION": "1", "VK_RECORDER": "0",
                "SHADER_CACHE": str(work / "shader-cache")}
    values = {key: value for key, value in os.environ.items() if not key.startswith("NX2NAVI_")}
    values.update({f"NX2NAVI_{key}": value for key, value in settings.items()})
    sys.path.insert(0, str(PROJECT / "tools"))
    import run_game
    run_game.GPU_LOCK = PROJECT / "build" / ".gpu-run.lock"
    args = [str(exe), "--profile", str(profile), "--probe-vkexec"]
    log = work / "probe.log"
    lease = run_game.take_gpu_lock(work)
    try:
        with log.open("w", encoding="utf-8") as stream:
            result = subprocess.run(args, cwd=work, stdout=stream, stderr=subprocess.STDOUT, env=values, timeout=50)
    finally:
        run_game.release_gpu_lock(lease)
    build.check_hash(exe, proof["exe_sha256"])
    raw = log.read_text(encoding="utf-8", errors="replace")
    found = [(str(path.relative_to(work)), build.file_hash(path)) for path in sidecars.glob("*.spv") if shader_uses_cell(path)]
    receipts = [line for line in raw.splitlines()
                if "sampler-native:" in line or "sampler-pool " in line or line.startswith("probe-vkexec: FAILED")]
    observed = [line for line in receipts if "sampler-pool observed" in line and "slots=4096" in line]
    admitted_module = any(any(f"module_sha256={digest}" in line for line in observed) for _, digest in found)
    expected = result.returncode == 0 and any("sampler-native: passed " in line for line in receipts)
    passed = expected and admitted_module
    core = {}
    errors = []
    if passed and "runtime/vk_sampler_publication.h" in proof["source_overlay"]:
        try:
            core = core_receipts(receipts)
        except (KeyError, ValueError) as error:
            passed = False
            errors.append(str(error))
    record = {"passed": passed, "exit_code": result.returncode, "executable": proof["exe_sha256"],
              "parent": proof["parent_exe_sha256"], "receipts": receipts, "settings": settings, "args": args,
              "sidecars": found, "actual_issued_set2_binding16_cell3": admitted_module, "core": core, "errors": errors,
              "log_sha256": build.file_hash(log),
              "validation_layer_unavailable": "VK_LAYER_KHRONOS_validation is not installed" in raw}
    build.write_json(work / "run.json", record)
    print(*receipts, *errors, sep="\n", flush=True)
    build.require(passed, f"Sampler publication driver test failed (exit {result.returncode}); see {log}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("label")
    parser.add_argument("run_label")
    args = parser.parse_args()
    if not all(re.fullmatch(r"[a-z0-9][a-z0-9-]*", value) for value in (args.label, args.run_label)):
        parser.error("invalid private fixture/run label")
    run(args.label, args.run_label)
