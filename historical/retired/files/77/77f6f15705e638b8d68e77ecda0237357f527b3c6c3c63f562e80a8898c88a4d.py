"""Freeze the corrected original texture topology and 12c prefix source on the exact 60e release."""
from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
PREFIX = HERE.parent / "resource-core-hybrid-12c"
BASE = HERE.parent / "resource-core-hybrid-budget-on-device"
PREFIX_SHA = "87d5dca30b21d67cdfa0e66dd4a3f5c9d4ddaaa985609329e8853c6bb1ee286d"
BASE_SHA = "60e58dbbf16e7ca52022b628bfac5e01dc862aca375b563f18399ffc38b3ddb1"
PREFIX_INPUT = "0af2cd7301d343840315ac1026d7ba3571384d06aa43882ad31d02b6ea0dc7ff"
PREFIX_ZIP = "58c042482ec006b04d1552a375e85169906bfaa1a2b8f5ea16d8abfc76acf84b"
SOURCE_LEAF = "c074a83860f5e3b2"
REMAP_FILES = {"texture_pool_registration.h", "texture_table_draw.inc", "texture_table_mapping.h",
               "texture_table_members.inc", "texture_table_sample.inc", "texture_table_watch.h",
               "vk_memory.c", "vk_texture_table.h"}


def read(path):
    return json.loads(path.read_bytes())


def hashed(data):
    return sha256(data).hexdigest()


def pinned(path, expected):
    data = path.read_bytes()
    if hashed(data) != expected:
        raise ValueError(f"Texture table source drifted: {path}")
    return data


def freeze(path, data):
    path.parent.mkdir(exist_ok=True, parents=True)
    if path.exists() and path.read_bytes() != data:
        raise ValueError(f"Frozen texture table input changed: {path}")
    path.write_bytes(data)


def main():
    proof = read(PREFIX / "verified-build.json")
    manifest = json.loads(pinned(PREFIX / "input-manifest.json", PREFIX_INPUT))
    pinned(PREFIX / "source-overlay.zip", PREFIX_ZIP)
    assert proof["sha256"] == PREFIX_SHA and proof["parent_exe_sha256"] == BASE_SHA
    assert proof["input_manifest_sha256"] == PREFIX_INPUT and proof["archive_sha256"] == PREFIX_ZIP
    assert manifest["parent_exe_sha256"] == BASE_SHA and manifest["sha256"] == PREFIX_SHA
    base = read(BASE / "verified-build.json")
    assert base["sha256"] == BASE_SHA and base["input_manifest_sha256"] == manifest["parent_input_manifest_sha256"]
    source = PREFIX / "integrated-inputs" / SOURCE_LEAF
    original = read(source / "composition.json")["effective_lane_sha256"]
    assert original == manifest["lane_inputs"] and set(original) == set(read(source / "lane.json")["files"])
    remap_source = HERE / "table-source"
    remap = read(remap_source / "composition-manifest.json")
    assert remap["parent_exe_sha256"] == PREFIX_SHA and remap["layout_changes"] is False
    assert set(remap["files"]) == {"runtime/" + name for name in REMAP_FILES}
    with ZipFile(PREFIX / "source-overlay.zip") as archive:
        files = {name: archive.read(name) for name in original}
    assert {name: hashed(raw) for name, raw in files.items()} == original
    for name, record in remap["files"].items():
        raw = pinned(remap_source / name, record["sha256"])
        assert record["sha256"] != manifest["effective_source_inputs"].get(name)
        files[name] = raw
    baseline = read(BASE / "input-manifest.json")["effective_source_inputs"]
    files = {name: raw for name, raw in files.items() if hashed(raw) != baseline.get(name)}
    outputs = {name: hashed(data) for name, data in sorted(files.items())}
    key = hashed(json.dumps(outputs, sort_keys=True).encode())[:16]
    frozen = HERE / "integrated-inputs" / key
    for name, data in files.items():
        freeze(frozen / "lane" / name, data)
    for name, value in {"lane.json": {"files": list(outputs), "layout_changes": False},
                       "composition.json": {"parent_exe_sha256": BASE_SHA, "prefix_proof_exe_sha256": PREFIX_SHA,
                         "prefix_proof_input_sha256": PREFIX_INPUT, "prefix_proof_archive_sha256": PREFIX_ZIP,
                         "remap_manifest_sha256": hashed((remap_source / "composition-manifest.json").read_bytes()),
                         "effective_lane_sha256": outputs, "recompiled_units": sorted(manifest["compile"])}}.items():
        freeze(frozen / name, (json.dumps(value, indent=2) + "\n").encode())
    recipe = (PREFIX / "build_candidate.py").read_text(encoding="utf-8")
    anchor = "NATIVE_PRIVATE = {"
    assert recipe.count(anchor) == 1
    recipe = recipe.replace(anchor, anchor + '\n    "runtime/texture_table_mapping.h",', 1)
    (HERE / "build_candidate.py").write_text(recipe, encoding="utf-8", newline="\n")
    print(frozen)


if __name__ == "__main__":
    main()
