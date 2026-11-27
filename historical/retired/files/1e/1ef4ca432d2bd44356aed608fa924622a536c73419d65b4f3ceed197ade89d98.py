"""Run the verified save-free retained WSI driver on the shared GPU lease."""

import argparse
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
STAGE = HERE.parent
BUILD = STAGE.parent
REPO = BUILD.parents[2]
RECIPE = runpy.run_path(str(BUILD / "resource-core-hybrid-10c" / "build_candidate.py"))


def run(parent_hash, label):
    require = RECIPE["require"]
    read = RECIPE["read_json"]
    check = RECIPE["check_hash"]
    write = RECIPE["write_json"]
    digest = RECIPE["file_hash"]
    require(re.fullmatch(r"[0-9a-f]{12}", parent_hash) and re.fullmatch(r"[a-z0-9][a-z0-9-]*", label),
            "Expected an exact recorded parent prefix and a simple unique run label")
    driver = STAGE / "syntax" / (parent_hash + "-focused")
    proof = read(driver / "verified-build.json")
    require(proof["parent"].startswith(parent_hash), "Wrong pinned WSI parent")
    parent = Path(proof["parent_path"])
    check(parent / "ocarina.exe", proof["parent"])
    check(parent / "source-overlay.zip", proof["parent_archive"])
    exe = driver / "ocarina.exe"
    check(exe, proof["sha256"])
    check(driver / "probe-sources.zip", proof["source_archive_sha256"])
    seed = read(BUILD / "resource-core-hybrid-03" / "gameplay" / "resource-path-game-stage.json")
    for name, checksum in seed["file_sha256"].items():
        if re.fullmatch(r"sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll",
                        name, flags=re.IGNORECASE):
            dll = Path(seed["stage"]) / name
            check(dll, checksum)
            target = driver / name
            if not target.is_file():
                shutil.copy2(dll, target)
            check(target, checksum)
    stage_index = Path(seed["stage"]) / "romfs-index.bin"
    check(stage_index, seed["file_sha256"]["romfs-index.bin"])
    romfs = Path(seed["asset_links"]["romfs"]).resolve(strict=True)
    require((romfs / "romfs.bin").is_file(), "The read-only WSI overlay prerequisite is absent")
    output = driver / ("run-" + label)
    output.mkdir()
    profile = output / "profile"
    profile.mkdir()
    settings = {"PROBE_FOCUSED_PRESENT": "1", "PRESENT_SOURCE_TRACE": "ab", "MEMORY": "import", "FIX_ZERO": "1",
                "VK_VALIDATION": "1", "REPLAY_ASYNC": "0", "REPLAY_PIPE": "0", "REPLAY_WORKERS": "0",
                "SUBMIT_BATCH": "1", "WB_SPLIT": "0", "PIPE_PREBUILD": "0", "PIPE_SYNC": "1", "VK_RECORDER": "0",
                "DLAA": "0", "FSR4": "0", "FRAMEGEN": "off", "FULLSCREEN": "0", "INPUT": "none",
                                "UPSCALER": "bilinear", "WINDOW_SIZE": "900x620", "ROMFS_INDEX": str(stage_index),
                "ROMFS": str(romfs), "SHADER_CACHE": str(output / "shader-cache")}
    env = {key: value for key, value in os.environ.items() if not key.startswith("NX2NAVI_")}
    env.update({f"NX2NAVI_{key}": value for key, value in settings.items()})
    sys.path.insert(0, str(REPO / "tools"))
    import run_game
    run_game.GPU_LOCK = REPO / "build/.gpu-run.lock"
    log = output / "probe.log"
    lease = run_game.take_gpu_lock(output)
    try:
        with log.open("w", encoding="utf-8") as stream:
            args = [str(exe), "--profile", str(profile), "--probe-vkexec"]
            result = subprocess.run(args, cwd=output, stdout=stream, stderr=subprocess.STDOUT, env=env, timeout=60)
    finally:
        run_game.release_gpu_lock(lease)
    check(exe, proof["sha256"])
    body = log.read_text(encoding="utf-8", errors="replace")
    evidence = [line for line in body.splitlines() if any(tag in line for tag in
                ("focused-present:", "resource-core present-source", "probe-vkexec: FAILED", "gfx: window", "FATAL:"))]
    errors = None
    try:
        require(result.returncode == 0, f"Native WSI driver process exited {result.returncode}")
        prefix = "resource-core present-source "
        rows = {}
        for line in evidence:
            if prefix not in line:
                continue
            phase, *pairs = line.split(prefix, 1)[1].split()
            rows.setdefault(phase, []).append(dict(pair.split("=", 1) for pair in pairs if "=" in pair))
        submitted = rows["submitted"]
        accepted = rows["accepted"]
        canceled, = rows["canceled"]
        completed = rows["completed"]
        require(len(submitted) == len(accepted) == len(completed) == 2, "Incomplete real queue fate for accepted sources")
        matched = lambda values: {(r["frame"], r["source"], r["owner"], r["generation"]) for r in values}
        require(matched(submitted) == matched(accepted) == matched(completed), "Queue/WSI/fence source join is not exact")
        require(all(r["source"] != canceled["source"] for r in submitted), "Known unsent source reached native graphics submit")
        require([(r["output_width"], r["output_height"]) for r in accepted] == [("900", "620"), ("1000", "680")],
                "Expected two actual target sizes including the real resize")
        require(all(int(r["handed_through"]) >= int(r["recorded_through"]) > 0 for r in submitted),
                "Earlier real handed producer fence not covered by the composition read")
        require(any("focused-present: passed accepted=2 known_unsent=1 native_destruction=1" in line for line in evidence),
                "Missing retained content bytes or destruction witness")
    except (KeyError, ValueError) as error:
        errors = str(error)
    write(output / "run.json", {"passed": errors is None, "error": errors, "exit_code": result.returncode,
                               "driver_sha256": proof["sha256"], "parent_sha256": proof["parent"], "settings": settings,
                               "log_sha256": digest(log), "evidence": evidence,
                               "validation_layer_unavailable": "VK_LAYER_KHRONOS_validation is not installed" in body})
    print(*evidence, sep="\n")
    require(errors is None, f"{errors}. Native WSI results are in {output}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("parent_prefix")
    parser.add_argument("label")
    args = parser.parse_args()
    run(args.parent_prefix, args.label)


