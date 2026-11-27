"""Run the save-free exact native mesh comparison during an exclusive lease."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
ROOT = BUILD.parents[2]


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def fields(row):
    return dict(part.split("=", 1) for part in row.split() if "=" in part)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("--stock", action="store_true")
    parser.add_argument("--reference-settings", action="store_true")
    args = parser.parse_args()
    out = args.fixture.resolve(strict=True)
    proof = json.loads((out / "verified-probe.json").read_bytes())
    exe = out / "ocarina.exe"
    assert digest(exe) == proof["executable"]
    stage_path = BUILD / "resource-core-hybrid-03/gameplay/resource-path-game-stage.json"
    stage = json.loads(stage_path.read_bytes())
    for name, pin in stage["file_sha256"].items():
        if not re.fullmatch(r"sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll", name):
            continue
        path = Path(stage["stage"]) / name
        assert digest(path) == pin
        shutil.copy2(path, out / name)
        assert digest(out / name) == pin
    suffix = ("-stock" if args.stock else "") + ("-reference" if args.reference_settings else "")
    profile = out / f"profile{suffix}"
    profile.mkdir(exist_ok=True)
    settings = {"PROBE_MESH_ARGUMENT": "1", "MESH_ARG_TRACE": "1", "MESH_AHEAD": "1", "MEMORY": "mirror",
                "REPLAY_ASYNC": "0", "REPLAY_PIPE": "0", "REPLAY_WORKERS": "0", "FEEDBACK": "0", "DLAA": "0",
                "FRAMEGEN": "off", "FSR4": "0", "VK_VALIDATION": "1", "MESH_FB": "0", "FULLSCREEN": "0",
                "VK_RECORDER": "0", "SUBMIT_BATCH": "1", "WB_SPLIT": "0", "PIPE_PREBUILD": "0", "PIPE_SYNC": "1",
                "SHADER_CACHE": str(out / "shader-cache")}
    if args.stock:
        settings.update(PROBE_MESH_ARGUMENT="0", SHADER_CACHE=str(out / "shader-cache-stock"))
    if args.reference_settings:
        settings.update(MEMORY="import", UBO_SNAPSHOT="0", SHADER_CACHE=str(out / f"shader-cache{suffix}"))
    env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}
    env.update({f"NX2NAVI_{name}": value for name, value in settings.items()})
    sys.path.insert(0, str(ROOT / "tools"))
    import run_game
    run_game.GPU_LOCK = ROOT / "build/.gpu-run.lock"
    lock = run_game.take_gpu_lock(out)
    log = out / f"probe{suffix}.log"
    assert not log.exists(), "Use a distinct output leaf for each native attempt"
    try:
        command = [str(exe), "--profile", str(profile), "--probe-meshfb"]
        with log.open("w", encoding="utf-8") as stream:
            result = subprocess.run(command, cwd=out, env=env, stdout=stream, stderr=subprocess.STDOUT, timeout=60)
    finally:
        run_game.release_gpu_lock(lock)
    stdout = log.read_text(encoding="utf-8", errors="replace").splitlines()
    public = [row for row in stdout if "focused-mesh-argument:" in row or "mesh-argument issued" in row or
              "FAILED" in row or (args.stock and "probe-meshfb:" in row)]
    actual = [fields(row) for row in public if "mesh-argument issued" in row]
    scenes = {scene: [row for row in actual if row["scene"] == scene] for scene in {row["scene"] for row in actual}}
    expected = ["at-cut", "ahead", "at-cut"]
    kept = [group for group in scenes.values() if [row["mode"] for row in group] == expected]
    passed = result.returncode == 0 and (any("probe-meshfb: passed" in row for row in public) if args.stock else
             bool(kept) and any("focused-mesh-argument: passed pixels=" in row for row in public))
    receipt = {"exe": proof["executable"], "parent": proof["parent"], "exit_code": result.returncode, "settings": settings,
               "passed": passed, "log_sha256": digest(log), "released_parts": kept, "receipts": public}
    (out / f"run{suffix}.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    print(*public, sep="\n")
    assert passed, f"Native draw, exact ordered argument modes, or guard pixels failed, see {log}"


if __name__ == "__main__":
    main()
