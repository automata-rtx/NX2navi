"""Pin the native buffer packet on the exact corrected 11d checkpoint."""

from pathlib import Path
import hashlib
import json
import runpy

HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
PARENT = BUILD / "resource-core-hybrid-11d"
GRAFT = BUILD / "resource-core-hybrid-device-buffer/rebase-8fd8b16a"
EXPECTED = "8fd8b16a942ef04ad98d94c2df649526a02370f36ecde70b00c2ebdf1a902391"


def read(path):
    return json.loads(path.read_bytes())


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def replace(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected one parent recipe anchor: {old}")
    return source.replace(old, new, 1)


def save(path, data):
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


def main():
    normal = read(PARENT / "verified-build.json")
    assert normal["sha256"] == sha(PARENT / "ocarina.exe") == EXPECTED
    assert sha(PARENT / "input-manifest.json") == normal["input_manifest_sha256"]
    assert sha(PARENT / "source-overlay.zip") == normal["archive_sha256"]
    syntax = read(GRAFT.parent / "syntax" / EXPECTED[:12] / "provisional-build-manifest.json")
    overlay = read(GRAFT / "composed.json")
    assert syntax["parent"] == EXPECTED and syntax["source_overlay"] == overlay
    source = (PARENT / "build_candidate.py").read_text(encoding="utf-8")
    source = replace(source, 'PREVIOUS = OUT.parent / "resource-core-hybrid-11c"',
        'ORDERED_ATTACHMENTS = OUT.parent / "resource-core-hybrid-11c"\n'
        'PREVIOUS = OUT.parent / "resource-core-hybrid-11d"')
    source = replace(source, 'BASELINE = OUT / "baseline-a6aaf771"', 'BASELINE = OUT / "baseline-8fd8b16a"')
    for name, field in (("SHA", "sha256"), ("MANIFEST_SHA", "input_manifest_sha256"), ("ARCHIVE_SHA", "archive_sha256")):
        token = f"PREVIOUS_{name} = "
        line, = [item for item in source.splitlines() if item.startswith(token)]
        source = replace(source, line, line.replace("PREVIOUS_", "ORDERED_ATTACHMENTS_", 1) + f'\n{token}"{normal[field]}"')
    old = """    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PREVIOUS, PREVIOUS_SHA, PREVIOUS_MANIFEST_SHA,
                                                PREVIOUS_ARCHIVE_SHA, ATTACHMENT_BASE_SHA)"""
    new = """    _, ordered, linked = verify_previous(hybrid, linked, ordered, ORDERED_ATTACHMENTS, ORDERED_ATTACHMENTS_SHA,
        ORDERED_ATTACHMENTS_MANIFEST_SHA, ORDERED_ATTACHMENTS_ARCHIVE_SHA, ATTACHMENT_BASE_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PREVIOUS, PREVIOUS_SHA, PREVIOUS_MANIFEST_SHA,
                                                PREVIOUS_ARCHIVE_SHA, ORDERED_ATTACHMENTS_SHA)"""
    source = replace(source, old, new)
    source = replace(source, 'OPTIONAL_UNITS = {', 'OPTIONAL_UNITS = {"vk_contact.c", ')
    boundary = source.index("NATIVE_UNITS =")
    end = source.index("\nOPTIONAL_UNITS", boundary)
    units = ", ".join(json.dumps(name) for name in syntax["planned_units"])
    source = source[:boundary] + "NATIVE_UNITS = {" + units + "}" + source[end:]
    source = replace(source, 'require(name in {"resource_core_registry.c",',
        'require(name in {"vk_dlaa.c", "resource_core_registry.c",')
    source = source.replace("Shared GPU image-plane source checks passed", "Retained device buffer source checks passed")
    source = source.replace("shared GPU image-plane baseline", "retained device buffer baseline")
    (HERE / "build_candidate.py").write_text(source, encoding="utf-8")
    payloads = {}
    for name, digest in overlay["output_sha256"].items():
        raw = (GRAFT / "lane" / name).read_bytes()
        assert hashlib.sha256(raw).hexdigest() == digest
        payloads[name] = raw
    final_cut = PARENT / "final-cut"
    cut_proof = read(final_cut / "source-verification.json")
    parent_inputs = read(PARENT / "input-manifest.json")["effective_source_inputs"]
    parents = dict(overlay["input_sha256"])
    for name, old_digest in cut_proof["input_sha256"].items():
        key = "runtime/" + name
        assert parent_inputs[key] == old_digest
        assert key not in payloads, f"Compose final-cut with conflicting packet source: {key}"
        final = final_cut / "runtime" / name
        assert sha(final) == cut_proof["output_sha256"][name]
        payloads[key] = final.read_bytes()
        parents[key] = old_digest
    observation = runpy.run_path(str(HERE / "compose_observation.py"))
    census = runpy.run_path(str(BUILD / "resource-core-hybrid-transfer/compose_census.py"))
    for name, transform in {"vk_regular_device_draw.inc": observation["draw"],
                            "vk_exec_xfer.c": census["xfer"], "vk_memory.c": census["memory"]}.items():
        key = "runtime/" + name
        payloads[key] = transform(payloads[key].decode().replace("\r\n", "\n")).encode()
    hashes = {name: hashlib.sha256(raw).hexdigest() for name, raw in payloads.items()}
    key = hashlib.sha256(json.dumps(hashes, sort_keys=True).encode()).hexdigest()[:16]
    scope = HERE / "integrated-inputs" / key
    scope.mkdir(parents=True, exist_ok=True)
    for name, raw in payloads.items():
        out = scope / "lane" / name
        out.parent.mkdir(parents=True, exist_ok=True)
        if out.exists():
            assert out.read_bytes() == raw
        else:
            out.write_bytes(raw)
    save(scope / "lane.json", {"files": sorted(hashes), "layout_changes": False})
    save(scope / "composed.json", {"input_sha256": parents, "output_sha256": hashes})
    save(scope / "composition.json", {"parent": EXPECTED, "parent_archive": normal["archive_sha256"],
        "parent_input_manifest": normal["input_manifest_sha256"], "provisional": True,
        "earlier_save_free_probe": "8fcc5217bb146d012b95f346d090fe9fe4331878d6ae304a7adf691855cbedb7",
        "final_cut_review_sha256": sha(final_cut / "source-verification.json"),
        "evidence_transforms": {"device": sha(HERE / "compose_observation.py"),
                                "transfer": sha(BUILD / "resource-core-hybrid-transfer/compose_census.py")},
        "effective_lane_sha256": hashes})
    print(scope)


if __name__ == "__main__":
    main()

