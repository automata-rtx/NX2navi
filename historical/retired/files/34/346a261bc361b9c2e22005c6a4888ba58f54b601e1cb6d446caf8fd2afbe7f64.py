"""Freeze explicit emitted buffer scopes on the accepted segmented runtime."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
ACCEPTED = BUILD / "resource-core-hybrid-converted-segments-on-mesh"
ACCEPTED_SHA = "fdd563ad3a40a3a9882e25296dc8017901889d59ac4f3cbfc764a73fedd2f955"
CANDIDATE = BUILD / "resource-core-hybrid-native-physical-guards-on-segments"
CANDIDATE_SHA = "cd640c645d8354be1535a5b135c77ca2d54cdbf387c2b7a645a17216f73b9e83"
MEMORY = HERE / "explicit-buffer-final"


def digest(raw):
    return sha256(raw).hexdigest()


def artifact(root, expected):
    proof = json.loads((root / "verified-build.json").read_bytes())
    inputs = (root / "input-manifest.json").read_bytes()
    archive = root / "source-overlay.zip"
    assert proof["sha256"] == expected and digest(inputs) == proof["input_manifest_sha256"]
    assert digest(archive.read_bytes()) == proof["archive_sha256"]
    return json.loads(inputs)["effective_source_inputs"], archive


def overlay(root, current):
    document = (root / "composition-manifest.json").read_bytes()
    spec = json.loads(document)
    assert spec["parent_exe_sha256"] == CANDIDATE_SHA
    files = {}
    for name, pins in spec["files"].items():
        assert current.get(name) == pins.get("parent")
        raw = (root / name).read_bytes()
        assert digest(raw) == pins["candidate"]
        files[name] = raw
    return files, digest(document)


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("emitter", type=Path)
    args = parser.parse_args()
    base, _ = artifact(ACCEPTED, ACCEPTED_SHA)
    current, archive = artifact(CANDIDATE, CANDIDATE_SHA)
    memory, memory_hash = overlay(MEMORY, current)
    emitter, emitter_hash = overlay(args.emitter.resolve(strict=True), current)
    assert not (memory.keys() & emitter.keys())
    assert not (base.keys() - current.keys())
    with ZipFile(archive) as source:
        merged = {name: source.read(name) for name, expected in current.items() if base.get(name) != expected}
    assert all(digest(raw) == current[name] for name, raw in merged.items())
    merged.update(memory)
    merged.update(emitter)
    files = {name: {"sha256": digest(raw)} for name, raw in sorted(merged.items()) if digest(raw) != base.get(name)}
    key = digest(json.dumps(files, sort_keys=True).encode())[:16]
    target = HERE / "explicit-on-fdd5" / key
    for name, raw in merged.items():
        if name not in files:
            continue
        path = target / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if path.exists():
            assert path.read_bytes() == raw
        else:
            path.write_bytes(raw)
    receipt = {"parent_exe_sha256": ACCEPTED_SHA, "reference_exe_sha256": CANDIDATE_SHA, "layout_changes": False,
               "same_image_partial": False, "explicit_buffer_writes": True, "memory_manifest": memory_hash,
               "emitter_manifest": emitter_hash, "files": files}
    (target / "composition-manifest.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    print(target)


if __name__ == "__main__":
    main()
