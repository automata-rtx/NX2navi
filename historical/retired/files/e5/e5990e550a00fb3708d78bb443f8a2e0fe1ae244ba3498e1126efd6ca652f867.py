"""Verify real bounded shader output, its GPU consumers and public copy under the shared native lease."""
from argparse import ArgumentParser
from hashlib import file_digest
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
PROJECT = BUILD.parents[2]


def sha(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def rows(lines, prefix):
    return [dict(item.split("=", 1) for item in line.split(prefix, 1)[1].split() if "=" in item)
            for line in lines if prefix in line]


def require(check, message):
    if not check:
        raise ValueError(message)


def verify(lines, mode):
    if mode == "aba":
        maps, = rows(lines, "held-rgba8: map-aba ")
        replacement, = rows(lines, "held-rgba8: live-window ")
        require(maps["retained"] == replacement["recorded_retained"] == replacement["rejected_preserved"] == "1" and
                replacement["old"] != replacement["new"] and len(set(maps["native_owner"].split(","))) == 3 and
                len(set(maps["mapping"].split(","))) == 3,
                "real same-affine/alternate provider and live-window reinit must preserve the recorded image")
        return {"real_remap": maps, "original_window_replacement": replacement}
    if mode == "overlap":
        alias, = rows(lines, "finite-alias: ")
        require(alias["source"] != alias["alias"] and alias["earlier"] == "3" and alias["later"] == "2" and
                alias["copied"] == "44" and alias["guards"] == "192", "actual alternate native overlapping write")
        trace = rows(lines, "resource-core regular-device bound ")
        writes = [row for row in trace if row["role"] == "shader-storage" and row["address"] == alias["source"]]
        fills = [row for row in trace if row["role"] == "fill" and row["address"] == alias["alias"]]
        require(bool(writes and fills), "native scope never reported real finite writer and alternate alias fill")
        earlier, = writes
        later, = fills
        require(earlier["scene"] == later["scene"] and int(later["ordinal"]) > int(earlier["ordinal"]) and
                earlier["mapping"] != later["mapping"] and all(earlier[k] == later[k] for k in
                ("backing", "backing_offset", "buffer", "allocation", "incarnation", "offset")) and later["range"] == "4",
                "later raw window did not physically alias the shader's earlier exact native bytes")
        return {"fixture": alias, "writer": earlier, "later_alias": later}
    fixture, = rows(lines, "finite-buffer: ")
    require(fixture["mode"] == mode and fixture["gpu-observer"] == "3,3,1" and fixture["guard"] == "128",
            "real observer and bounded public-readback pixel/word fixture did not finish")
    key = int(fixture["argument"], 16)
    trace = [r for r in rows(lines, "resource-core regular-device bound ") if int(r["address"], 16) == key]
    writers = [r for r in trace if r["role"] == "shader-storage"]
    downstream = [r for r in trace if r["role"] in ("readonly-storage", "dispatch-indirect")]
    require(len(writers) == 1, "expected one actually issued normalized finite shader descriptor for the original argument binding")
    writer, = writers
    carrier = "mirror" if mode == "mirror" else "pool"
    require(writer["authority"] == "recorded-writer" and writer["carrier"] == carrier and writer["range"] == "12",
            "issued writer must be exact retained mapped 12-byte provider")
    roles = {r["role"] for r in downstream if r["scene"] == writer["scene"] and r["part"] == writer["part"] and
             r["authority"] == "ordered-result" and int(r["ordinal"]) > int(writer["ordinal"]) and
             all(r[k] == writer[k] for k in ("mapping", "backing", "allocation", "incarnation", "buffer", "offset", "range"))}
    if mode != "cancel":
        require(roles == {"readonly-storage", "dispatch-indirect"}, "same original provider did not authoritatively supply both native consumers")
    else:
        require(any(r["role"] == "readonly-storage" and int(r["scene"]) > int(writer["scene"]) for r in downstream),
                "fresh accepted later readonly consumer did not preserve the earlier provider after cancel")
    projections = rows(lines, "resource-core regular-device projection ")
    wanted = "canceled" if mode == "cancel" else "completed"
    require(any(r["scene"] == writer["scene"] and r["disposition"] == wanted for r in projections),
            "no exact public readback terminal fate for original common buffer use")
    evidence = {"fixture": fixture, "writer": writer, "consumers": downstream, "public_projection": projections}
    if mode == "mirror":
        pixels, = rows(lines, "finite-mirror: ")
        require(pixels["changed_bytes"] == "4" and pixels["before"] == "4" and pixels["after"] == "1" and
                int(pixels["raw"], 16) == key, "actual raw CPU mutation before finite writer")
        copies = [row for row in rows(lines, "mirror-origin: copy ") if row["allocation"] == writer["allocation"] and
                  row["incarnation"] == writer["incarnation"] and row["coherent"] == "1"]
        full = [row for row in copies if row["full"] == "1" and row["size"] == row["copied"]]
        partial = [row for row in copies if row["full"] == "0" and 0 < int(row["copied"]) < int(row["size"]) and
                   int(row["first_offset"]) <= int(writer["offset"]) < int(row["last_end"])]
        require(full and partial and int(partial[-1]["queue"]) > int(full[0]["queue"]),
                "actual partial mirror transfer after the full raw import transfer")
        require(int(writer["mapping"]) > 0 and int(writer["origin_queue"]) >= int(partial[-1]["queue"]) and
                int(writer["source_generation"]) > 0 and writer["origin_status"] == "ready",
                "finite writer did not bind the real mirrored source version after its partial copy")
        if "origin_epoch" in writer:
            require(writer["origin_epoch"] == partial[-1]["queue_epoch"] and writer["origin_part"] == partial[-1]["part"] and
                    writer["origin_queue"] == partial[-1]["queue"] and writer["source_generation"] == partial[-1]["generation"],
                    "actual raw mirror version must retain the exact partial copy queue point and recording part")
        evidence.update(cpu_mutation=pixels, full_copy=full[0], partial_copy=partial[-1])
    return evidence


def run(driver, mode, label):
    require(driver.parent == HERE and re.fullmatch(r"[a-z0-9-]+", label), "Unexpected focused run path")
    proof = read(driver / "verified-build.json")
    exe = driver / "ocarina.exe"
    require(sha(exe) == proof["sha256"] and sha(driver / "probe-sources.zip") == proof["source_archive_sha256"],
            "Native finite-writer build or source changed")
    allowed = re.compile(r"sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll", re.I)
    dependency = read(BUILD / "resource-core-hybrid-03/gameplay/resource-path-game-stage.json")
    for name, expected in dependency["file_sha256"].items():
        if allowed.fullmatch(name):
            original = Path(dependency["stage"]) / name
            require(sha(original) == expected, "Installed protected dependency drifted")
            local = driver / name
            if not local.exists():
                shutil.copy2(original, local)
            require(sha(local) == expected, "Focused dependency drifted")
    output = driver / f"run-{label}-{mode}"
    output.mkdir()
    profile = output / "profile"
    profile.mkdir()
    settings = {"PROBE_FINITE_BUFFER": mode, "REGULAR_BUFFER_TRACE": "1", "IMAGE_PRODUCER_TRACE": "1",
                "NATIVE_CUSTODY_LOG": "1", "NATIVE_ATTACHMENT_TRACE": "1", "MEMORY": "mirror", "FIX_ZERO": "1",
                "DEPTH_INIT_INLINE": "1", "BARRIER_GAME": "0", "VK_VALIDATION": "1", "VK_RECORDER": "0",
                "REPLAY_ASYNC": "0", "REPLAY_PIPE": "0", "REPLAY_WORKERS": "0", "SUBMIT_BATCH": "1", "WB_SPLIT": "0",
                "PIPE_PREBUILD": "0", "PIPE_SYNC": "1", "DLAA": "0", "FSR4": "0", "FRAMEGEN": "off",
                "FULLSCREEN": "0", "INPUT": "none", "SHADER_CACHE": str(output / "shader-cache")}
    if mode == "mirror":
        settings["MIRROR_ORIGIN_TRACE"] = "1"
    env = {k: v for k, v in os.environ.items() if not k.startswith("NX2NAVI_")}
    env.update({"NX2NAVI_" + k: v for k, v in settings.items()})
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
    content = log.read_text(encoding="utf-8", errors="replace")
    lines = [line for line in content.splitlines() if any(x in line for x in
             ("regular-device", "regular-buffer retire", "finite-buffer:", "held-rgba8", "vk: validation", "FATAL:")) or
             (mode == "mirror" and ("finite-mirror:" in line or "mirror-origin:" in line)) or
             (mode == "overlap" and "finite-alias:" in line)]
    failure = None
    evidence = {}
    try:
        require(result.returncode == 0, f"Focused buffer fixture exited {result.returncode}")
        evidence = verify(lines, mode)
    except (KeyError, ValueError) as error:
        failure = str(error)
    report = {"passed": failure is None, "error": failure, "mode": mode, "exit_code": result.returncode,
              "driver_sha256": proof["sha256"], "candidate_sha256": proof["candidate_sha256"], "settings": settings,
              "observed": evidence, "log_sha256": sha(log), "evidence": lines}
    (output / "run.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"{mode} {proof['sha256'][:8]} {'passed' if failure is None else failure}")
    require(failure is None, failure)


def report(driver, label):
    require(driver.parent == HERE and re.fullmatch(r"[a-z0-9-]+", label), "Unexpected native gate path")
    proof = read(driver / "verified-build.json")
    require(sha(driver / "ocarina.exe") == proof["sha256"] and
            sha(driver / "probe-sources.zip") == proof["source_archive_sha256"], "Finite fixture identity changed")
    cases = {}
    for mode in ("mirror", "write", "cancel", "aba", "overlap"):
        run_path = driver / f"run-{label}-{mode}"
        saved = read(run_path / "run.json")
        require(saved["passed"] and saved["exit_code"] == 0 and saved["driver_sha256"] == proof["sha256"] and
                sha(run_path / "probe.log") == saved["log_sha256"], f"Exact finite driver control still unsettled: {mode}")
        cases[mode] = {"run_sha256": sha(run_path / "run.json"), "log_sha256": saved["log_sha256"],
                       "observed": verify(saved["evidence"], mode)}
    path = driver / "native-gate.json"
    path.write_text(json.dumps({"passed": True, "candidate_sha256": proof["candidate_sha256"],
             "driver_sha256": proof["sha256"], "source_archive_sha256": proof["source_archive_sha256"],
             "cases": cases}, indent=2) + "\n", encoding="utf-8")
    print(path, sha(path))


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("driver", type=Path)
    parser.add_argument("mode", choices=("write", "cancel", "mirror", "aba", "overlap", "report"))
    parser.add_argument("label")
    args = parser.parse_args()
    driver = args.driver.resolve(strict=True)
    if args.mode == "report":
        report(driver, args.label)
    else:
        run(driver, args.mode, args.label)
