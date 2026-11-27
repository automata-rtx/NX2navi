"""Stage the independent shared-capacity packet using the exact persisted device-buffer build."""
from hashlib import file_digest, sha256
import json
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
PARENT = BUILD / "resource-core-hybrid-device-buffer-on-11d"
GRAFT = BUILD / "resource-core-hybrid-budget"
DEVICE_ID = "08ae78f2eaed0fbc7ee72a61b5b99e7663696ca2eca3e0f3e443a804d09e2fa3"


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def get(path):
    return json.loads(path.read_bytes())


def save(path, data):
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


def one(src, old, new):
    if src.count(old) != 1:
        raise ValueError(f"Expected one budget recipe anchor: {old}")
    return src.replace(old, new, 1)


def main():
    proof = get(PARENT / "verified-build.json")
    old_native = GRAFT / "focused-native/a6aaf771-sample/driver/run-budget-budget/run.json"
    assert proof["sha256"] == digest(PARENT / "ocarina.exe") == DEVICE_ID and get(old_native)["passed"]
    for path, field in {"input-manifest.json": "input_manifest_sha256", "source-overlay.zip": "archive_sha256"}.items():
        assert digest(PARENT / path) == proof[field]

    recipe = (PARENT / "build_candidate.py").read_text(encoding="utf-8")
    recipe = one(recipe, 'PREVIOUS = OUT.parent / "resource-core-hybrid-11d"',
        'NATIVE_ATTACHMENTS = OUT.parent / "resource-core-hybrid-11d"\n'
        'PREVIOUS = OUT.parent / "resource-core-hybrid-device-buffer-on-11d"')
    recipe = one(recipe, 'BASELINE = OUT / "baseline-8fd8b16a"', 'BASELINE = OUT / "baseline-08ae78f2"')
    for name, field in (("SHA","sha256"),("MANIFEST_SHA","input_manifest_sha256"),("ARCHIVE_SHA","archive_sha256")):
        start = f"PREVIOUS_{name} = "
        previous, = [line for line in recipe.splitlines() if line.startswith(start)]
        recipe = one(recipe, previous, previous.replace("PREVIOUS_", "NATIVE_ATTACHMENTS_", 1) + f"\n{start}\"{proof[field]}\"")
    before = '    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PREVIOUS, PREVIOUS_SHA, PREVIOUS_MANIFEST_SHA,\n                                                PREVIOUS_ARCHIVE_SHA, ORDERED_ATTACHMENTS_SHA)'
    recipe = one(recipe, before, """    _, ordered, linked = verify_previous(hybrid, linked, ordered, NATIVE_ATTACHMENTS, NATIVE_ATTACHMENTS_SHA,
                                       NATIVE_ATTACHMENTS_MANIFEST_SHA, NATIVE_ATTACHMENTS_ARCHIVE_SHA, ORDERED_ATTACHMENTS_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PREVIOUS, PREVIOUS_SHA, PREVIOUS_MANIFEST_SHA,
                                                PREVIOUS_ARCHIVE_SHA, NATIVE_ATTACHMENTS_SHA)""")
    recipe = one(recipe, 'require(name in {"vk_dlaa.c",', 'require(name in {"vk_contact.c", "vk_dlaa.c",')
    receipt = get(GRAFT / "syntax" / DEVICE_ID[:12] / "provisional-build-manifest.json")
    assert receipt["parent"] == DEVICE_ID
    a, z = recipe.index("NATIVE_UNITS ="), recipe.index("\nOPTIONAL_UNITS =")
    recipe = recipe[:a] + "NATIVE_UNITS = {" + ", ".join(json.dumps(unit) for unit in receipt["planned_units"]) + "}" + recipe[z:]
    recipe = recipe.replace("retained device buffer baseline", "concrete shared-capacity baseline")
    recipe = recipe.replace("Retained device buffer source checks", "Concrete shared-capacity source checks")
    (HERE / "build_candidate.py").write_text(recipe, encoding="utf-8")

    assembly = GRAFT / "rebase-08ae78f2"
    merged = get(assembly / "composed.json")
    assert merged == receipt["source_overlay"]
    payloads = {}
    for name, checksum in merged["output_sha256"].items():
        content = (assembly / "lane" / name).read_bytes()
        assert sha256(content).hexdigest() == checksum
        payloads[name] = content
    witness = HERE / "compose_witness.py"
    runpy.run_path(str(witness))["instrument"](payloads)
    hashes = {name: sha256(content).hexdigest() for name, content in payloads.items()}
    key = sha256(json.dumps(hashes, sort_keys=True).encode()).hexdigest()[:16]
    destination = HERE / "integrated-inputs" / key
    for name, content in payloads.items():
        target = destination / "lane" / name
        target.parent.mkdir(parents=True, exist_ok=True)
        if target.exists():
            assert target.read_bytes() == content
        else:
            target.write_bytes(content)
    save(destination / "lane.json", {"files": sorted(hashes), "layout_changes": False})
    save(destination / "composed.json", {**merged, "output_sha256": hashes})
    save(destination / "composition.json", {"parent": DEVICE_ID, "parent_archive": proof["archive_sha256"],
        "parent_input_manifest": proof["input_manifest_sha256"], "effective_lane_sha256": hashes,
        "prior_independent_native_receipt_sha256": digest(old_native),
        "bounded_witness_recipe_sha256": digest(witness)})
    print(destination)


if __name__ == "__main__":
    main()
