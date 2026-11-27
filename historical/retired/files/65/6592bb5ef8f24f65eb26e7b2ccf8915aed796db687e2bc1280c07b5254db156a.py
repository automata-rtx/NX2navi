"""Check original pool-bound copies, raw alias exclusion and a real still-in-flight attachment writer."""
from argparse import ArgumentParser
from hashlib import file_digest
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
PROJECT = BUILD.parents[2]
ORIGINAL = BUILD / "resource-core-hybrid-placed/focused-native/run.py"
MODES = {"bound": "4", "overlap": "5", "remap": "6", "draw": "draw", "waited": "waited", "opaque": "opaque"}
RENDERED_MODES = {"draw", "waited", "opaque"}


def require(ok, message):
    if not ok:
        raise ValueError(message)


def sha(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def rows(lines, prefix):
    return [dict(word.split("=", 1) for word in line.split(prefix, 1)[1].split() if "=" in word)
            for line in lines if prefix in line]


def verify_draw(lines, mode):
    draw, = rows(lines, "focused-placed-attachment: ")
    require(draw["prior_inflight"] == str(int(mode == "draw")) and draw["opaque"] == str(int(mode == "opaque")) and
            (draw["pixels"], draw["guards"]) == ("16384", "2112"),
            "actual writer or its complete native depth pixels were lost")
    attachment, = [row for row in rows(lines, "resource-core placed-image attachment-output ")
                   if row["scene"] == draw["writer"] and row["birth"] == draw["source_birth"]]
    copy, = [row for row in rows(lines, "resource-core transfer-plane issued ") if row["scene"] == draw["reader"]]
    fill, = [row for row in rows(lines, "focused-placement-fill: ") if row["scene"] == draw["reader"]]
    require(fill["actual"] == "1" and fill["bytes"] == "256" and int(fill["address"], 16) == int(draw["disjoint"], 16),
            "actual disjoint same-window fill must exercise the unchanged source guard")
    defined = "opaque" if mode == "opaque" else "known"
    attach_defined = "opaque" if mode == "opaque" else "candidate-initialized"
    require(attachment["established_scene"] == draw["seed"] and attachment["definedness"] == attach_defined and
            copy["source_scene"] == draw["writer"] and copy["source_ordinal"] == attachment["ordinal"] and
            copy["source_image"] == attachment["image"] and copy["source_owner"] == attachment["owner"] and
            copy["source_birth"] == draw["source_birth"] and copy["destination_birth"] == draw["destination_birth"] and
            copy["definedness"] == defined and copy["synchronization"] == "earlier-graphics-part" and
            copy["format"] == "126" and copy["aspect"] == "2" and copy["domain"] == "pool-native" and copy["full"] == "1",
            "original handed depth draw and destination copy did not use the same true held native version")
    result = {"fixture": draw, "issued_draw": attachment, "issued_copy": copy, "disjoint_fill": fill}
    if mode == "opaque":
        check, = rows(lines, "focused-placed-opacity: ")
        require(check["scene"] == draw["reader"] and check["actual"] == "1" and check["canonical"] == "0" and
                check["defined"] == "0" and int(check["part"]),
                "opaque destination must have native custody without a canonical projection")
        result["opaque_destination"] = check
    return result


def run(driver, mode, label):
    require(driver.parent == HERE and re.fullmatch(r"[a-z0-9-]+", label), "Unexpected private native run location")
    proof = read(driver / "verified-build.json")
    exe = driver / "ocarina.exe"
    require(sha(exe) == proof["sha256"] and sha(driver / "probe-sources.zip") == proof["source_archive_sha256"],
            "Driver executable or source provenance changed")
    allowed = re.compile(r"sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll", re.I)
    seed = read(BUILD / "resource-core-hybrid-03/gameplay/resource-path-game-stage.json")
    for name, digest in seed["file_sha256"].items():
        if not allowed.fullmatch(name):
            continue
        source = Path(seed["stage"]) / name
        require(sha(source) == digest, "Protected DLL baseline changed")
        target = driver / name
        if not target.exists():
            shutil.copy2(source, target)
        require(sha(target) == digest, "Native probe DLL differs from the frozen dependency")
    output = driver / f"run-{label}-{mode}"
    output.mkdir()
    profile = output / "profile"
    profile.mkdir()
    settings = {"PLACED_PROBE": MODES[mode], "PLACED_IMAGE_TRACE": "1", "NATIVE_TRANSFER_TRACE": "1", "TRANSFER_CENSUS": "1",
                "NATIVE_CUSTODY_LOG": "1", "NATIVE_ATTACHMENT_TRACE": "1", "MEMORY": "mirror", "FIX_ZERO": "1",
                "DEPTH_INIT_INLINE": "1", "RESOURCE_PREP": "0", "BARRIER_GAME": "0", "VK_VALIDATION": "1", "VK_RECORDER": "0",
                "REPLAY_ASYNC": "0", "REPLAY_PIPE": "0", "REPLAY_WORKERS": "0", "SUBMIT_BATCH": "1", "WB_SPLIT": "0",
                "PIPE_PREBUILD": "0", "PIPE_SYNC": "1", "DLAA": "0", "FSR4": "0", "FRAMEGEN": "off",
                "FULLSCREEN": "0", "INPUT": "none", "SHADER_CACHE": str(output / "shader-cache")}
    env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}
    env.update({"NX2NAVI_" + name: value for name, value in settings.items()})
    sys.path.insert(0, str(PROJECT / "tools"))
    import run_game
    run_game.GPU_LOCK = PROJECT / "build/.gpu-run.lock"
    lease = run_game.take_gpu_lock(output)
    log = output / "probe.log"
    try:
        with log.open("w", encoding="utf-8") as stream:
            result = subprocess.run([str(exe), "--profile", str(profile), "--probe-vkexec"], cwd=output, env=env,
                                    stdout=stream, stderr=subprocess.STDOUT, timeout=45)
    finally:
        run_game.release_gpu_lock(lease)
    require(sha(exe) == proof["sha256"], "Native output changed during run")
    text = log.read_text(encoding="utf-8", errors="replace")
    evidence = [line for line in text.splitlines() if any(token in line for token in
                ("focus", "transfer-plane", "placed-image", "native-attachment", "FATAL", "vk: validation"))]
    failure = None
    observed = {}
    try:
        require(result.returncode == 0, f"Native placed fixture exited {result.returncode}")
        observed = verify_draw(evidence, mode) if mode in RENDERED_MODES else runpy.run_path(str(ORIGINAL))["verify"](evidence, rows, require, mode)
    except (ValueError, KeyError) as error:
        failure = str(error)
    report = {"passed": failure is None, "error": failure, "mode": mode, "exit_code": result.returncode,
              "verified_driver": proof["sha256"], "verified_candidate": proof["pinned_candidate_sha256"],
              "settings": settings, "observed": observed, "log_sha256": sha(log), "lines": evidence,
              "validation_layer_unavailable": "VK_LAYER_KHRONOS_validation is not installed" in text}
    (output / "run.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"{mode} {proof['sha256'][:8]} {'passed' if not failure else failure} {output}")
    require(failure is None, failure)


def report(driver, label):
    require(driver.parent == HERE and re.fullmatch(r"[a-z0-9-]+", label), "Unexpected native gate location")
    proof = read(driver / "verified-build.json")
    require(sha(driver / "ocarina.exe") == proof["sha256"] and
            sha(driver / "probe-sources.zip") == proof["source_archive_sha256"], "Native gate source or executable changed")
    evidence = {}
    for mode in MODES:
        run = driver / f"run-{label}-{mode}"
        result = read(run / "run.json")
        require(result["passed"] and result["verified_driver"] == proof["sha256"] and
                result["verified_candidate"] == proof["pinned_candidate_sha256"] and sha(run / "probe.log") == result["log_sha256"],
                f"Required native placement mode {mode} is unsettled")
        evidence[mode] = {"report_sha256": sha(run / "run.json"), "log_sha256": result["log_sha256"], "observed": result["observed"]}
    gate = driver / "native-gate.json"
    gate.write_text(json.dumps({"passed": True, "driver": proof["sha256"], "parent": proof["pinned_candidate_sha256"],
        "production_composition_sha256": proof["placement_receipt_sha256"], "cases": evidence}, indent=2) + "\n", encoding="utf-8")
    print(gate)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("driver", type=Path)
    parser.add_argument("mode", choices=(*MODES, "report"))
    parser.add_argument("label")
    args = parser.parse_args()
    driver = args.driver.resolve(strict=True)
    if args.mode == "report":
        report(driver, args.label)
    else:
        run(driver, args.mode, args.label)
