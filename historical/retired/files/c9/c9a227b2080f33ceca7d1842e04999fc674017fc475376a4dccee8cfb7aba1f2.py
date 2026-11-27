"""Freeze the finite physical writer and exact placed consumer on the accepted bound runtime."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
PARENT = BUILD / "resource-core-hybrid-bound-buffer-on-footprint"
PARENT_SHA = "50ad4c9a2520771a4ac95ad5be6d26abd922e0191ca4b06e4b39f91edc4c1a20"
COMPOSE = runpy.run_path(str(HERE / "compose_physical_scope.py"))
ATTACHMENT = runpy.run_path(str(HERE / "compose_attachment.py"))
SOURCE = BUILD / "resource-core-hybrid-native-effect-origin/lane.json"
TRANSFER = BUILD / "resource-core-hybrid-buffer-image-on-array"
TRANSFER_SHA = "4cfab5cd108d84c4a520b3711b48f0ed72d659df12d244d2b07c6a429b8e956d"
TRANSFER_SOURCE = BUILD / "resource-core-hybrid-native-effect-origin-after-transfer/lane.json"
SEGMENTS = BUILD / "resource-core-hybrid-converted-segments-on-mesh"
SEGMENTS_SHA = "fdd563ad3a40a3a9882e25296dc8017901889d59ac4f3cbfc764a73fedd2f955"


def digest(data):
    return sha256(data).hexdigest()


def prepare(producer, add_partial, parent, parent_sha):
    proof = json.loads((parent / "verified-build.json").read_bytes())
    input_bytes = (parent / "input-manifest.json").read_bytes()
    expected = json.loads(input_bytes)["effective_source_inputs"]
    assert proof["sha256"] == parent_sha and digest(input_bytes) == proof["input_manifest_sha256"]
    archive = parent / "source-overlay.zip"
    assert digest(archive.read_bytes()) == proof["archive_sha256"]
    emitter_bytes = producer.read_bytes()
    emitter = json.loads(emitter_bytes)
    assert emitter["parent_exe_sha256"] == parent_sha and not emitter["layout_changes"]
    merged = {}
    for name, meta in emitter["files"].items():
        source = (producer.parent / "lane" / name).read_bytes()
        assert digest(source) == meta["sha256"]
        merged[name] = source
    with ZipFile(archive) as exact:
        def original(name):
            source = exact.read(name)
            assert digest(source) == expected[name]
            return source

        registry = {"resource_core_registry.c": COMPOSE["registry_source"],
                    "resource_core_registry.h": COMPOSE["registry_header"],
                    "vk_native_image_plane_memory.inc": COMPOSE["native_plane"]}
        for filename, modifier in registry.items():
            name = "runtime/" + filename
            assert name not in merged, name
            merged[name] = modifier(original(name).decode().replace("\r\n", "\n")).encode()
        merged["runtime/resource_core_physical_guard.inc"] = (HERE / "registry_scope.inc").read_bytes()

        if add_partial:
            for filename, modifier in {"vk_exec.c": ATTACHMENT["replay"], "vk_native_image_plane.h": ATTACHMENT["header"],
                    "vk_texture_uses.h": ATTACHMENT["uses"], "vk_native_image_plane_memory.inc": ATTACHMENT["memory"]}.items():
                name = "runtime/" + filename
                source = merged[name] if name in merged else original(name)
                merged[name] = modifier(source.decode().replace("\r\n", "\n")).encode()

    files = {name: {"sha256": digest(data)} for name, data in sorted(merged.items())}
    out = HERE / f"physical-on-{parent_sha[:4]}" / digest(json.dumps(files, sort_keys=True).encode())[:16]
    for name, data in merged.items():
        target = out / name
        target.parent.mkdir(parents=True, exist_ok=True)
        if target.exists():
            assert target.read_bytes() == data, target
        else:
            target.write_bytes(data)
    (out / "composition-manifest.json").write_text(json.dumps({"parent_exe_sha256": parent_sha, "layout_changes": False,
        "producer_manifest": digest(emitter_bytes), "same_image_partial": add_partial, "files": files}, indent=2) + "\n",
        encoding="utf-8")
    print(out)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--producer", type=Path)
    lineage = parser.add_mutually_exclusive_group()
    lineage.add_argument("--transfer", action="store_true")
    lineage.add_argument("--segments", action="store_true")
    parser.add_argument("--same-image-partial", action="store_true")
    args = parser.parse_args()
    if args.segments:
        if args.producer is None:
            parser.error("--segments requires the exact rebased --producer manifest")
        parent, pin, producer = SEGMENTS, SEGMENTS_SHA, args.producer
    elif args.transfer:
        parent, pin, producer = TRANSFER, TRANSFER_SHA, args.producer or TRANSFER_SOURCE
    else:
        parent, pin, producer = PARENT, PARENT_SHA, args.producer or SOURCE
    prepare(producer.resolve(strict=True), args.same_image_partial, parent, pin)
