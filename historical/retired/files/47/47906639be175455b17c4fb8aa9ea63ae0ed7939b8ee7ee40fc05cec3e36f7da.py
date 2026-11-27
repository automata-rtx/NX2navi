"""Join the completed transfer witness to the exact normal candidate on converted arrays."""
from difflib import unified_diff
from hashlib import file_digest, sha256
import json
from pathlib import Path
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
BOARD = HERE.parent / "resource-core-hybrid-buffer-image-on-array"
TEST = HERE / "focused-native/inputs-50ad4c9a2520-final"
BASES = (HERE.parent / "resource-core-hybrid-bound-buffer-on-footprint",
         HERE.parent / "resource-core-hybrid-converted-arrays")
SOURCES = (HERE / "source-projection-on-50ad-final", HERE / "source-projection-on-ba192f3f")
DRAW = "runtime/vk_exec_draw.c"


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def draw_delta(base, source):
    proof = read(base / "verified-build.json")
    manifest = read(base / "input-manifest.json")
    assert digest(base / "input-manifest.json") == proof["input_manifest_sha256"]
    assert digest(base / "source-overlay.zip") == proof["archive_sha256"]
    with ZipFile(base / "source-overlay.zip") as archive:
        before = archive.read(DRAW)
    assert sha256(before).hexdigest() == manifest["effective_source_inputs"][DRAW]
    after = (source / DRAW).read_bytes()
    changes = unified_diff(before.decode().splitlines(), after.decode().splitlines(), n=0)
    return tuple(row for row in changes if row[:1] in "+-" and not row.startswith(("---", "+++")))


if __name__ == "__main__":
    witness = read(TEST / "verified-build.json")
    frozen, composed = [read(path / "composition-manifest.json") for path in SOURCES]
    assert witness["candidate"] == frozen["parent_exe_sha256"]
    assert witness["production_composition"] == digest(SOURCES[0] / "composition-manifest.json")
    assert digest(TEST / "ocarina.exe") == witness["sha256"] and digest(TEST / "probe-sources.zip") == witness["archive_sha256"]
    assert frozen["files"].keys() == composed["files"].keys()
    assert all(frozen["files"][name] == composed["files"][name] for name in frozen["files"] if name != DRAW)
    assert draw_delta(BASES[0], SOURCES[0]) == draw_delta(BASES[1], SOURCES[1])

    proof = read(BOARD / "verified-build.json")
    manifest = read(BOARD / "input-manifest.json")
    assert proof["parent_exe_sha256"] == composed["parent_exe_sha256"]
    assert digest(BOARD / "input-manifest.json") == proof["input_manifest_sha256"]
    assert digest(BOARD / "source-overlay.zip") == proof["archive_sha256"]
    assert digest(BOARD / "ocarina.exe") == proof["sha256"]
    assert {name: manifest["effective_source_inputs"][name] for name in composed["files"]} == {
        name: value["sha256"] for name, value in composed["files"].items()}
    reports = {}
    for label in ("volume", "hd-r8", "srgb"):
        path = TEST / f"run-exact-{label}/run.json"
        run = read(path)
        assert run["passed"] and run["exit_code"] == 0 and run["driver"] == witness["sha256"]
        reports[label] = {"receipt": str(path), "sha256": digest(path)}
    receipt = {"candidate": proof["sha256"], "parent": proof["parent_exe_sha256"],
               "driver": witness["sha256"], "driver_parent": witness["candidate"], "identical_transfer_delta": True,
               "normal_source": proof["archive_sha256"], "test_composition": witness["production_composition"],
               "production_composition": digest(SOURCES[1] / "composition-manifest.json"), "modes": reports}
    (BOARD / "native-equivalence.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    print(proof["sha256"])
