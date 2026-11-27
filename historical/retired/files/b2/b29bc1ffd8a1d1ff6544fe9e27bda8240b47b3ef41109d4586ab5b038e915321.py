from pathlib import Path
import hashlib
import importlib.util
import json
import sys

OUT = Path(__file__).resolve().parent
REVIEW = OUT.parent / "native-sample-binding1-overlay"
CHANGES = ("runtime/vk_exec_probe.c",)
AUXILIARY = ("runtime/sample_restore_probe_spv.h", "tools/make_sample_restore_probe.py")
IDENTITY = json.loads((OUT / "replacement-hashes.json").read_text())
assert IDENTITY["base_archive_sha256"] == sys.argv[2]

def patched(name, original):
    hashes = IDENTITY[name]
    assert hashlib.sha256(original).hexdigest() == hashes["original_sha256"], name
    result = (REVIEW / name).read_bytes()
    assert hashlib.sha256(result).hexdigest() == hashes["corrected_sha256"], name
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
