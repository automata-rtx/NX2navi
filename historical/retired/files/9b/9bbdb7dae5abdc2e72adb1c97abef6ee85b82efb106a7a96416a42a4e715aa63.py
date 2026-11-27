"""Verify the tested mesh-policy delta independently of the normal parent rebase."""
from difflib import unified_diff
from hashlib import file_digest, sha256
import json
from pathlib import Path
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
BUILD = ROOT.parent
DRIVER = HERE / "driver-4cfa-v3"
FIXED = ROOT / "static-4cfa"
NEXT = ROOT / "static-1f2e"
BASE = BUILD / "resource-core-hybrid-buffer-image-on-array"
LATEST = BUILD / "resource-core-hybrid-native-image-readback"
NORMAL = BUILD / "resource-core-hybrid-mesh-indirect-on-readback"


def hash_file(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def change_rows(base, overlay, name):
    proof = read(base / "verified-build.json")
    assert hash_file(base / "source-overlay.zip") == proof["archive_sha256"]
    assert hash_file(base / "input-manifest.json") == proof["input_manifest_sha256"]
    effective = read(base / "input-manifest.json")["effective_source_inputs"]
    pins = read(overlay / "composition-manifest.json")["files"][name]
    candidate = overlay / name
    assert hash_file(candidate) == pins["candidate"]
    if name not in effective:
        assert "parent" not in pins
        return tuple("+" + line for line in candidate.read_text(encoding="utf-8").splitlines())
    with ZipFile(base / "source-overlay.zip") as bundle:
        original = bundle.read(name)
    assert sha256(original).hexdigest() == effective[name] == pins["parent"]
    return tuple(row for row in unified_diff(original.decode().splitlines(), candidate.read_text(encoding="utf-8").splitlines(), n=0)
                 if row.startswith(("+", "-")) and not row.startswith(("+++", "---")))


def main():
    proof = read(DRIVER / "verified-probe.json")
    report = read(DRIVER / "run.json")
    assert proof["source"] == hash_file(FIXED / "composition-manifest.json")
    assert hash_file(DRIVER / "ocarina.exe") == proof["executable"] == report["exe"] and report["passed"]
    assert report["parent"] == proof["parent"] == read(BASE / "verified-build.json")["sha256"]
    names = read(FIXED / "composition-manifest.json")["files"]
    assert set(names) == set(read(NEXT / "composition-manifest.json")["files"])
    for name, pins in names.items():
        assert proof["inputs"][name] == pins["candidate"] == hash_file(DRIVER / "inputs" / name)
        previous = change_rows(BASE, FIXED, name)
        current = change_rows(LATEST, NEXT, name)
        if name == "runtime/mesh_argument_draw.inc":
            assert current != previous
            normalized = []
            for row in current:
                if "frame_step_world_us() >= 0, (unsigned long long)read->input.program," in row:
                    continue
                normalized.append(row.replace("world=%d program=%llu scene=", "scene="))
            current = tuple(normalized)
        assert previous == current, name
    assert any("occupancy=1103,1624,2296 diff=0 worst=0" in line for line in report["receipts"])
    assert any("passed pixels=36864 args=3 unhanded=65" in line for line in report["receipts"])
    receipt = {"driver": proof["executable"], "parent": proof["parent"], "run": hash_file(DRIVER / "run.json"),
               "retained_rendering_logic": True, "normal_only_opt_in_trace_fields": ["world", "program"],
               "next_parent": read(LATEST / "verified-build.json")["sha256"], "normal_source": hash_file(NEXT / "normal-manifest.json")}
    (NEXT / "native-equivalence.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    if (NORMAL / "verified-build.json").is_file():
        normal = read(NORMAL / "verified-build.json")
        assert normal["parent_exe_sha256"] == receipt["next_parent"]
        assert hash_file(NORMAL / "ocarina.exe") == normal["sha256"]
        assert hash_file(NORMAL / "source-overlay.zip") == normal["archive_sha256"]
        assert hash_file(NORMAL / "input-manifest.json") == normal["input_manifest_sha256"]
        built = read(NORMAL / "input-manifest.json")
        assert all(built["effective_source_inputs"][name] == pins["sha256"]
                   for name, pins in read(NEXT / "normal-manifest.json")["files"].items())
        receipt.update(candidate=normal["sha256"], exact_source_archive=normal["archive_sha256"])
        (NORMAL / "native-equivalence.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    print(receipt["driver"])


if __name__ == "__main__":
    main()
