"""Build the final typed-table part retirement delta directly on accepted 60e."""
from argparse import ArgumentParser
from hashlib import file_digest, sha256
import json
from pathlib import Path
import re
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
PREVIOUS = HERE.parent / "resource-core-hybrid-12d"
BASE = HERE.parent / "resource-core-hybrid-budget-on-device"
SCENE = HERE.parent / "resource-core-hybrid-scene-parts"
PREVIOUS_SHA = "a186fd3108e04da64fd24066577d6de047428a3267683bb0c6e4045118459f9d"
BASE_SHA = "60e58dbbf16e7ca52022b628bfac5e01dc862aca375b563f18399ffc38b3ddb1"
SCENE_SHA = "5eb80e97f08581b84a4e54501f5760c74963413143550adab1f9a5f1547ae54b"
SCENE_INPUT_SHA = "68b1374497e2e774ea1db519f3bab4658a7e7ba43af2ccc4846a18df64fdf7bc"
SCENE_ARCHIVE_SHA = "775dc1db1009247f993da7bae19ca0fe743a7c426f76d49199a6958e89c454a2"
DELTA = {"vk.h", "vk_exec.c", "vk_exec.h", "vk_exec_draw.c", "vk_memory.c", "vk_native_output_texture.inc",
         "vk_present_source_texture.inc", "vk_sync.c", "vk_texture_lifetime.h", "vk_texture_uses.h",
         "texture_table_draw.inc", "texture_table_sample.inc", "texture_table_view_hold.inc", "vk_texture.c",
         "vk_texture_table.h"}


def read(path):
    return json.loads(path.read_bytes())


def hashed(data):
    return sha256(data).hexdigest()


