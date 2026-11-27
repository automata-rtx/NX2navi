"""Compose the driver-proven pool placements directly on the exact accepted 60e checkpoint."""
from hashlib import file_digest, sha256
import json
from pathlib import Path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / "resource-core-hybrid-budget-on-device"
TRANSFER = HERE.parent / "resource-core-hybrid-transfer-resolved"
PLACED = HERE.parent / "resource-core-hybrid-placed"
BASE = "60e58dbbf16e7ca52022b628bfac5e01dc862aca375b563f18399ffc38b3ddb1"
PRIOR = "75b7499aa1a56d1d5527583567550f23eef403ddbe99532a9d16021c2b6f55b4"
GATE = "ffcfa0b0498e2b5a5e1b9189b6b4ac0a6fcab5a85091446830c646302ea2ba78"
UNITS = {"resource_core_registry.c", "vk_exec.c", "vk_exec_draw.c", "vk_exec_xfer.c", "vk_memory.c", "vk_texture.c"}


def sha(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def raw_sha(data):
    return sha256(data).hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def frozen(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists() and path.read_bytes() != data:
        raise ValueError(f"Placed build source drifted: {path}")
    path.write_bytes(data)


def main():
    pa, ta = [read(root / "verified-build.json") for root in (PARENT, TRANSFER)]
    assert pa["sha256"] == BASE and ta["sha256"] == PRIOR and ta["parent_exe_sha256"] == BASE
    for leaf, receipt in ((PARENT, pa), (TRANSFER, ta)):
        assert sha(leaf / "input-manifest.json") == receipt["input_manifest_sha256"]
        assert sha(leaf / "source-overlay.zip") == receipt["archive_sha256"]
    base, transfer = [read(root / "input-manifest.json") for root in (PARENT, TRANSFER)]
    gate_path = PLACED / "focused-native/native-gate.json"
    assert sha(gate_path) == GATE
    gate = read(gate_path)
    assert gate["passed"] is True and gate["actual_parent"] == PRIOR and set(gate["runs"]) == {"bound", "overlap", "remap"}
    checked = PLACED / "provisional-content-75b7499a"
    assert sha(checked / "composed.json") == gate["placed_composition_sha256"]
    with ZipFile(TRANSFER / "source-overlay.zip") as archive:
        files = {name: archive.read(name) for name in transfer["lane_inputs"]}
    assert {name: raw_sha(raw) for name, raw in files.items()} == transfer["lane_inputs"]
    for name, expected in gate["placed_production_sha256"].items():
        data = (checked / "lane" / name).read_bytes()
        assert raw_sha(data) == expected
        files[name] = data
    source = base["effective_source_inputs"]
    files = {name: raw for name, raw in files.items() if raw_sha(raw) != source.get(name)}
    outputs = {name: raw_sha(raw) for name, raw in sorted(files.items())}
    assert {**source, **outputs} == {**transfer["effective_source_inputs"], **gate["placed_production_sha256"]}
    assert {Path(name).name for name in files if name.endswith(".c")} <= UNITS
    key = raw_sha(json.dumps(outputs, sort_keys=True).encode())[:16]
    root = HERE / "integrated-inputs" / key
    for name, raw in files.items():
        frozen(root / "lane" / name, raw)
    for name, data in {"lane.json": {"files": sorted(outputs), "layout_changes": False},
                       "composition.json": {"parent_exe_sha256": BASE, "resolved_transfer_diagnostic": PRIOR,
                       "native_driver_sha256": gate["verified_driver"], "native_gate_sha256": GATE,
                       "effective_lane_sha256": outputs, "planned_units": sorted(UNITS)}}.items():
        frozen(root / name, (json.dumps(data, indent=2) + "\n").encode())
    recipe = (TRANSFER / "build_candidate.py").read_text(encoding="utf-8")
    anchor = 'NATIVE_UNITS = {"vk_exec_xfer.c", "vk_memory.c", "vk_texture.c"}'
    assert recipe.count(anchor) == 1
    recipe = recipe.replace(anchor, "NATIVE_UNITS = {" + ", ".join(json.dumps(x) for x in sorted(UNITS)) + "}")
    recipe = recipe.replace('Build original recorded buffer bindings and index uses on the accepted sampler publication checkpoint.',
                            'Build physical pool image sources and direct texture transfers on the accepted budget checkpoint.')
    recipe = recipe.replace('retained direct texture-transfer baseline', 'pool image placement and texture-transfer baseline')
    (HERE / "build_candidate.py").write_text(recipe, encoding="utf-8", newline="\n")
    print(root)


if __name__ == "__main__":
    main()
