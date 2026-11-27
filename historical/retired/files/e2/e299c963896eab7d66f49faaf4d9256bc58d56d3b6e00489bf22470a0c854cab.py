"""Verify the isolated ordinary fea build on the driver, then compact its disposable objects."""
from argparse import ArgumentParser
from hashlib import file_digest
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import stat
import subprocess
import sys

HERE = Path(__file__).resolve().parent
WORKTREE = HERE.parents[1]
PROJECT = WORKTREE.parents[1]
KIT = HERE / "kit-fea898a1-cached-lift"
INSTALL = Path("F:/Games/2X2Navi")
DESTINATION = Path("F:/Games/build/resource-core-normal-fea898a1")
CACHE = DESTINATION / "build-cache"
DRIVER = DESTINATION / "normal-runtime-check"
RUNTIME_CHECK = DRIVER / "verified-normal-runtime.json"
PYTHON_COMPILER = HERE / "materialize.py"
GAMEPLAY = WORKTREE / "build/resource-core-hybrid-normal-fea/gameplay"
ROUTE_PINS = {
    "visual-review.json": "521cacf93a845c2f5e2a21e9ca7740f974aca2594d440a9f4aa0e2ca8d8445da",
    "route-evidence.json": "b910769c70e73492ecbb4eaa11f08d8eb45e2d1ed0e44850307fc0e3774cfc22",
    "readiness.json": "a144b6a8747f0db883c97af05c8056b4d381b63f2a390738733bdcf8acf8e81c",
}


def require(ok, message):
    if not ok:
        raise ValueError(message)


def read(file):
    return json.loads(file.read_bytes())


def sha(file):
    with file.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def checked(file, directory):
    path = file.resolve(strict=True)
    require(path == file and path.is_relative_to(directory) and path.is_file(),
            "Unexpected escaped or missing private file")
    info = path.lstat()
    require(stat.S_ISREG(info.st_mode) and not (getattr(info, "st_file_attributes", 0) & 0x400),
            "Unexpected private object or reparse point")
    return info


def build_receipt():
    manifest = read(CACHE / "normal-build.json")
    require(manifest["source_receipt"] == sha(KIT / "build/source-kit.json") and
            manifest["sha256"] == sha(DESTINATION / "ocarina.exe") and
            manifest["log_sha256"] == sha(CACHE / "normal-build.log") and
            manifest["preflight_steps"] == ["compile"], "Ordinary build and pinned kit do not match")
    return manifest


def smoke():
    build = build_receipt()
    DRIVER.mkdir(exist_ok=False)
    profile = DRIVER / "profile"
    profile.mkdir()
    root_tools = PROJECT / "tools"
    sys.path.insert(0, str(root_tools))
    import run_game
    run_game.GPU_LOCK = PROJECT / "build/.gpu-run.lock"
    exe = DESTINATION / "ocarina.exe"
    log = DRIVER / "probe.log"
    settings = {"VK_VALIDATION": "1", "MEMORY": "mirror", "VK_RECORDER": "0",
                "PIPE_PREBUILD": "0", "PIPE_SYNC": "1", "REPLAY_ASYNC": "0",
                "REPLAY_WORKERS": "0", "REPLAY_PIPE": "0", "DLAA": "0", "FSR4": "0",
                "FRAMEGEN": "off", "FULLSCREEN": "0", "INPUT": "none",
                "SHADER_CACHE": str(DRIVER / "shader-cache")}
    environment = {k: v for k, v in os.environ.items() if not k.startswith("NX2NAVI_")}
    environment.update({f"NX2NAVI_{k}": v for k, v in settings.items()})
    args = [str(exe), "--profile", str(profile), "--probe-vkexec"]
    lease = run_game.take_gpu_lock(DRIVER)
    try:
        with log.open("w", encoding="utf-8") as stream:
            result = subprocess.run(args, cwd=DRIVER, env=environment, stdout=stream, stderr=subprocess.STDOUT, timeout=90)
    finally:
        run_game.release_gpu_lock(lease)
    output = log.read_text(encoding="utf-8", errors="replace")
    passed = set(re.findall(r"probe-vkexec: ([\w ]+?) part(?:s)? passed", output))
    expected = {"sync", "clear", "draw", "xfer", "indirect", "nvnx", "c0 and zero", "mirror"}
    proof = {"exe_sha256": sha(exe), "source_receipt": build["source_receipt"], "build_receipt_sha256": sha(CACHE / "normal-build.json"),
             "argv": args, "settings": settings, "exit": result.returncode, "log_sha256": sha(log),
             "passed_parts": sorted(passed), "all_required_parts": expected <= passed,
             "validation_layer_unavailable": "VK_LAYER_KHRONOS_validation is not installed" in output}
    require(proof["exe_sha256"] == build["sha256"], "Ordinary executable changed during the native check")
    RUNTIME_CHECK.write_text(json.dumps(proof, indent=2) + "\n", encoding="utf-8")
    require(result.returncode == 0 and expected <= passed and "FAILED" not in output, "Ordinary build runtime proof failed")
    print(f"Verified ordinary build on real Vulkan ({len(passed)} passing parts).")


