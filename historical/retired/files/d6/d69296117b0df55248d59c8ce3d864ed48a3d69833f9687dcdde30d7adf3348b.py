"""Stage the reviewed finite buffer and mirror packet on the accepted placed frontier."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path, PurePosixPath
import runpy


HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
RULES = runpy.run_path(str(HERE / "candidate_on_12g.py"))
PARENT = BUILD / "resource-core-hybrid-canonical-frontier-on-inline"
PARENT_SHA = "8ef0d12d0bdfb90e189056aaa3c9ac21d662f7ddf6a0df53d6fef7684568ead5"
OUT = BUILD / "resource-core-hybrid-finite-mirror-on-frontier"
PREVIOUS = BUILD / "resource-core-hybrid-finite-mirror-on-inline"
SCOPE = "finite-mirror-on-12g"


def hash_of(raw):
    return sha256(raw).hexdigest()


def stage(delta, out):
    verified = json.loads((PARENT / "verified-build.json").read_bytes())
    original = (PARENT / "input-manifest.json").read_bytes()
    assert verified["sha256"] == PARENT_SHA and hash_of(original) == verified["input_manifest_sha256"]
    assert hash_of((PARENT / "source-overlay.zip").read_bytes()) == verified["archive_sha256"]
    parent = json.loads(original)["effective_source_inputs"]
    proposal = delta.read_bytes()
    spec = json.loads(proposal)
    assert spec["parent_exe_sha256"] == PARENT_SHA and not spec["layout_changes"]
    oven = (PREVIOUS / "build_candidate.py").read_text(encoding="utf-8")
    swap = RULES["once"]
    oven = swap(oven, 'BASELINE = OUT / "baseline-ef94128e"',
        'FRONTIER_PARENT = OUT.parent / "resource-core-hybrid-canonical-frontier-on-inline"\n'
        f'FRONTIER_SHA = {PARENT_SHA!r}\nFRONTIER_INPUT = {verified["input_manifest_sha256"]!r}\n'
        f'FRONTIER_ARCHIVE = {verified["archive_sha256"]!r}\nBASELINE = OUT / "baseline-8ef0d12d"')
    substitutions = {
        '    with ZipFile(INLINE_PARENT / "source-overlay.zip") as archive:':
            '    with ZipFile(FRONTIER_PARENT / "source-overlay.zip") as archive:',
        '{"exe_sha256": INLINE_SHA, "inputs": expected}': '{"exe_sha256": FRONTIER_SHA, "inputs": expected}',
        '    check_runnable(INLINE_PARENT, INLINE_SHA)': '    check_runnable(FRONTIER_PARENT, FRONTIER_SHA)',
        '{"parent": INLINE_SHA, "lane": lane,': '{"parent": FRONTIER_SHA, "lane": lane,',
        '"parent_exe_sha256": INLINE_SHA, "artifact_root"': '"parent_exe_sha256": FRONTIER_SHA, "artifact_root"',
        '"parent_input_manifest_sha256": INLINE_INPUT,': '"parent_input_manifest_sha256": FRONTIER_INPUT,',
        'inline uniform baseline {INLINE_SHA[:8]}': 'placed frontier baseline {FRONTIER_SHA[:8]}',
        '        INLINE_SHA, INLINE_INPUT, INLINE_ARCHIVE, LATEST_SHA)\n    control =':
            '        INLINE_SHA, INLINE_INPUT, INLINE_ARCHIVE, LATEST_SHA)\n'
            '    previous, ordered, linked = verify_previous(hybrid, linked, ordered, FRONTIER_PARENT,\n'
            '        FRONTIER_SHA, FRONTIER_INPUT, FRONTIER_ARCHIVE, INLINE_SHA)\n    control =',
    }
    for before, after in substitutions.items():
        oven = swap(oven, before, after)
    freeze = RULES["freeze"]
    freeze(out / "build_candidate.py", oven.encode())
    changed = {name: item["sha256"] for name, item in sorted(spec["files"].items())}
    key = hash_of(json.dumps(changed, sort_keys=True).encode())[:16]
    snapshot = out / "integrated-inputs" / key
    units = RULES["SCOPES"][SCOPE]
    for name, expected in changed.items():
        relative = PurePosixPath(name)
        assert relative.parent == PurePosixPath("runtime") and relative.suffix in {".c", ".h", ".inc"}
        if relative.suffix == ".c":
            assert relative.name in units
        elif name in parent:
            assert name in RULES["PRIVATE"][SCOPE]
        data = (delta.parent / name).read_bytes()
        assert hash_of(data) == expected and expected != parent.get(name)
        freeze(snapshot / "lane" / name, data)
    proofs = {"lane.json": {"files": list(changed), "layout_changes": False},
              "composition.json": {"parent_exe_sha256": PARENT_SHA, "parent_input_manifest_sha256": verified["input_manifest_sha256"],
                  "scope_source_sha256": hash_of(proposal), "effective_lane_sha256": changed, "compile_units": sorted(units)}}
    for name, proof in proofs.items():
        freeze(snapshot / name, (json.dumps(proof, indent=2) + "\n").encode())
    print(snapshot)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("--ordered", action="store_true", help="keep the reviewed direct-source order closure isolated")
    args = parser.parse_args()
    stage(args.manifest, BUILD / "resource-core-hybrid-finite-mirror-ordered" if args.ordered else OUT)
