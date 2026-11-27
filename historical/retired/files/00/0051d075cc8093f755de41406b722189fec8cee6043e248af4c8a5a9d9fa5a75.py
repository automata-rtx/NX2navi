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
    proof, = rows(body, "result-prefix-fixture: passed ")
    cut, = rows(body, "result-prefix-fixture: guest-cut ")
    descriptor, = rows(body, "result-prefix-fixture: descriptor-cut ")
    writable, = rows(body, "result-prefix-fixture: writable ")
    assert writable == dict(unchanged="256", repeated_queries="1", thaw_queries="1", remap_queries="1", stale_rejected="1")
    assert proof["mode"] == mode and proof["scene"] == cut["scene"] == descriptor["scene"]
    assert int(proof["original_reports"]) == 12418 and int(proof["distinct"]) == 4225
    assert 0 < int(descriptor["point"]) < int(proof["automatic"]) < int(proof["cut"])
    assert descriptor["untouched"] == "1" and int(descriptor["pending"]) >= 3
    assert int(cut["count"]) == 512 and int(cut["event"]) == 25 and int(cut["valid"]) == 1
    assert int(cut["pending"]) < 16
    parts = rows(body, "resource-core result-prefix ")
    assert len(parts) >= 3 and sum(int(row["writers"]) for row in parts) >= 12419
    assert all(int(row["epoch"]) > 0 for row in parts)
    assert [int(row["point"]) for row in parts] == sorted({int(row["point"]) for row in parts})
    return {"result_prefixes": parts, "descriptor_prefix": descriptor, "guest_prefix": cut,
            "guarded_output": proof, "writable_runs": writable}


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
    settings = {"PROBE_FOCUSED_WRITER_PREFIX": "1", "PROBE_FOCUSED_WRITER_CANCEL": str(int(mode == "canceled")), "WRITER_PREFIX_TRACE": "1",
                "MEMORY": "mirror", "FIX_ZERO": "1", "FIX_C0": "1", "VK_VALIDATION": "1",
                "REPLAY_ASYNC": "0", "REPLAY_PIPE": "0", "REPLAY_WORKERS": "0", "SUBMIT_BATCH": "1",
                "WB_SPLIT": "0", "SPLIT_DRAWS": "0", "GATE_WAIT_MS": "0", "RESOURCE_PREP": "1",
                "PIPE_PREBUILD": "0", "PIPE_SYNC": "1", "VK_RECORDER": "0",
                "DLAA": "0", "FSR4": "0", "FRAMEGEN": "off", "FULLSCREEN": "0", "INPUT": "none",
                "BACKGROUND_WINDOW": "1",
                "SHADER_CACHE": str(out / "shader-cache")}
    env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}
    env.update({f"NX2NAVI_{name}": value for name, value in settings.items()})
    sys.path[:0] = [str(BUILD.parent / "tools/protected_harness"), str(PROJECT / "tools")]
    import run_game
    from isolated_desktop import launch
    from protected_launch import MIB, require_start_commit, wait_with_commit_guard

    run_game.GPU_LOCK = PROJECT / "build/.gpu-run.lock"
    lease = run_game.take_gpu_lock(out)
    log = out / "probe.log"
    try:
        # Prior identical mixed report fixture reported a 537 MiB process at device init.
        private_work_mib, reserve = 1024, 1024
        commit = {"before_launch_mib": require_start_commit(private_work_mib + reserve, reserve_mib=reserve)}
        argv = [str(executable), "--profile", str(profile), "--probe-vkexec"]
        with log.open("w", encoding="utf8") as stream, launch(argv, cwd=out, stdout=stream,
                           stderr=subprocess.STDOUT, env=env, commit_limit_bytes=private_work_mib * MIB) as process:
            code = wait_with_commit_guard(process, 55, commit, reserve_mib=reserve, poll_seconds=0.05)
            desktop = process.test_desktop
    finally:
        run_game.release_gpu_lock(lease)
    check_hash(executable, proof["sha256"])
    body = log.read_text(encoding="utf8", errors="replace")
    if code:
        raise SystemExit(f"Real Vulkan replay fixture failed ({code}). See {log}")
    evidence = analyze(body, mode)
    receipt = {"driver": proof["sha256"], "candidate": proof["pinned_candidate_sha256"],
               "log_sha256": digest(log), "settings": settings, "evidence": evidence,
               "test_desktop": desktop, "commit_headroom": commit}
    (out / "native-evidence.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf8")
    print(mode, evidence, flush=True)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("driver", type=Path)
    parser.add_argument("mode", choices=["continued", "canceled"])
    args = parser.parse_args()
    run(args.driver.resolve(strict=True), args.mode)