def compact():
    build = build_receipt()
    for name, digest in ROUTE_PINS.items():
        checked(GAMEPLAY / name, GAMEPLAY)
        require(sha(GAMEPLAY / name) == digest, "Ordinary protected-route proof changed")
    visual = read(GAMEPLAY / "visual-review.json")
    routes = read(GAMEPLAY / "route-evidence.json")
    require(visual["candidate_executable_sha256"] == build["sha256"] and visual["protected_state_unchanged"]
            and visual["playability_passed"], "Keep ordinary objects until both exact protected routes pass")
    for world in ("field", "kokiri"):
        route = routes[world]
        require(visual[world]["passed"] and visual[world]["exact_guest_wsi_pairs"] > 0
                and route["candidate_executable"] == build["sha256"]
                and all(route["checks"].values()) and all(route["ordinary_buffer_migration_checks"].values())
                and all(route["presentation_custody_checks"].values()), "Missing exact ordinary route evidence")
    comparison_path = DESTINATION / "normal-runtime-comparison-paired/comparison.json"
    comparison = read(comparison_path)
    require(comparison["ordinary_sha256"] == build["sha256"] and
            comparison["parent_sha256"] == visual["archived_executable_sha256"], "Comparison build IDs changed")
    archive = CACHE / "normal-object-closure.json"
    require(not archive.exists(), "Normal output was already compacted")
    command = CACHE / "link.rsp"
    names = command.read_text().splitlines()
    require(len(set(names)) == len(names) == build["linked_objects"], "Unexpected normal linked object inventory")
    scope = (CACHE / "obj").resolve(strict=True)
    require(scope == CACHE / "obj" and scope.is_relative_to(DESTINATION), "Unexpected private normal output path")
    disposable, records = [], {}
    for line in names:
        require(re.fullmatch(r'"[^"\r\n]+"', line), "Unexpected ordinary linker argument")
        file = Path(line[1:-1])
        info = checked(file, scope)
        records[file.relative_to(scope).as_posix()] = {"bytes": info.st_size, "sha256": sha(file), "links": info.st_nlink}
        if file.suffix in (".o", ".res", ".rco") and info.st_nlink == 1:
            disposable.append((file, info.st_size, records[file.relative_to(scope).as_posix()]["sha256"]))
    restore = runpy.run_path(str(PYTHON_COMPILER))["verify_links"]
    inputs = read(CACHE / "isolated-inputs.json")
    restore(INSTALL, DESTINATION, inputs)
    archive.write_text(json.dumps({"exe_sha256": build["sha256"], "link_rsp_sha256": sha(command),
        "objects": records, "reconstruction": "Use the verified source kit and original compile-only input proof"}, indent=2) + "\n",
        encoding="utf-8")
    start = shutil.disk_usage(DESTINATION).free
    for file, size, digest in disposable:
        info = checked(file, scope)
        require(info.st_nlink == 1 and info.st_size == size and sha(file) == digest,
                "A private normal-build object changed before compaction")
        file.unlink()
    end = shutil.disk_usage(DESTINATION).free
    restore(INSTALL, DESTINATION, inputs)
    require(build_receipt()["sha256"] == visual["candidate_executable_sha256"], "Verified ordinary binary changed during compaction")
    result = {"removed_files": len(disposable), "logical_bytes": sum(item[1] for item in disposable),
              "free_delta_bytes": end - start, "exe_sha256": build["sha256"], "immutable_inputs_preserved": len(inputs["immutable_input_links"]),
              "object_closure_sha256": sha(archive), "protected_route_sha256": ROUTE_PINS,
              "paired_stock_probe_sha256": sha(comparison_path)}
    (CACHE / "normal-compaction.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(result))


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("runtime", "compact"))
    args = parser.parse_args()
    require(DESTINATION.resolve(strict=True) == DESTINATION, "Unexpected normal proof destination")
    (smoke if args.mode == "runtime" else compact)()
