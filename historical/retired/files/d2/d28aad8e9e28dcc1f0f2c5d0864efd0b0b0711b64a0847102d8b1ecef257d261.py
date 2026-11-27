"""Rebase the verified physical placement constructor and transfer code on an explicit newer checkpoint."""
from argparse import ArgumentParser
from hashlib import file_digest, sha256
import json
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
OLD = BUILD / "resource-core-hybrid-placed-on-budget"
BASE = BUILD / "resource-core-hybrid-budget-on-device"
FALLBACK = OLD / "baseline-60e58dbb"
BASE_SHA = "60e58dbbf16e7ca52022b628bfac5e01dc862aca375b563f18399ffc38b3ddb1"
OLD_SHA = "0b0a1af959c01aba86547801d6c4b7ab9af411dc97c076de661f60b5cd4b4fe9"
PARENTS = {"scene-parts": "5eb80e97f08581b84a4e54501f5760c74963413143550adab1f9a5f1547ae54b",
           "12f": "2dea1dbe0da3173bdcf58a5355b760e6d81b495abcc35b3e5d631d8eccfe106e",
           "12g": "72c6b93db1d23c2defcdcf4dd2ff78f1529aa24ba33fb8521a50fa58a0260795"}


def read(path):
    return json.loads(path.read_bytes())


def sha(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def pin(root, expected):
    receipt = read(root / "verified-build.json")
    manifest = read(root / "input-manifest.json")
    assert manifest["sha256"] == receipt["sha256"] == expected
    assert sha(root / "input-manifest.json") == receipt["input_manifest_sha256"]
    assert sha(root / "source-overlay.zip") == receipt["archive_sha256"]
    return receipt, manifest


def input_bytes(archive, manifest, name):
    selected = archive.read(name) if name in manifest["source_overlay"] else (FALLBACK / name).read_bytes()
    assert sha256(selected).hexdigest() == manifest["effective_source_inputs"][name]
    return selected


def merge(name, baseline, latest, placement, output):
    if baseline == latest:
        return placement
    if baseline == placement or latest == placement:
        return latest
    with TemporaryDirectory(prefix="merge-", dir=output) as temporary:
        root = Path(temporary)
        paths = [root / side for side in ("latest", "baseline", "placement")]
        for path, contents in zip(paths, (latest, baseline, placement), strict=True):
            path.write_bytes(contents.replace(b"\r\n", b"\n"))
        result = subprocess.run(["git", "merge-file", "--diff3", "-p", *map(str, paths)], capture_output=True)
    if result.returncode:
        path = output / "conflicts" / (Path(name).name + ".diff3")
        path.parent.mkdir(exist_ok=True, parents=True)
        path.write_bytes(result.stdout)
        raise ValueError(f"Resolve the actual placed checkout conflict in {path}")
    return result.stdout


def main(name):
    parent = BUILD / ("resource-core-hybrid-" + name)
    p, latest = pin(parent, PARENTS[name])
    o, placement = pin(OLD, OLD_SHA)
    b, baseline = pin(BASE, BASE_SHA)
    assert o["parent_exe_sha256"] == BASE_SHA and placement["parent_input_manifest_sha256"] == b["input_manifest_sha256"]
    output = HERE / ("base-" + p["sha256"][:8])
    output.mkdir(exist_ok=True)
    files = {}
    with ZipFile(BASE / "source-overlay.zip") as base, ZipFile(parent / "source-overlay.zip") as upstream, \
         ZipFile(OLD / "source-overlay.zip") as changes:
        for member, digest in placement["lane_inputs"].items():
            baseline_data = input_bytes(base, baseline, member)
            parent_data = input_bytes(upstream, latest, member)
            overlay = input_bytes(changes, placement, member)
            assert sha256(overlay).hexdigest() == digest
            data = merge(member, baseline_data, parent_data, overlay, output)
            if data == parent_data:
                continue
            files[member] = {"sha256": sha256(data).hexdigest(), "parent_input_sha256": sha256(parent_data).hexdigest()}
            path = output / member
            path.parent.mkdir(exist_ok=True, parents=True)
            path.write_bytes(data)
    result = {"parent_exe_sha256": p["sha256"], "parent_archive_sha256": p["archive_sha256"],
              "parent_manifest_sha256": p["input_manifest_sha256"], "historical_placement_sha256": OLD_SHA,
              "historical_placement_archive_sha256": o["archive_sha256"], "files": files,
              "qualifications": "The rebased source carries the verified physical-bind and synthetic proven whole path. World opaque writes need the next independent delta."}
    (output / "composition-manifest.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(output)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("parent", choices=sorted(PARENTS))
    main(parser.parse_args().parent)
