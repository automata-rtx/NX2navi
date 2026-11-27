
"""Run the isolated held-image native witness under the shared GPU lock."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from stage import BUILD, FOCUS, PROJECT, build


def run():
    label = sys.argv[1] if len(sys.argv) >= 2 else "candidate"
    build.require(re.fullmatch(r"[a-z0-9][a-z0-9-]*", label), "Invalid fixture label")
    OUT = FOCUS / label
    proof = build.read_json(OUT / "verified-probe.json")
    exe = OUT / "ocarina.exe"
    build.check_hash(exe, proof["exe_sha256"])
    stage = build.read_json(BUILD / "resource-core-hybrid-03/gameplay/resource-path-game-stage.json")
    sys.path.insert(0, str(PROJECT / "tools"))
    import run_game
    run_game.GPU_LOCK = PROJECT / "build/.gpu-run.lock"

    label = sys.argv[2] if len(sys.argv) >= 3 else "first"
    build.require(re.fullmatch(r"[a-z0-9][a-z0-9-]*", label), "Invalid run label")
    out = OUT / ("run-" + label)
    out.mkdir()
    private = out / exe.name
    shutil.copy2(exe, private)
    build.check_hash(private, proof["exe_sha256"])
    for name, digest in stage["file_sha256"].items():
        if re.fullmatch(r"sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll",
                        name, flags=re.IGNORECASE):
            source = Path(stage["stage"]) / name
            build.check_hash(source, digest)
            shutil.copy2(source, out / name)
            build.check_hash(out / name, digest)

    settings = {"MEMORY": "mirror", "FIX_ZERO": "1", "IMAGE_PRODUCER_TRACE": "1",
                "VK_VALIDATION": "1", "REPLAY_ASYNC": "0", "REPLAY_PIPE": "0", "UBO_SNAPSHOT": "1",
                "DLAA": "0", "FRAMEGEN": "off", "FSR4": "0", "FULLSCREEN": "0", "INPUT": "none",
                "RESOURCE_PREP": "0", "PIPE_PREBUILD": "0", "PIPE_SYNC": "1", "NATIVE_CUSTODY_LOG": "1", "VK_RECORDER": "0", "WB_SPLIT": "0", "SUBMIT_BATCH": "1", "BARRIER_GAME": "0"}
    accepted = []
    lock = run_game.take_gpu_lock(out)
    try:
        modes = [("1", "ordered"), ("3", "cancel"), ("4", "retire")]
        if len(sys.argv) == 4:
            modes = [pair for pair in modes if pair[1] == sys.argv[3]]
            build.require(len(modes) == 1, "Unknown custody case")
        for mode, scope in modes:
            settings.update(PROBE_CUSTODY=mode, SHADER_CACHE=str(out / ("shader-cache-" + scope)))
            env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}
            env.update({f"NX2NAVI_{key}": value for key, value in settings.items()})
            profile = out / ("profile-" + scope)
            profile.mkdir()
            args = [str(private), "--profile", str(profile), "--probe-vkexec"]
            path = out / (scope + ".log")
            with path.open("w", encoding="utf-8") as log:
                process = subprocess.run(args, cwd=out, env=env, stdout=log, stderr=subprocess.STDOUT, timeout=55)
            body = path.read_text(encoding="utf-8", errors="replace")
            receipts = [line for line in body.splitlines() if line.startswith(
                ("held-rgba8:", "probe-vkexec:")) or "native-custody" in line]
            passed = (process.returncode == 0 and any(f"mode={scope} passed" in line for line in receipts))
            build.write_json(out / (scope + ".json"), {"executable": proof["exe_sha256"],
                "parent": proof["parent_exe_sha256"], "mode": scope, "settings": settings,
                "args": args, "exit_code": process.returncode, "passed": passed, "receipts": receipts,
                "log_sha256": build.file_hash(path),
                "validation_layer_unavailable": "VK_LAYER_KHRONOS_validation is not installed" in body})
            print(*receipts, sep="\n", flush=True)
            accepted.append(passed)
    finally:
        run_game.release_gpu_lock(lock)
    build.check_hash(exe, proof["exe_sha256"])
    build.check_hash(private, proof["exe_sha256"])
    build.require(all(accepted), f"Native held-image witness failed; see {out}")


if __name__ == "__main__":
    run()


