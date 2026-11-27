"""Stage the verified 11c assembly as the provisional 11d build parent."""
from pathlib import Path
from hashlib import file_digest
import json

HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / "resource-core-hybrid-11c"
EXPECTED_SHA = "a6aaf771d833f150c706642cb13c05eaf32e3983ded5907339cdcda5a72b12d0"


def sha(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def one(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected one inherited 11d build anchor: {old}")
    return source.replace(old, new, 1)


def stage():
    proof = json.loads((PARENT / "verified-build.json").read_bytes())
    assert proof["sha256"] == sha(PARENT / "ocarina.exe") == EXPECTED_SHA
    assert sha(PARENT / "source-overlay.zip") == proof["archive_sha256"]
    assert sha(PARENT / "input-manifest.json") == proof["input_manifest_sha256"]
    source = (PARENT / "build_candidate.py").read_text(encoding="utf-8")
    source = one(source, 'PREVIOUS = OUT.parent / "resource-core-hybrid-11b"',
        'ATTACHMENT_BASE = OUT.parent / "resource-core-hybrid-11b"\n'
        'PREVIOUS = OUT.parent / "resource-core-hybrid-11c"')
    source = one(source, 'BASELINE = OUT / "baseline-bb4d5b32"', 'BASELINE = OUT / "baseline-a6aaf771"')
    for name, field in (("SHA", "sha256"), ("MANIFEST_SHA", "input_manifest_sha256"), ("ARCHIVE_SHA", "archive_sha256")):
        token = f"PREVIOUS_{name} = "
        line, = [item for item in source.splitlines() if item.startswith(token)]
        source = one(source, line, line.replace("PREVIOUS_", "ATTACHMENT_BASE_", 1) + f'\n{token}"{proof[field]}"')
    old = """    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PREVIOUS, PREVIOUS_SHA, PREVIOUS_MANIFEST_SHA,
                                                PREVIOUS_ARCHIVE_SHA, PRESENT_SHA)"""
    new = """    _, ordered, linked = verify_previous(hybrid, linked, ordered, ATTACHMENT_BASE, ATTACHMENT_BASE_SHA,
        ATTACHMENT_BASE_MANIFEST_SHA, ATTACHMENT_BASE_ARCHIVE_SHA, PRESENT_SHA)
    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PREVIOUS, PREVIOUS_SHA, PREVIOUS_MANIFEST_SHA,
                                                PREVIOUS_ARCHIVE_SHA, ATTACHMENT_BASE_SHA)"""
    source = one(source, old, new)
    source = one(source, "OPTIONAL_UNITS = {", 'OPTIONAL_UNITS = {"vk_dlaa.c", ')
    (HERE / "build_candidate.py").write_text(source, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    stage()
