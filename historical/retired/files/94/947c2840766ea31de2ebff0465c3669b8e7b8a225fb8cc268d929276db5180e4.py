"""Join the three exact private readback reports to their normal build."""
from hashlib import file_digest, sha256
import json
from pathlib import Path
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
NORMAL = HERE.parent / "resource-core-hybrid-native-image-readback"
DRIVER = HERE / "focused-native/inputs-4cfab5cd108d-native-readback"
SOURCE = NORMAL / "source/9ec3260abffd9d3c/composition-manifest.json"
RUNTIME = {"runtime/vk_exec.c", "runtime/vk_exec_probe.c", "runtime/focused_buffer_image_probe.inc"}
XFER = "runtime/vk_exec_xfer.c"
MUTATION = (b"        extern void focused_image_copy_mutate(uint64_t, uint64_t);\n"
            b"        focused_image_copy_mutate(p->src, source_part);\n")


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def main():
    proof = read(NORMAL / "verified-build.json")
    normal_inputs = read(NORMAL / "input-manifest.json")
    driver = read(DRIVER / "verified-build.json")
    source = read(SOURCE)
    assert proof["parent_exe_sha256"] == driver["candidate"] == source["parent_exe_sha256"]
    assert driver["production_composition"] == digest(SOURCE)
    for root, pin, bundle in ((NORMAL, proof, "source-overlay.zip"), (DRIVER, driver, "probe-sources.zip")):
        assert digest(root / "ocarina.exe") == pin["sha256"]
        assert digest(root / bundle) == pin["archive_sha256"]
    assert digest(NORMAL / "input-manifest.json") == proof["input_manifest_sha256"]
    assert all(normal_inputs["effective_source_inputs"][name] == pins["sha256"] for name, pins in source["files"].items())
    with ZipFile(NORMAL / "source-overlay.zip") as actual, ZipFile(DRIVER / "probe-sources.zip") as probe:
        assert {name for name in probe.namelist() if name.startswith("runtime/")} - set(actual.namelist()) <= RUNTIME
        for name in actual.namelist():
            if not name.startswith("runtime/") or name in RUNTIME:
                continue
            body = probe.read(name)
            assert sha256(body).hexdigest() == driver["runtime_hashes"][name]
            if name == XFER:
                assert body.count(MUTATION) == 1
                body = body.replace(MUTATION, b"")
            assert body == actual.read(name), name
    modes = {}
    for mode in ("volume", "hd-r8", "srgb"):
        path = DRIVER / f"run-actual-{mode}/run.json"
        report = read(path)
        assert report["passed"] and not report["exit_code"] and report["driver"] == driver["sha256"]
        modes[mode] = {"receipt": str(path), "sha256": digest(path)}
    receipt = {"candidate": proof["sha256"], "parent": proof["parent_exe_sha256"], "driver": driver["sha256"],
               "production_source": proof["archive_sha256"], "production_composition": digest(SOURCE),
               "equivalent_production_runtime": True, "retained_modes": modes}
    (NORMAL / "native-equivalence.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    print(proof["sha256"])


if __name__ == "__main__":
    main()
