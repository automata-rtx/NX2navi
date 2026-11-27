"""Verify already captured native results before releasing the source-identical normal build."""
import ast
from hashlib import file_digest, sha256
import json
from pathlib import Path
import runpy
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
DRIVER = HERE / "driver-r2"
STAGE = HERE.parent
DRIVER_SHA = "3a27442e3d4ca6b8fe96d114ac4c4f95109bb3cbe31c9b173f87159a723d3dff"
RUNS = {"bound": "run-checked-bound", "overlap": "run-checked-overlap", "remap": "run-validated-remap"}
# The retained probe glue supplies queue cancellation, exact buffer-fill receipts and disabled-by-default
# controls from older tests. The two private include edits only change the logging cadence.
PROBE_CONTROLS = {
    "runtime/vk_texture.c": "29507e04f156c68283be9f230441ddf7d6ecc1b26e4b751ef8a3e9dbce868776",
    "runtime/vk_memory.c": "212bd694ec1ccba493b47b38f2aceae4dfac17c531e0a093626562b75e51ec20",
    "runtime/vk_native_image_plane_memory.inc": "ba216dc81a7b4335838d993c1b85f87ac699f1781e47a2b6ef2aadb599316956",
    "runtime/vk_texture_uses.h": "db6504159cdeca6d4102aeee44fbe64bbacc675ef1af6d163e5903d87ee49380",
    "runtime/vk_exec_xfer.c": "fd7357c9c5a8a087c1680f7c2eb4aeae9ffb2ae36e0de6d461d1cba2bb7ced80",
    "runtime/vk_exec.c": "4312ad5f5ad0db8e05a7276b5cb3e41a4a552a241049731b8bed9b648b062976",
}


def sha(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def require(value, message):
    if not value:
        raise ValueError(message)


def main():
    scope = runpy.run_path(str(HERE / "run.py"))
    source = ast.parse(scope["REFERENCE"].read_bytes())
    parser, = [n for n in source.body if isinstance(n, ast.FunctionDef) and n.name == "rows"]
    env = {}
    exec(compile(ast.Module(body=[parser], type_ignores=[]), str(scope["REFERENCE"]), "exec"), env)
    rows = env["rows"]
    proof = read(DRIVER / "verified-build.json")
    require(sha(DRIVER / "ocarina.exe") == proof["sha256"] == DRIVER_SHA, "Wrong placed-image probe executable")
    archive = DRIVER / "probe-sources.zip"
    require(sha(archive) == proof["source_archive_sha256"], "Wrong placed-image probe source archive")
    composition = STAGE / "provisional-content-75b7499a/composed.json"
    effective = read(composition)["output_sha256"]
    with ZipFile(archive) as bundle:
        require(bundle.testzip() is None, "Private source archive corrupt")
        require(set(PROBE_CONTROLS) <= set(effective), "Probe control inventory changed")
        for name, digest in {**effective, **PROBE_CONTROLS}.items():
            require(sha256(bundle.read(name)).hexdigest() == digest, f"Production source changed beyond expected probe controls: {name}")
    reports = {}
    for mode, directory in RUNS.items():
        location = DRIVER / directory
        receipt = read(location / "run.json")
        log = location / "probe.log"
        require(receipt["verified_driver"] == DRIVER_SHA and receipt["exit_code"] == 0 and
                sha(log) == receipt["log_sha256"], f"Native {mode} outcome or provenance changed")
        reports[mode] = {"receipt_sha256": sha(location / "run.json"), "log_sha256": sha(log),
            "initial_verifier_passed": receipt["passed"], "validated": scope["verify"](
                log.read_text(encoding="utf-8", errors="replace").splitlines(), rows, require, mode)}
    output = {"passed": True, "verified_driver": DRIVER_SHA, "driver_archive_sha256": sha(archive),
              "actual_parent": proof["pinned_candidate_sha256"], "placed_production_sha256": effective,
              "placed_composition_sha256": sha(composition), "probe_control_sha256": PROBE_CONTROLS, "runs": reports}
    gate = HERE / "native-gate.json"
    gate.write_text(json.dumps(output, indent=2) + "\n", encoding="utf-8")
    print(f"Verified {len(reports)} actual Vulkan placement modes, {sha(gate)}")


if __name__ == "__main__":
    main()
