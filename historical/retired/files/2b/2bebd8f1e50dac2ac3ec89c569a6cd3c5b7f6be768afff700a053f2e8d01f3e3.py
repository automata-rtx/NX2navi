"""Rebase the tested physical writer and placed receiver together onto the latest normal source."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
from runpy import run_path
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
BUILD = HERE.parent


def digest(body):
    return sha256(body).hexdigest()


def verified(root):
    receipt = json.loads((root / "verified-build.json").read_bytes())
    inputs = (root / "input-manifest.json").read_bytes()
    archive = root / "source-overlay.zip"
    assert digest(inputs) == receipt["input_manifest_sha256"] and digest(archive.read_bytes()) == receipt["archive_sha256"]
    return receipt, json.loads(inputs)["effective_source_inputs"], archive


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--parent", choices=("resident", "residual"), required=True)
    parser.add_argument("--freeze", action="store_true")
    args = parser.parse_args()
    wrapper = run_path(str(BUILD / "resource-core-native-fixtures/finite_gpa_on_frontier.py"))
    ancestor, base, base_archive = verified(wrapper["SEGMENTS_PARENT"])
    assert ancestor["sha256"] == wrapper["SEGMENTS_SHA"]
    gate_path = BUILD / "resource-core-hybrid-native-writer-set/focused-native/driver-271a-exact/native-gate.json"
    gate = json.loads(gate_path.read_bytes())
    joint, joint_hashes, joint_archive = verified(BUILD / "resource-core-hybrid-native-writer-set-on-physical")
    assert gate["passed"] and len(gate["cases"]) == 13 and gate["parent"] == joint["sha256"]
    assert joint["parent_exe_sha256"] == wrapper["PHYSICAL_SHA"]
    prefix = args.parent.upper()
    parent, current, archive = verified(wrapper[prefix + "_PARENT"])
    assert parent["sha256"] == wrapper[prefix + "_SHA"]
    changes = {name for name, sha in joint_hashes.items() if base.get(name) != sha}
    draw = "runtime/vk_exec_draw.c"
    assert {name for name in changes if current.get(name) != base.get(name)} == {draw}
    volume = run_path(str(BUILD / "resource-core-hybrid-volume-witness/compose.py"))["compose"]
    residual = run_path(str(BUILD / "resource-core-hybrid-admission-residual/compose.py"))["pool_marks"]
    transforms = [volume, residual] if args.parent == "residual" else [volume]

    def overlay_draw(data):
        text = data.decode()
        for transform in transforms:
            text = transform(text)
        return text.encode()

    (args.output / "runtime").mkdir(parents=True, exist_ok=True)
    files = {}
    with ZipFile(joint_archive) as checked, ZipFile(base_archive) as ancestor_source, ZipFile(archive) as parent_source:
        assert overlay_draw(ancestor_source.read(draw)) == parent_source.read(draw)
        for name in sorted(changes):
            data = checked.read(name)
            assert digest(data) == joint_hashes[name]
            if name == draw:
                data = overlay_draw(data)
            files[name] = {"parent": current.get(name), "candidate": digest(data), "tested": joint_hashes[name]}
            (args.output / name).write_bytes(data)
    changed = {Path(name).name for name in files if name.endswith(".c")}
    units = changed | {"vk_backend.c", "vk_gpa.c", "vk_sync.c", "vk_texture.c", "vk_usnap.c"}
    manifest = args.output / "composition-manifest.json"
    manifest.write_text(json.dumps({
        "parent_exe_sha256": parent["sha256"], "native_tested_exe_sha256": joint["sha256"],
        "native_gate_sha256": digest(gate_path.read_bytes()), "rebuild_units": sorted(units), "files": files,
    }, indent=2) + "\n", encoding="utf8")
    print(manifest, digest(manifest.read_bytes()))
    if args.freeze:
        out = BUILD / ("resource-core-hybrid-native-writer-set-on-" + args.parent)
        wrapper["stage"](manifest, out, "", changed, units, set(files) - {"runtime/" + f for f in changed},
                         parent["sha256"])


if __name__ == "__main__":
    main()
