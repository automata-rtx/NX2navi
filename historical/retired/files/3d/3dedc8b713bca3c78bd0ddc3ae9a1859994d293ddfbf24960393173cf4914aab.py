"""Reconfirm the existing resolved buffer witness on the final composed executable inputs."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
CANDIDATE = HERE.parent / "resource-core-hybrid-bound-buffer-on-footprint"
EXPECTED = "50ad4c9a2520771a4ac95ad5be6d26abd922e0191ca4b06e4b39f91edc4c1a20"
OUT = HERE / "focused-native-50ad"
DRIVER_UNITS = ("vk_exec.c", "vk_exec_draw.c", "vk_exec_probe.c", "vk_sync.c")


def stage():
    pin = json.loads((CANDIDATE / "verified-build.json").read_bytes())
    raw = (CANDIDATE / "input-manifest.json").read_bytes()
    archive = CANDIDATE / "source-overlay.zip"
    assert pin["sha256"] == EXPECTED and sha256(raw).hexdigest() == pin["input_manifest_sha256"]
    assert sha256(archive.read_bytes()).hexdigest() == pin["archive_sha256"]
    file_map = json.loads(raw)
    with ZipFile(archive) as bundle:
        inherited = {name: bundle.read(name) for name in file_map["source_overlay"]}
    assert {name: sha256(data).hexdigest() for name, data in inherited.items()} == file_map["source_overlay"]
    manifest = json.loads((HERE / "bound-on-011d/composition-manifest.json").read_bytes())
    delta = {name: inherited[name] for name in manifest["files"]}
    assert {name: sha256(data).hexdigest() for name, data in delta.items()} == {
        name: info["sha256"] for name, info in manifest["files"].items()}
    return pin, file_map, inherited, delta


def build():
    native = runpy.run_path(str(HERE / "stage_fixture.py"))
    actual = native["stage"]
    actual.__globals__.update(PARENT=CANDIDATE, RECIPE=CANDIDATE / "build_candidate.py",
        COMPOSE={"stage": stage}, UNITS=DRIVER_UNITS)
    actual(OUT, False)


def run(mode):
    runner = runpy.run_path(str(HERE / "run_fixture.py"))["run"]
    runner.__globals__["DRIVER"] = OUT
    receipt = json.loads((OUT / "verified-build.json").read_bytes())
    assert receipt["parent"] == EXPECTED and set(receipt["syntax"]) == set(DRIVER_UNITS)
    runner(mode)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("build", "import", "mirror"))
    mode = parser.parse_args().command
    if mode == "build":
        build()
    else:
        run(mode)
