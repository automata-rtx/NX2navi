"""Verify and prepare the exact successor source layers after the inline candidate."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path, PurePosixPath
import runpy
import subprocess
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
EXACT = runpy.run_path(str(HERE / "candidate_on_12g.py"))
LATEST = BUILD / "resource-core-hybrid-inline-on-12g"
LATEST_SHA = "ef94128e180f40d989fec9babddf94ec9d88fe3a31ab100839a4fa762438718f"
SCOPES = {"canonical-frontier": "canonical-frontier-on-12g", "finite": "finite-on-12g", "finite-mirror": "finite-mirror-on-12g"}


def pin(root, expected):
    verified = json.loads((root / "verified-build.json").read_bytes())
    assert verified["sha256"] == expected
    raw = (root / "input-manifest.json").read_bytes()
    assert sha256(raw).hexdigest() == verified["input_manifest_sha256"]
    assert sha256((root / "source-overlay.zip").read_bytes()).hexdigest() == verified["archive_sha256"]
    return verified, json.loads(raw)


def merge_member(name, prior, latest, lane, evidence_dir):
    if prior == latest:
        return lane
    if prior == lane or lane == latest:
        return latest
    stem = PurePosixPath(name).name
    root = evidence_dir / stem
    root.mkdir(exist_ok=True, parents=True)
    paths = [root / member for member in ("accepted-inline", "original-72c", "proposed-lane")]
    for path, raw in zip(paths, (latest, prior, lane), strict=True):
        path.write_bytes(raw.replace(b"\r\n", b"\n"))
    result = subprocess.run(["git", "merge-file", "--diff3", "-p", *map(str, paths)], capture_output=True)
    if result.returncode:
        conflict = root / "conflict.diff3"
        conflict.write_bytes(result.stdout)
        raise ValueError(f"Need source-owner review for overlapping runtime edits: {conflict}")
    return result.stdout


def main(scope, source):
    parent, latest = pin(LATEST, LATEST_SHA)
    base_path = EXACT["PARENT"]
    base, original = pin(base_path, EXACT["PARENT_SHA"])
    assert parent["parent_exe_sha256"] == base["sha256"]
    out = BUILD / f"resource-core-hybrid-{scope}-on-inline"
    cfg = json.loads(source.read_bytes())
    assert cfg["parent_exe_sha256"] in {base["sha256"], parent["sha256"]} and not cfg.get("layout_changes", False)
    outputs = {}
    with ZipFile(base_path / "source-overlay.zip") as archive_base, ZipFile(LATEST / "source-overlay.zip") as archive_latest:
        for member, info in sorted(cfg["files"].items()):
            rel = PurePosixPath(member)
            assert rel.parent == PurePosixPath("runtime") and rel.suffix in {".c", ".inc", ".h"}
            path = source.parent / member
            if not path.is_file():
                path = source.parent / "lane" / member
            changed = path.read_bytes()
            assert sha256(changed).hexdigest() == info["sha256"]
            original_hash = original["effective_source_inputs"].get(member)
            latest_hash = latest["effective_source_inputs"].get(member)
            if cfg["parent_exe_sha256"] == base["sha256"] and original_hash != latest_hash:
                if original_hash is None or latest_hash is None:
                    raise ValueError(f"Unresolved coincident source addition or removal: {member}")
                before = archive_base.read(member) if member in original["source_overlay"] else \
                    (LATEST / "baseline-72c6b93d" / member).read_bytes()
                after = archive_latest.read(member)
                assert sha256(before).hexdigest() == original_hash and sha256(after).hexdigest() == latest_hash
                changed = merge_member(member, before, after, changed, out / "merge-inputs")
            if sha256(changed).hexdigest() != latest_hash:
                outputs[member] = changed
    hashes = {name: sha256(raw).hexdigest() for name, raw in outputs.items()}
    key = sha256(json.dumps(hashes, sort_keys=True).encode()).hexdigest()[:16]
    snap = out / "integrated-inputs" / key
    for member, raw in outputs.items():
        EXACT["freeze"](snap / "lane" / member, raw)
    for member, proof in {"lane.json": {"files": list(outputs), "layout_changes": False},
        "composition.json": {"parent_exe_sha256": LATEST_SHA, "parent_input_manifest_sha256": parent["input_manifest_sha256"],
            "base_exe_sha256": base["sha256"], "scope_source_sha256": sha256(source.read_bytes()).hexdigest(),
            "effective_lane_sha256": hashes, "compile_units": sorted(EXACT["SCOPES"][SCOPES[scope]])}}.items():
        EXACT["freeze"](snap / member, (json.dumps(proof, indent=2) + "\n").encode())
    EXACT["stage"](SCOPES[scope])
    recipe = (BUILD / ("resource-core-hybrid-" + SCOPES[scope]) / "build_candidate.py").read_text(encoding="utf-8")
    one = EXACT["once"]
    recipe = one(recipe, 'BASELINE = OUT / "baseline-72c6b93d"',
        'INLINE_PARENT = OUT.parent / "resource-core-hybrid-inline-on-12g"\n'
        f'INLINE_SHA = {LATEST_SHA!r}\nINLINE_INPUT = {parent["input_manifest_sha256"]!r}\n'
        f'INLINE_ARCHIVE = {parent["archive_sha256"]!r}\nBASELINE = OUT / "baseline-ef94128e"')
    recipe = one(recipe, '    with ZipFile(LATEST_PARENT / "source-overlay.zip") as archive:',
                         '    with ZipFile(INLINE_PARENT / "source-overlay.zip") as archive:')
    recipe = one(recipe, '{"exe_sha256": LATEST_SHA, "inputs": expected}', '{"exe_sha256": INLINE_SHA, "inputs": expected}')
    recipe = one(recipe, '    check_runnable(LATEST_PARENT, LATEST_SHA)', '    check_runnable(INLINE_PARENT, INLINE_SHA)')
    recipe = one(recipe, '{"parent": LATEST_SHA, "lane": lane,', '{"parent": INLINE_SHA, "lane": lane,')
    recipe = one(recipe, '"parent_exe_sha256": LATEST_SHA, "artifact_root"', '"parent_exe_sha256": INLINE_SHA, "artifact_root"')
    recipe = one(recipe, '"parent_input_manifest_sha256": LATEST_INPUT,', '"parent_input_manifest_sha256": INLINE_INPUT,')
    recipe = one(recipe, '        LATEST_SHA, LATEST_INPUT, LATEST_ARCHIVE, SCENE_PARENT_SHA)\n    control =',
        '        LATEST_SHA, LATEST_INPUT, LATEST_ARCHIVE, SCENE_PARENT_SHA)\n'
        '    previous, ordered, linked = verify_previous(hybrid, linked, ordered, INLINE_PARENT,\n'
        '        INLINE_SHA, INLINE_INPUT, INLINE_ARCHIVE, LATEST_SHA)\n    control =')
    recipe = one(recipe, 'named texture table baseline {LATEST_SHA[:8]}', 'inline uniform baseline {INLINE_SHA[:8]}')
    EXACT["freeze"](out / "build_candidate.py", recipe.encode())
    print(snap)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("scope", choices=SCOPES)
    parser.add_argument("source", type=Path)
    args = parser.parse_args()
    main(args.scope, args.source)
