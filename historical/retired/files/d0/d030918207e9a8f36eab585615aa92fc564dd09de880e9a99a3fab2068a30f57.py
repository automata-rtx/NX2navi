"""Derive the placed-image verifier from the pinned 75b transfer recipe."""
from hashlib import sha256
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / "resource-core-hybrid-transfer-resolved"
PINS = {
    "sha256": "75b7499aa1a56d1d5527583567550f23eef403ddbe99532a9d16021c2b6f55b4",
    "archive_sha256": "1551ace4761516913f0bdff301f1ad995aa66d14aa926ea6ce0712bfb00409aa",
    "input_manifest_sha256": "185b227366bba985afe270bd31dee8f2d05a5bfc59213572af3328ef1c3cde7b",
}
UNITS = {"resource_core_registry.c", "vk_exec.c", "vk_exec_draw.c", "vk_exec_xfer.c", "vk_memory.c", "vk_texture.c"}


def once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Unexpected captured recipe anchor {old!r}")
    return source.replace(old, new, 1)


def snapshot(root):
    proof = json.loads((root / "composed.json").read_bytes())
    root_lane = (root / "lane.json").read_bytes()
    outputs = proof["output_sha256"]
    if proof["parent"] != PINS["sha256"] or set(outputs) != set(json.loads(root_lane)["files"]):
        raise ValueError("Unexpected placed-image source or parent")
    key = sha256(json.dumps(outputs, sort_keys=True).encode()).hexdigest()[:16]
    frozen = HERE / "integrated-inputs" / key
    payloads = {name: (root / "lane" / name).read_bytes() for name in outputs}
    if {name: sha256(raw).hexdigest() for name, raw in payloads.items()} != outputs:
        raise ValueError("A placed-image input changed during snapshot")
    for name, raw in {"lane.json": root_lane, "composition.json": json.dumps({
            "parent_exe_sha256": PINS["sha256"], "effective_lane_sha256": outputs,
            "inputs": proof["input_sha256"], "recompiled_units": sorted(UNITS),
        }, indent=2).encode(), **{"lane/" + name: data for name, data in payloads.items()}}.items():
        path = frozen / name
        path.parent.mkdir(exist_ok=True, parents=True)
        if path.exists() and path.read_bytes() != raw:
            raise ValueError(f"Immutable snapshot changed: {name}")
        path.write_bytes(raw)
    return frozen


def prepare():
    proof = json.loads((PARENT / "verified-build.json").read_bytes())
    if {name: proof[name] for name in PINS} != PINS:
        raise ValueError("Transfer checkpoint drifted")
    recipe = (PARENT / "build_candidate.py").read_text(encoding="utf-8")
    recipe = once(recipe, 'BASELINE = OUT / "baseline-60e58dbb"', 'BASELINE = OUT / "baseline-75b7499a"')
    recipe = once(recipe, 'BASELINE = OUT / "baseline-75b7499a"',
                  'TRANSFER_RESOLVED = OUT.parent / "resource-core-hybrid-transfer-resolved"\n'
                  f'TRANSFER_RESOLVED_SHA = {PINS["sha256"]!r}\n'
                  f'TRANSFER_RESOLVED_MANIFEST_SHA = {PINS["input_manifest_sha256"]!r}\n'
                  f'TRANSFER_RESOLVED_ARCHIVE_SHA = {PINS["archive_sha256"]!r}\n'
                  'BASELINE = OUT / "baseline-75b7499a"')
    recipe = once(recipe, 'NATIVE_UNITS = {"vk_exec_xfer.c", "vk_memory.c", "vk_texture.c"}',
                  'NATIVE_UNITS = {' + ', '.join(json.dumps(name) for name in sorted(UNITS)) + '}')
    recipe = once(recipe, 'with ZipFile(PREVIOUS / "source-overlay.zip") as archive:',
                  'with ZipFile(TRANSFER_RESOLVED / "source-overlay.zip") as archive:')
    recipe = once(recipe, '    control = previous["baseline_link_control"]\n',
                  '    previous, ordered, linked = verify_previous(hybrid, linked, ordered, TRANSFER_RESOLVED,\n'
                  '        TRANSFER_RESOLVED_SHA, TRANSFER_RESOLVED_MANIFEST_SHA, TRANSFER_RESOLVED_ARCHIVE_SHA, PREVIOUS_SHA)\n'
                  '    control = previous["baseline_link_control"]\n')
    recipe = once(recipe, '"parent_exe_sha256": PREVIOUS_SHA, "artifact_root"',
                  '"parent_exe_sha256": TRANSFER_RESOLVED_SHA, "artifact_root"')
    recipe = once(recipe, '"parent_input_manifest_sha256": PREVIOUS_MANIFEST_SHA,',
                  '"parent_input_manifest_sha256": TRANSFER_RESOLVED_MANIFEST_SHA,')
    recipe = once(recipe, '{"exe_sha256": PREVIOUS_SHA, "inputs": expected}',
                  '{"exe_sha256": TRANSFER_RESOLVED_SHA, "inputs": expected}')
    recipe = once(recipe, 'retained direct texture-transfer baseline {PREVIOUS_SHA[:8]}',
                  'resolved native transfer baseline {TRANSFER_RESOLVED_SHA[:8]}')
    recipe = once(recipe, 'Build original recorded buffer bindings and index uses on the accepted sampler publication checkpoint.',
                  'Build native pool-bound image placement and ordered contents on the pinned transfer checkpoint.')
    (HERE / "build_candidate.py").write_text(recipe, encoding="utf-8", newline="\n")
    print(snapshot(HERE / "provisional-content-75b7499a"))


if __name__ == "__main__":
    prepare()
