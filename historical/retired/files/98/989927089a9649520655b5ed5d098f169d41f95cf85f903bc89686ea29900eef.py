"""Build the verified ordinary texture-table lifetime correction on the accepted scene parent."""
from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
EARLIER = HERE.parent / "resource-core-hybrid-12e"
EARLIER_SHA = "fee6fda739b5e5b9115bdfb8e0b169992051efe017ee59dde3d0df5e63f8239d"
EARLIER_ARCHIVE = "49d70122641b403f3b7c51d46e5feddf75e538d7887b810e6edff47bd16894bc"
EARLIER_INPUT = "142fb502ed0ce2ec8f7d5dcd4b3b0109e0074f6ec61779212518f5826fd046cd"
SCENE = HERE.parent / "resource-core-hybrid-scene-parts"
SCENE_SHA = "5eb80e97f08581b84a4e54501f5760c74963413143550adab1f9a5f1547ae54b"
DELTA = {"runtime/vk_exec_draw.c", "runtime/vk_texture.c", "runtime/texture_table_sample.inc"}


def digest(data):
    return sha256(data).hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def freeze(path, raw):
    path.parent.mkdir(exist_ok=True, parents=True)
    if path.exists() and path.read_bytes() != raw:
        raise ValueError(f"Frozen born-as-existing texture source changed: {path}")
    path.write_bytes(raw)


def main():
    verified = read(EARLIER / "verified-build.json")
    assert verified["sha256"] == EARLIER_SHA and verified["parent_exe_sha256"] == SCENE_SHA
    assert digest((EARLIER / "source-overlay.zip").read_bytes()) == verified["archive_sha256"] == EARLIER_ARCHIVE
    recorded = (EARLIER / "input-manifest.json").read_bytes()
    assert digest(recorded) == verified["input_manifest_sha256"] == EARLIER_INPUT
    manifest = json.loads(recorded)
    assert manifest["sha256"] == EARLIER_SHA
    assert read(SCENE / "verified-build.json")["sha256"] == SCENE_SHA
    scene = read(SCENE / "input-manifest.json")["effective_source_inputs"]
    correct = EARLIER / "followup-source"
    correction = read(correct / "composition-manifest.json")
    assert correction["parent_exe_sha256"] == EARLIER_SHA and set(correction["files"]) == DELTA
    with ZipFile(EARLIER / "source-overlay.zip") as archive:
        files = {name: archive.read(name) for name in manifest["lane_inputs"]}
    assert {name: digest(data) for name, data in files.items()} == manifest["lane_inputs"]
    for name, item in correction["files"].items():
        data = (correct / name).read_bytes()
        assert digest(data) == item["sha256"] != manifest["effective_source_inputs"].get(name)
        files[name] = data
    files = {name: data for name, data in files.items() if digest(data) != scene.get(name)}
    outputs = {name: digest(data) for name, data in sorted(files.items())}
    assert {**scene, **outputs} == {**manifest["effective_source_inputs"],
                                  **{name: item["sha256"] for name, item in correction["files"].items()}}
    key = digest(json.dumps(outputs, sort_keys=True).encode())[:16]
    frozen = HERE / "integrated-inputs" / key
    for name, raw in files.items():
        freeze(frozen / "lane" / name, raw)
    for name, proof in {"lane.json": {"files": list(outputs), "layout_changes": False},
                        "composition.json": {"parent_exe_sha256": SCENE_SHA,
                            "earlier_scene_retirement_diagnostic": EARLIER_SHA, "earlier_archive_sha256": EARLIER_ARCHIVE,
                            "followup_manifest_sha256": digest((correct / "composition-manifest.json").read_bytes()),
                            "effective_lane_sha256": outputs, "recompiled_units": sorted(manifest["compile"])}}.items():
        freeze(frozen / name, (json.dumps(proof, indent=2) + "\n").encode())
    recipe = (EARLIER / "build_candidate.py").read_bytes()
    freeze(HERE / "build_candidate.py", recipe)
    print(frozen)


if __name__ == "__main__":
    main()
