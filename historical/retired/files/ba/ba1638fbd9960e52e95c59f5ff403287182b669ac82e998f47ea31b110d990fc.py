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
    proof, = rows(body, "writer-prefix-fixture: passed ")
    assert proof["mode"] == mode
    assert int(proof["original_writes"]) == 12419
    assert 0 < int(proof["automatic_point"]) < int(proof["cut_point"])
    assert int(proof["last_pending"]) == 0
    assert int(proof["written_bytes"]) == (2048 if mode == "canceled" else 2052)
    assert int(proof["guard_bytes"]) == (6144 if mode == "canceled" else 6140)
    parts = [row for row in rows(body, "resource-core writer-prefix retired ") if row["scene"] == proof["scene"]]
    assert len(parts) >= 2
    assert sum(int(row["writers"]) for row in parts) >= 2 * 12417
    assert all(int(row["epoch"]) > 0 for row in parts)
    assert [int(row["point"]) for row in parts] == sorted({int(row["point"]) for row in parts})
    return {"true_graphics_prefixes":parts, "guarded_output":proof}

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
                "MEMORY": "mirror", "GPA_TWIN": "1", "FIX_ZERO": "1", "FIX_C0": "1", "VK_VALIDATION": "1",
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
                                    stdout=stream, stderr=subprocess.STDOUT, env=env, timeout=55)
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
    parser.add_argument("mode", choices=["continued", "canceled"])
    args = parser.parse_args()
    run(args.driver.resolve(strict=True), args.mode)


