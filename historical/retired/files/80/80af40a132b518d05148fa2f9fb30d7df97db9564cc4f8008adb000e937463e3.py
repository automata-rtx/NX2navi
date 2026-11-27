"""Compare the exact ordinary and archived fea executables against one pinned data/DLL setup."""
from pathlib import Path
from hashlib import file_digest
import json
import os
import re
import subprocess
import shutil
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from normal_runtime import DESTINATION, KIT, PROJECT, WORKTREE, build_receipt

REFERENCE = WORKTREE / "build/resource-core-hybrid-present/ocarina.exe"
EXPECTED_REFERENCE = "fea898a1bd75b309bdcaa2f6bbb171887742afc9c2bf2be27004150489d50db7"
OUT = DESTINATION / "normal-runtime-comparison-paired"


def sha(path):
    with path.open("rb") as raw:
        return file_digest(raw, "sha256").hexdigest()


def main():
    compiled = DESTINATION / "ocarina.exe"
    receipt = build_receipt()
    assert sha(REFERENCE) == EXPECTED_REFERENCE and sha(compiled) == receipt["sha256"]
    sys.path.insert(0, str(PROJECT / "tools"))
    import run_game
    run_game.GPU_LOCK = PROJECT / "build/.gpu-run.lock"
    OUT.mkdir(exist_ok=False)
    index = DESTINATION / "romfs-index.bin"
    index_sha = sha(index)
    reference_local = DESTINATION / "ocarina-archived-fea.exe"
    assert not reference_local.exists() and reference_local.parent.resolve(strict=True) == DESTINATION
    shutil.copyfile(REFERENCE, reference_local)
    assert sha(reference_local) == EXPECTED_REFERENCE
    cases = [
        ("same-stock-mirror", "--probe-vkexec", {"MEMORY": "mirror"}),
        ("transfer-stock-ordered", "--probe-vkexec", {"MEMORY": "import", "FIX_ZERO": "1", "WB_SPLIT": "0", "SUBMIT_BATCH": "1"}),
    ]
    fixed = {"VK_VALIDATION": "1", "VK_RECORDER": "0", "PIPE_PREBUILD": "0", "PIPE_SYNC": "1", "REPLAY_ASYNC": "0",
             "REPLAY_WORKERS": "0", "REPLAY_PIPE": "0", "DLAA": "0", "FSR4": "0", "FRAMEGEN": "off",
             "FULLSCREEN": "0", "INPUT": "none"}
    dll = {file.name: sha(file) for file in DESTINATION.glob("*.dll")}
    lease = run_game.take_gpu_lock(OUT)
    try:
        runs = []
        for label, mode, overrides in cases:
            for variant, exe in (("archived", reference_local), ("ordinary", compiled)):
                directory = OUT / (label + "-" + variant)
                directory.mkdir()
                profile = directory / "profile"
                profile.mkdir()
                settings = fixed | overrides | {"SHADER_CACHE": str(directory / "shader-cache")}
                env = {k: v for k, v in os.environ.items() if not k.startswith("NX2NAVI_")}
                env["PATH"] = str(DESTINATION) + os.pathsep + env["PATH"]
                env.update({f"NX2NAVI_{k}": v for k, v in settings.items()})
                cmd = [str(exe), "--profile", str(profile), "--exefs", str(DESTINATION / "exefs"),
                       "--romfs", str(DESTINATION / "romfs"), mode]
                log = directory / "probe.log"
                with log.open("w", encoding="utf-8") as stream:
                    run = subprocess.run(cmd, cwd=directory, env=env, stdout=stream, stderr=subprocess.STDOUT, timeout=75)
                output = log.read_text(encoding="utf-8", errors="replace")
                rows = [line for line in output.splitlines() if "version: 2NX2Navi" in line or "FAILED" in line or "FATAL:" in line or
                        line.startswith(("probe-vkexec:", "probe-nvn-tex:", "selftest:", "dispatch: "))]
                result = {"case": label, "variant": variant, "exe_sha256": sha(exe), "exit": run.returncode,
                          "argv": cmd, "settings": settings, "log_sha256": sha(log), "result_rows": rows,
                          "validation_layer_unavailable": "VK_LAYER_KHRONOS_validation is not installed" in output}
                runs.append(result)
                print(label, variant, run.returncode, rows[-2:], flush=True)
    finally:
        run_game.release_gpu_lock(lease)
        assert reference_local.resolve(strict=True) == reference_local and sha(reference_local) == EXPECTED_REFERENCE
        reference_local.unlink()
    assert sha(index) == index_sha
    assert sha(REFERENCE) == EXPECTED_REFERENCE and sha(compiled) == receipt["sha256"]
    assert all(sha(DESTINATION / name) == digest for name, digest in dll.items())
    result = {"parent_sha256": EXPECTED_REFERENCE, "ordinary_sha256": receipt["sha256"], "same_dll_search_root": str(DESTINATION),
              "dll_sha256": dll, "adjacent_romfs_index_sha256": index_sha, "normal_source_receipt": sha(KIT / "build/source-kit.json"), "runs": runs}
    (OUT / "comparison.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
