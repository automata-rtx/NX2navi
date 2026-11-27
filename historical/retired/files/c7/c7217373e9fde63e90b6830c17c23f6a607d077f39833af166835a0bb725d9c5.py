"""Prepare the private 12g texture-table scheduling correction on accepted 5eb source."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
PRIOR = HERE.parent / "resource-core-hybrid-12f"
PARENT = HERE.parent / "resource-core-hybrid-scene-parts"
PRIOR_SHA = "2dea1dbe0da3173bdcf58a5355b760e6d81b495abcc35b3e5d631d8eccfe106e"
PARENT_SHA = "5eb80e97f08581b84a4e54501f5760c74963413143550adab1f9a5f1547ae54b"
FIXES = {"runtime/vk_exec_draw.c", "runtime/vk_texture.c", "runtime/texture_table_sample.inc",
         "runtime/texture_table_watch.h"}
METER = {"runtime/texture_table_draw.inc", "runtime/texture_table_cost.inc"}


def digest(data):
    return sha256(data).hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def freeze(path, raw):
    path.parent.mkdir(exist_ok=True, parents=True)
    if path.exists():
        if path.read_bytes() != raw:
            raise ValueError(f"Frozen texture scheduling source changed: {path}")
    else:
        path.write_bytes(raw)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--meter", action="store_true", help="Use the explicit aggregate observer overlay.")
    args = parser.parse_args()
    verified = read(PRIOR / "verified-build.json")
    assert verified["sha256"] == PRIOR_SHA and verified["parent_exe_sha256"] == PARENT_SHA
    assert digest((PRIOR / "source-overlay.zip").read_bytes()) == verified["archive_sha256"]
    recorded = (PRIOR / "input-manifest.json").read_bytes()
    assert digest(recorded) == verified["input_manifest_sha256"]
    manifest = json.loads(recorded)
    parent = read(PARENT / "verified-build.json")
    assert parent["sha256"] == PARENT_SHA and parent["input_manifest_sha256"] == manifest["parent_input_manifest_sha256"]
    raw_parent = (PARENT / "input-manifest.json").read_bytes()
    assert digest(raw_parent) == parent["input_manifest_sha256"]
    baseline = json.loads(raw_parent)["effective_source_inputs"]
    correction = HERE / ("meter-lane" if args.meter else "lane") / "composition-manifest.json"
    delta = read(correction)
    assert delta["parent_exe_sha256"] == PRIOR_SHA and set(delta["files"]) == (FIXES | METER if args.meter else FIXES)
    with ZipFile(PRIOR / "source-overlay.zip") as archive:
        files = {name: archive.read(name) for name in manifest["lane_inputs"]}
    assert {name: digest(raw) for name, raw in files.items()} == manifest["lane_inputs"]
    for name, item in delta["files"].items():
        raw = (correction.parent / name).read_bytes()
        assert digest(raw) == item["sha256"] != manifest["effective_source_inputs"].get(name)
        files[name] = raw
    files = {name: raw for name, raw in files.items() if digest(raw) != baseline.get(name)}
    outputs = {name: digest(raw) for name, raw in sorted(files.items())}
    assert {**baseline, **outputs} == {**manifest["effective_source_inputs"], **{name: item["sha256"] for name, item in delta["files"].items()}}
    key = digest(json.dumps(outputs, sort_keys=True).encode())[:16]
    frozen = HERE / "integrated-inputs" / key
    for name, raw in files.items():
        freeze(frozen / "lane" / name, raw)
    for name, proof in {"lane.json": {"files": list(outputs), "layout_changes": False},
                        "composition.json": {"parent_exe_sha256": PARENT_SHA,
                            "diagnosed_texture_candidate_sha256": PRIOR_SHA, "diagnosed_archive_sha256": verified["archive_sha256"],
                            "scheduling_correction_sha256": digest(correction.read_bytes()), "effective_lane_sha256": outputs,
                            "recompiled_units": sorted(manifest["compile"])}}.items():
        freeze(frozen / name, (json.dumps(proof, indent=2) + "\n").encode())
    freeze(HERE / "build_candidate.py", (PRIOR / "build_candidate.py").read_bytes())
    print(frozen)


if __name__ == "__main__":
    main()
