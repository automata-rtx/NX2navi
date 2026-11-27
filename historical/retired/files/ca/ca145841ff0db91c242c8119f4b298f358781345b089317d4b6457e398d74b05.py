"""Run the staged save-free Vulkan replay fixture under the normal GPU lease."""
from argparse import ArgumentParser
from hashlib import sha256
from pathlib import Path
import json
import os
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
PROJECT = BUILD.parents[2]


def digest(p):
    return sha256(p.read_bytes()).hexdigest()


def check_hash(path, expected):
    if digest(path) != expected:
        raise ValueError(f"Unexpected build input {path}")


def rows(text, prefix):
    return [dict(re.findall(r"(\w+)=([^\s]+)", line.split(prefix, 1)[1]))
            for line in text.splitlines() if prefix in line]


def analyze(body, mode):
    if mode == "event":
        events = rows(body, "focused-replay: event ")
        if len(events) != 1:
            raise ValueError("The original event fixture did not issue once")
        event = events[0]
        assert 0 < int(event["bound"]) < int(event["parked"]) < int(event["independent"]) < int(event["resumed"])
        assert int(event["guarded_bytes"]) == 5248 and int(event["snapshot"]) > 0
        issued = rows(body, "resource-core replay-continuation issued ")
        cuts = [row for row in issued if row["scene"] == event["resumed"] and row["snapshot"] == event["snapshot"]
                and row["event_open"] == "1" and row["retained_record"] == "1" and row["restored_state"] == "1"
                and int(row["handle_index"]) == 0 and int(row["cursor"]) > 0 and int(row["bound_ubo_slots"]) > 0]
        assert len(cuts) == 1, cuts
        uniforms = rows(body, "resource-core regular-buffer issued ")
        matched = [row for row in uniforms if row["scene"] == event["resumed"] and row["role"] == "ubo"
                   and row["provider"] == "submit-snapshot"
                   and int(row["ordinal"]) + 1 == int(cuts[0]["ordinal"])]
        assert matched, uniforms
        return {"original_event": event, "original_resume": cuts[0], "uniform_issue": matched[0]}
    phases = rows(body, "focused-replay: fates ")
    assert len(phases) == 1, phases
    fate = phases[0]
    assert 0 < int(fate["completed_part"]) < int(fate["canceled_part"]) and int(fate["guarded_bytes"]) == 128
    return {"physical_cancellation": fate}


def run(driver, mode):
    proof = json.loads((driver / "verified-build.json").read_text(encoding="utf8"))
    executable = driver / "ocarina.exe"
    check_hash(executable, proof["sha256"])
    check_hash(driver / "probe-sources.zip", proof["source_archive_sha256"])
    parent = HERE.parent
    check_hash(parent / "ocarina.exe", proof["pinned_candidate_sha256"])
    check_hash(parent / "source-overlay.zip", proof["pinned_candidate_source_sha256"])
    seed = json.loads((BUILD / "resource-core-hybrid-03/gameplay/resource-path-game-stage.json").read_text())
    for name, expected in seed["file_sha256"].items():
        if not re.fullmatch(r"sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll", name, re.I):
            continue
        source = Path(seed["stage"]) / name
        check_hash(source, expected)
        target = driver / name
        if not target.exists():
            shutil.copy2(source, target)
        check_hash(target, expected)

    out = driver / ("run-" + mode)
    out.mkdir()
    profile = out / "profile"
    profile.mkdir()
    settings = {"PROBE_FOCUSED_REPLAY": mode, "REPLAY_PART_TRACE": "1", "REGULAR_BUFFER_TRACE": "1",
                "MEMORY": "import", "FIX_ZERO": "1", "FIX_C0": "1", "VK_VALIDATION": "1",
                "REPLAY_ASYNC": "0", "REPLAY_PIPE": "0", "REPLAY_WORKERS": "0", "SUBMIT_BATCH": "1",
                "WB_SPLIT": "0", "SPLIT_DRAWS": "0", "GATE_WAIT_MS": "0", "RESOURCE_PREP": "1",
                "PIPE_PREBUILD": "0", "PIPE_SYNC": "1", "VK_RECORDER": "0",
                "DLAA": "0", "FSR4": "0", "FRAMEGEN": "off", "FULLSCREEN": "0", "INPUT": "none",
                "SHADER_CACHE": str(out / "shader-cache")}
    env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}
    env.update({f"NX2NAVI_{name}": value for name, value in settings.items()})
    sys.path.insert(0, str(PROJECT / "tools"))
    import run_game

    run_game.GPU_LOCK = PROJECT / "build/.gpu-run.lock"
    lease = run_game.take_gpu_lock(out)
    log = out / "probe.log"
    try:
        with log.open("w", encoding="utf8") as stream:
            result = subprocess.run([str(executable), "--profile", str(profile), "--probe-vkexec"], cwd=out,
                                    stdout=stream, stderr=subprocess.STDOUT, env=env, timeout=45)
    finally:
        run_game.release_gpu_lock(lease)
    check_hash(executable, proof["sha256"])
    body = log.read_text(encoding="utf8", errors="replace")
    if result.returncode:
        raise SystemExit(f"Real Vulkan replay fixture failed ({result.returncode}). See {log}")
    evidence = analyze(body, mode)
    receipt = {"driver": proof["sha256"], "candidate": proof["pinned_candidate_sha256"],
               "log_sha256": digest(log), "settings": settings, "evidence": evidence}
    (out / "native-evidence.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf8")
    print(mode, evidence, flush=True)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("driver", type=Path)
    parser.add_argument("mode", choices=["event", "parts"])
    args = parser.parse_args()
    run(args.driver.resolve(strict=True), args.mode)

