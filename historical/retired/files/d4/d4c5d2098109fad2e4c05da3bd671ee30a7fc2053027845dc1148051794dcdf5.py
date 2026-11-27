"""Prepare a normal source-only wrapper for one proven native functional graft."""

import argparse
from hashlib import sha256
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent
BUILD = HERE.parent.resolve(strict=True)


def write(path, data):
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


def stage(leaf, assembly, native_gate):
    if leaf not in {"budget", "device-buffer"}:
        raise ValueError("Expected one concrete functional packet")
    root = BUILD / ("resource-core-hybrid-" + leaf)
    parent = BUILD / "resource-core-hybrid-11c"
    proof = json.loads((parent / "verified-build.json").read_bytes())
    fixture = json.loads((native_gate.parent.parent / "verified-build.json").read_bytes()) if native_gate.name == "run.json" else (
        json.loads((native_gate.parent / "verified-build.json").read_bytes()))
    if fixture["pinned_candidate_sha256"] != proof["sha256"]:
        raise ValueError("Focused driver uses a different provisional parent")
    source = (BUILD / "resource-core-hybrid-11d/build_candidate.py").read_text(encoding="utf-8")
    syntax = json.loads((root / "syntax" / proof["sha256"][:12] / "provisional-build-manifest.json").read_bytes())
    assembly_receipt = (assembly / "composed.json").read_bytes()
    graft = json.loads(assembly_receipt)
    if (syntax["parent"] != proof["sha256"] or syntax["source_overlay"] != graft or fixture["functional_graft"] != graft or
            fixture["functional_graft_sha256"] != sha256(assembly_receipt).hexdigest()):
        raise ValueError("Production and fixture do not carry the same pinned source delta")
    scope = source.index("NATIVE_UNITS =")
    stop = source.index("\nOPTIONAL_UNITS", scope)
    units = ", ".join(json.dumps(unit) for unit in sorted(syntax["planned_units"]))
    source = source[:scope] + "NATIVE_UNITS = {" + units + "}" + source[stop:]
    hashes = graft["output_sha256"]
    key = sha256(json.dumps(hashes, sort_keys=True).encode()).hexdigest()[:16]
    dest = root / "integrated-inputs" / key
    dest.mkdir(parents=True, exist_ok=True)
    for name, digest in hashes.items():
        input_file = assembly / "lane" / name
        data = input_file.read_bytes()
        if sha256(data).hexdigest() != digest:
            raise ValueError(f"Functional source changed: {input_file}")
        target = dest / "lane" / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
    write(dest / "lane.json", {"files": sorted(hashes), "layout_changes": False})
    write(dest / "composition.json", {
        "checkpoint_status": "provisional normal source-only",
        "parent_sha256": proof["sha256"],
        "focused_driver_sha256": fixture["sha256"],
        "hardware_receipt_sha256": sha256(native_gate.read_bytes()).hexdigest(),
        "effective_lane_sha256": hashes,
    })
    (root / "build_candidate.py").write_text(source, encoding="utf-8", newline="\n")
    print(dest)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("leaf", choices=("device-buffer", "budget"))
    parser.add_argument("assembly", type=Path)
    parser.add_argument("native_gate", type=Path)
    args = parser.parse_args()
    stage(args.leaf, args.assembly.resolve(strict=True), args.native_gate.resolve(strict=True))

