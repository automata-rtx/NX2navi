"""Verify the latest linear parent and stage the immutable T2T source-only build."""
from argparse import ArgumentParser
from hashlib import file_digest, sha256
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent


def checksum(path):
    with path.open("rb") as src:
        return file_digest(src, "sha256").hexdigest()


def unique(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected one transferable build recipe anchor: {old}")
    return source.replace(old, new, 1)


def stage(parent, graft):
    proof = json.loads((parent / "verified-build.json").read_bytes())
    assert checksum(parent / "ocarina.exe") == proof["sha256"]
    assert checksum(parent / "source-overlay.zip") == proof["archive_sha256"]
    assert checksum(parent / "input-manifest.json") == proof["input_manifest_sha256"]
    delta = json.loads((graft / "composed.json").read_bytes())
    assert delta["parent"] == proof["sha256"]
    manifest = json.loads((parent / "input-manifest.json").read_bytes())
    assert all(manifest["effective_source_inputs"][name] == digest for name, digest in delta["input_sha256"].items())
    source = (parent / "build_candidate.py").read_text(encoding="utf-8")
    old, = [line for line in source.splitlines() if line.startswith("PREVIOUS = ")]
    source = unique(source, old, old.replace("PREVIOUS", "TRANSFER_PREREQUISITE", 1) +
                    f'\nPREVIOUS = OUT.parent / "{parent.name}"')
    old, = [line for line in source.splitlines() if line.startswith("BASELINE = ")]
    source = unique(source, old, f'BASELINE = OUT / "baseline-{proof["sha256"][:8]}"')
    for kind, key in (("SHA", "sha256"), ("MANIFEST_SHA", "input_manifest_sha256"), ("ARCHIVE_SHA", "archive_sha256")):
        marker = f"PREVIOUS_{kind} = "
        old, = [line for line in source.splitlines() if line.startswith(marker)]
        source = unique(source, old, old.replace("PREVIOUS_", "TRANSFER_PREREQUISITE_", 1) + f'\n{marker}"{proof[key]}"')
    start = source.index("    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PREVIOUS,")
    end = source.index("\n    control = previous[", start)
    chained = source[start:end].replace("previous, ordered", "_, ordered", 1).replace("PREVIOUS", "TRANSFER_PREREQUISITE")
    source = source[:start] + chained + """
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PREVIOUS, PREVIOUS_SHA, PREVIOUS_MANIFEST_SHA,
                                                PREVIOUS_ARCHIVE_SHA, TRANSFER_PREREQUISITE_SHA)""" + source[end:]
    a = source.index('require(name in {"vk_contact.c",')
    z = source.index('f"No verified inherited command', a)
    allowed = source[a:z]
    for name in ("vk_crumbs.c", "vk_gpa.c", "vk_tonemap.c"):
        if f'"{name}"' not in allowed:
            allowed = unique(allowed, '{"vk_contact.c",', '{"vk_contact.c", "' + name + '",')
    source = source[:a] + allowed + source[z:]
    start = source.index("NATIVE_UNITS =")
    end = source.index("\nOPTIONAL_UNITS", start)
    source = source[:start] + 'NATIVE_UNITS = {"vk_exec_xfer.c", "vk_memory.c", "vk_texture.c"}' + source[end:]
    for wording in ("concrete authored texture table baseline", "concrete shared-capacity baseline"):
        source = source.replace(wording, "retained direct texture-transfer baseline")
    for wording in ("Shared GPU image-plane source checks", "Concrete shared-capacity source checks"):
        source = source.replace(wording, "Retained direct texture-transfer source checks")
    (HERE / "build_candidate.py").write_text(source, encoding="utf-8")
    hashes = delta["output_sha256"]
    dst = HERE / "integrated-inputs" / sha256(json.dumps(hashes, sort_keys=True).encode()).hexdigest()[:16]
    for name, digest in hashes.items():
        part = graft / "lane" / name
        assert checksum(part) == digest
        output = dst / "lane" / name
        output.parent.mkdir(parents=True, exist_ok=True)
        if output.exists():
            assert checksum(output) == digest
        else:
            output.write_bytes(part.read_bytes())
    (dst / "lane.json").write_bytes((graft / "lane.json").read_bytes())
    info = {"parent":proof["sha256"], "parent_archive":proof["archive_sha256"],
            "parent_input_manifest":proof["input_manifest_sha256"], "effective_lane_sha256":hashes,
            "layout_changes":False}
    (dst / "composition.json").write_text(json.dumps(info, indent=2)+"\n",encoding="utf-8")
    print(dst)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path)
    parser.add_argument("graft", type=Path)
    args = parser.parse_args()
    stage(args.parent.resolve(strict=True), args.graft.resolve(strict=True))