def sha(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def freeze(path, data):
    path.parent.mkdir(exist_ok=True, parents=True)
    if path.exists() and path.read_bytes() != data:
        raise ValueError(f"Frozen texture table input changed: {path}")
    path.write_bytes(data)


def stage_on_scene(composition):
    assert composition.is_relative_to(HERE)
    delta = read(composition)
    assert delta["parent_exe_sha256"] == SCENE_SHA and delta["layout_changes"] is False
    pins = read(SCENE / "verified-build.json")
    assert pins["sha256"] == SCENE_SHA and pins["parent_exe_sha256"] == BASE_SHA
    assert sha(SCENE / "input-manifest.json") == pins["input_manifest_sha256"] == SCENE_INPUT_SHA
    assert sha(SCENE / "source-overlay.zip") == pins["archive_sha256"] == SCENE_ARCHIVE_SHA
    baseline = read(SCENE / "input-manifest.json")["effective_source_inputs"]
    files = {}
    for name, item in delta["files"].items():
        assert re.fullmatch(r"runtime/[a-z0-9_]+\.(?:c|h|inc)", name)
        raw = (composition.parent / "composition" / name).read_bytes()
        assert hashed(raw) == item["sha256"] != baseline.get(name)
        files[name] = raw
    available = set(read(PREVIOUS / "input-manifest.json")["compile"])
    direct = {Path(name).name for name in files if name.endswith(".c")}
    assert direct <= available
    units = sorted(direct | {"vk_exec_xfer.c", "vk_backend.c", "vk_usnap.c"})
    outputs = {name: hashed(raw) for name, raw in sorted(files.items())}
    key = hashed(json.dumps(outputs, sort_keys=True).encode())[:16]
    frozen = HERE / "integrated-inputs" / key
    for name, raw in files.items():
        freeze(frozen / "lane" / name, raw)
    for name, value in {"lane.json": {"files": list(outputs), "layout_changes": False},
                       "composition.json": {"parent_exe_sha256": SCENE_SHA,
                           "parent_source_archive_sha256": SCENE_ARCHIVE_SHA, "parent_input_manifest_sha256": SCENE_INPUT_SHA,
                           "earlier_remap_diagnostic_sha256": PREVIOUS_SHA, "combined_composition_sha256": sha(composition),
                           "effective_lane_sha256": outputs, "recompiled_units": units}}.items():
        freeze(frozen / name, (json.dumps(value, indent=2) + "\n").encode())
    recipe = (PREVIOUS / "build_candidate.py").read_text(encoding="utf-8")
    recipe = recipe.replace('BASELINE = OUT / "baseline-60e58dbb"',
        'SCENE_PARENT = OUT.parent / "resource-core-hybrid-scene-parts"\n'
        f'SCENE_PARENT_SHA = {SCENE_SHA!r}\nSCENE_PARENT_INPUT = {SCENE_INPUT_SHA!r}\n'
        f'SCENE_PARENT_ARCHIVE = {SCENE_ARCHIVE_SHA!r}\nBASELINE = OUT / "baseline-5eb80e97"', 1)
    a, z = recipe.index("NATIVE_UNITS = "), recipe.index("\nOPTIONAL_UNITS")
    recipe = recipe[:a] + "NATIVE_UNITS = {" + ', '.join(json.dumps(n) for n in units) + "}" + recipe[z:]
    recipe = recipe.replace("NATIVE_PRIVATE = {", "NATIVE_PRIVATE = {\n    " +
        ', '.join(json.dumps(name) for name in sorted(files) if not name.endswith(".c")) + ",", 1)
    replacements = {
        'with ZipFile(PREVIOUS / "source-overlay.zip") as archive:':
            'with ZipFile(SCENE_PARENT / "source-overlay.zip") as archive:',
        '{"exe_sha256": PREVIOUS_SHA, "inputs": expected}': '{"exe_sha256": SCENE_PARENT_SHA, "inputs": expected}',
        '    check_runnable(PREVIOUS, PREVIOUS_SHA)': '    check_runnable(SCENE_PARENT, SCENE_PARENT_SHA)',
        '{"parent": PREVIOUS_SHA, "lane": lane,': '{"parent": SCENE_PARENT_SHA, "lane": lane,',
        '"parent_exe_sha256": PREVIOUS_SHA, "artifact_root"': '"parent_exe_sha256": SCENE_PARENT_SHA, "artifact_root"',
        '"parent_input_manifest_sha256": PREVIOUS_MANIFEST_SHA': '"parent_input_manifest_sha256": SCENE_PARENT_INPUT',
        '    control = previous["baseline_link_control"]\n':
            '    previous, ordered, linked = verify_previous(hybrid, linked, ordered, SCENE_PARENT,\n'
            '        SCENE_PARENT_SHA, SCENE_PARENT_INPUT, SCENE_PARENT_ARCHIVE, PREVIOUS_SHA)\n'
            '    control = previous["baseline_link_control"]\n',
        '{PREVIOUS_SHA[:8]} with {len(effective)} source inputs': '{SCENE_PARENT_SHA[:8]} with {len(effective)} source inputs',
    }
    for old, new in replacements.items():
        assert recipe.count(old) == 1, old
        recipe = recipe.replace(old, new, 1)
    (HERE / "build_candidate.py").write_text(recipe, encoding="utf-8", newline="\n")
    print(frozen)


def stage(correction):
    assert correction.is_relative_to(HERE)
    receipts = [read(path / "verified-build.json") for path in (BASE, PREVIOUS)]
    for leaf, receipt, expected in zip((BASE, PREVIOUS), receipts, (BASE_SHA, PREVIOUS_SHA), strict=True):
        assert receipt["sha256"] == expected and receipt["exe_sha256"] == expected
        assert sha(leaf / "input-manifest.json") == receipt["input_manifest_sha256"]
        assert sha(leaf / "source-overlay.zip") == receipt["archive_sha256"]
    base, previous = [read(path / "input-manifest.json") for path in (BASE, PREVIOUS)]
    assert previous["parent_exe_sha256"] == BASE_SHA and previous["sha256"] == PREVIOUS_SHA
    assert previous["parent_input_manifest_sha256"] == receipts[0]["input_manifest_sha256"]
    delta_path = correction / "composition-manifest.json"
    delta = read(delta_path)
    assert delta["parent_exe_sha256"] == PREVIOUS_SHA and delta.get("layout_changes", False) is False
    assert set(delta["files"]) == {"runtime/" + name for name in DELTA}
    with ZipFile(PREVIOUS / "source-overlay.zip") as archive:
        files = {name: archive.read(name) for name in previous["lane_inputs"]}
    assert {name: hashed(raw) for name, raw in files.items()} == previous["lane_inputs"]
    for name, proof in delta["files"].items():
        raw = (correction / name).read_bytes()
        assert hashed(raw) == proof["sha256"]
        files[name] = raw
    baseline = base["effective_source_inputs"]
    files = {name: raw for name, raw in files.items() if hashed(raw) != baseline.get(name)}
    outputs = {name: hashed(data) for name, data in sorted(files.items())}
    delta_digests = {name: proof["sha256"] for name, proof in delta["files"].items()}
    assert {**baseline, **outputs} == {**previous["effective_source_inputs"], **delta_digests}
    key = hashed(json.dumps(outputs, sort_keys=True).encode())[:16]
    frozen = HERE / "integrated-inputs" / key
    for name, data in files.items():
        freeze(frozen / "lane" / name, data)
    for name, value in {"lane.json": {"files": list(outputs), "layout_changes": False},
                       "composition.json": {"parent_exe_sha256": BASE_SHA, "remap_source_exe_sha256": PREVIOUS_SHA,
                       "remap_source_input_sha256": receipts[1]["input_manifest_sha256"],
                       "remap_source_archive_sha256": receipts[1]["archive_sha256"],
                       "retirement_manifest_sha256": sha(delta_path), "effective_lane_sha256": outputs,
                       "recompiled_units": sorted(previous["compile"])}}.items():
        freeze(frozen / name, (json.dumps(value, indent=2) + "\n").encode())
    recipe = (PREVIOUS / "build_candidate.py").read_text(encoding="utf-8")
    anchor = "NATIVE_PRIVATE = {"
    assert recipe.count(anchor) == 1
    additions = ', '.join(json.dumps("runtime/" + name) for name in sorted(DELTA) if not name.endswith(".c"))
    recipe = recipe.replace(anchor, anchor + "\n    " + additions + ",", 1)
    (HERE / "build_candidate.py").write_text(recipe, encoding="utf-8", newline="\n")
    print(frozen)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("composition", type=Path)
    args = parser.parse_args()
    composition = args.composition.resolve(strict=True)
    if composition.is_file():
        stage_on_scene(composition)
    else:
        stage(composition)
