"""Freeze the already verified placed/native continuation and its accepted scene parent for one normal link."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
CHECK = runpy.run_path(str(HERE / "check_source.py"))


def freeze(path, data):
    path.parent.mkdir(exist_ok=True, parents=True)
    if path.exists() and path.read_bytes() != data:
        raise ValueError(f"Frozen native placement input changed: {path}")
    path.write_bytes(data)


def main(source, gate):
    assert source.parent == HERE and gate.is_relative_to(HERE / "focused-native")
    read, sha = CHECK["read"], CHECK["sha"]
    manifest = source / "composition-manifest.json"
    composition, verified = read(manifest), read(gate)
    assert verified["passed"] and verified["production_composition_sha256"] == sha(manifest)
    assert set(verified["cases"]) == {"bound", "overlap", "remap", "draw", "waited", "opaque"}
    parent = CHECK["PINS"]["PARENTS"]["scene-parts"]
    assert composition["parent_exe_sha256"] == parent == verified["parent"]
    names = sorted(composition["files"])
    assert all(name.startswith("runtime/") for name in names)
    outputs = {name: composition["files"][name]["sha256"] for name in names}
    key = sha256(json.dumps(outputs, sort_keys=True).encode()).hexdigest()[:16]
    staging = HERE / "integrated-inputs" / key
    for name in names:
        raw = (source / name).read_bytes()
        assert sha256(raw).hexdigest() == outputs[name]
        freeze(staging / "lane" / name, raw)
    for name, proof in {"lane.json": {"files": names, "layout_changes": False},
                        "composition.json": {"parent_exe_sha256": parent,
                        "native_gate_sha256": sha(gate), "production_composition_sha256": sha(manifest),
                        "effective_lane_sha256": outputs, "recompiled_units": sorted(CHECK["UNITS"])}}.items():
        freeze(staging / name, (json.dumps(proof, indent=2) + "\n").encode())
    recipe = (HERE.parent / "resource-core-hybrid-12f/build_candidate.py").read_text(encoding="utf-8")
    a, b = recipe.index("NATIVE_UNITS = "), recipe.index("\nOPTIONAL_UNITS = ")
    recipe = recipe[:a] + "NATIVE_UNITS = {" + ", ".join(json.dumps(x) for x in CHECK["UNITS"]) + "}" + recipe[b:]
    marker = "NATIVE_PRIVATE = {"
    assert recipe.count(marker) == 1
    recipe = recipe.replace(marker, marker + "\n    " + ", ".join(json.dumps(n) for n in names if not n.endswith(".c")) + ",")
    recipe = recipe.replace("prefix-retired named texture table baseline", "placed image native-order baseline")
    freeze(HERE / "build_candidate.py", recipe.encode())
    print(staging)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("gate", type=Path)
    args = parser.parse_args()
    main(args.source.resolve(strict=True), args.gate.resolve(strict=True))
