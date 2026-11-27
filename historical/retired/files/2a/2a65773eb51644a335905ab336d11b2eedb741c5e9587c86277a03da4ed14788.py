from pathlib import Path
import hashlib
import importlib.util
import json
import sys
import zipfile

OUT = Path(__file__).resolve().parent
REVIEW = OUT.parent / "native-sample-binding1-overlay"
CHANGES = ("runtime/vk_exec_probe.c",)
AUXILIARY = ("runtime/sample_restore_probe_spv.h", "tools/make_sample_restore_probe.py")
IDENTITY = json.loads((OUT / "replacement-hashes.json").read_text())
assert IDENTITY["base_archive_sha256"] == sys.argv[2]
TYPE = OUT.parent / "native-sample-type3-overlay"
BINDING = OUT.parent / "diagnostic-next7-native-sample-binding1"
TYPE_ID = json.loads((OUT / "type3-reviewed-hashes.json").read_text())
binding_archive = BINDING / "source-checkpoint.zip"
assert hashlib.sha256(binding_archive.read_bytes()).hexdigest() == TYPE_ID["base_archive_sha256"]
with zipfile.ZipFile(binding_archive) as chain:
    assert chain.testzip() is None
    for name in CHANGES + AUXILIARY:
        assert hashlib.sha256(chain.read(name)).hexdigest() == IDENTITY[name]["corrected_sha256"]

def patched(name, original):
    hashes = IDENTITY[name]
    assert hashlib.sha256(original).hexdigest() == hashes["original_sha256"], name
    result = (REVIEW / name).read_bytes()
    assert hashlib.sha256(result).hexdigest() == hashes["corrected_sha256"], name
    if name in CHANGES:
        assert hashes["corrected_sha256"] == TYPE_ID[name]["original_sha256"]
        final = (TYPE / name).read_bytes()
        assert hashlib.sha256(final).hexdigest() == TYPE_ID[name]["corrected_sha256"], name
        assert len(final) == len(result)
        assert [(old, new) for old, new in zip(result, final) if old != new] == [(ord("2"), ord("3"))]
        return final
    return result

def verify_generated(source_dir):
    sys.path.insert(0, str(source_dir / "tools"))
    try:
        spec = importlib.util.spec_from_file_location("sample_probe_gen", source_dir / AUXILIARY[1])
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        assert module.HEADER.encode() == (source_dir / AUXILIARY[0]).read_bytes()
    finally:
        sys.path.pop(0)
