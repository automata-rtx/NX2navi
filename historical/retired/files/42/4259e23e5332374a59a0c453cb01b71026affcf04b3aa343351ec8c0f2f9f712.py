"""Stage separate captured-input candidates on the accepted 72c6 checkpoint."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path, PurePosixPath


BUILD = Path(__file__).resolve().parents[1]
PARENT = BUILD / "resource-core-hybrid-12g"
PARENT_SHA = "72c6b93db1d23c2defcdcf4dd2ff78f1529aa24ba33fb8521a50fa58a0260795"
SCOPES = {
    "inline-on-12g": {"vk_exec_draw.c", "vk_memory.c", "vk_texture.c"},
    "finite-on-12g": {"resource_command_effects.c", "vk_exec_draw.c"},
    "finite-mirror-on-12g": {"memory.c", "resource_command_effects.c", "vk_exec_draw.c", "vk_exec_xfer.c", "vk_memory.c", "vk_sync.c", "vk_texture.c"},
    "canonical-frontier-on-12g": {"nvn_api_cmd.c", "resource_command_effects.c", "resource_core_registry.c", "vk_backend.c",
        "vk_exec.c", "vk_exec_draw.c", "vk_exec_xfer.c", "vk_memory.c", "vk_sync.c", "vk_texture.c", "vk_usnap.c"},
}
PRIVATE = {
    "inline-on-12g": {"runtime/vk_regular_device_buffer.h", "runtime/vk_regular_device_memory.inc", "runtime/vk_texture_uses.h"},
    "finite-on-12g": {"runtime/resource_command_effects.h", "runtime/vk_regular_device_buffer.h", "runtime/vk_regular_device_draw.inc"},
    "finite-mirror-on-12g": {"runtime/resource_command_effects.h", "runtime/vk_inline_uniform_draw.inc", "runtime/vk_regular_buffer.h",
        "runtime/vk_regular_device_buffer.h", "runtime/vk_regular_device_draw.inc", "runtime/vk_regular_device_memory.inc",
        "runtime/vk_regular_device_result.inc", "runtime/vk_texture_lifetime.h", "runtime/vk_texture_uses.h"},
    "canonical-frontier-on-12g": {"runtime/resource_core_registry.h", "runtime/resource_command_effects.h", "runtime/vk.h",
        "runtime/vk_native_custody.h", "runtime/vk_native_custody_memory.inc", "runtime/vk_native_image_plane.h",
        "runtime/vk_native_image_plane_memory.inc", "runtime/vk_texture_uses.h"},
}


def digest(raw):
    return sha256(raw).hexdigest()


def once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Candidate recipe seam is no longer exact: {old}")
    return source.replace(old, new, 1)


def freeze(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists():
        if path.read_bytes() != data:
            raise ValueError(f"Frozen build assembly differs: {path}")
    else:
        path.write_bytes(data)


def stage(name, delta=None):
    out = BUILD / ("resource-core-hybrid-" + name)
    verified = json.loads((PARENT / "verified-build.json").read_bytes())
    raw = (PARENT / "input-manifest.json").read_bytes()
    assert verified["sha256"] == PARENT_SHA and digest(raw) == verified["input_manifest_sha256"]
    assert digest((PARENT / "source-overlay.zip").read_bytes()) == verified["archive_sha256"]
    upstream = json.loads(raw)
    recipe = (PARENT / "build_candidate.py").read_text(encoding="utf-8")
    a, z = recipe.index("NATIVE_UNITS = "), recipe.index("\nNATIVE_PRIVATE = ")
    units = ", ".join(map(repr, sorted(SCOPES[name])))
    recipe = recipe[:a] + "NATIVE_UNITS = {" + units + "}\nOPTIONAL_UNITS = set()" + recipe[z:]
    recipe = once(recipe, 'BASELINE = OUT / "baseline-5eb80e97"',
        'LATEST_PARENT = OUT.parent / "resource-core-hybrid-12g"\n'
        f'LATEST_SHA = {PARENT_SHA!r}\nLATEST_INPUT = {verified["input_manifest_sha256"]!r}\n'
        f'LATEST_ARCHIVE = {verified["archive_sha256"]!r}\nBASELINE = OUT / "baseline-72c6b93d"')
    recipe = once(recipe, "NATIVE_PRIVATE = {", "NATIVE_PRIVATE = {\n    " + ", ".join(map(repr, sorted(PRIVATE[name]))) + ",")
    recipe = once(recipe, '    with ZipFile(SCENE_PARENT / "source-overlay.zip") as archive:',
                           '    with ZipFile(LATEST_PARENT / "source-overlay.zip") as archive:')
    recipe = once(recipe, '{"exe_sha256": SCENE_PARENT_SHA, "inputs": expected}', '{"exe_sha256": LATEST_SHA, "inputs": expected}')
    recipe = once(recipe, '    check_runnable(SCENE_PARENT, SCENE_PARENT_SHA)', '    check_runnable(LATEST_PARENT, LATEST_SHA)')
    recipe = once(recipe, '{"parent": SCENE_PARENT_SHA, "lane": lane,', '{"parent": LATEST_SHA, "lane": lane,')
    recipe = once(recipe, '"parent_exe_sha256": SCENE_PARENT_SHA, "artifact_root"', '"parent_exe_sha256": LATEST_SHA, "artifact_root"')
    recipe = once(recipe, '"parent_input_manifest_sha256": SCENE_PARENT_INPUT,', '"parent_input_manifest_sha256": LATEST_INPUT,')
    recipe = once(recipe, '        SCENE_PARENT_SHA, SCENE_PARENT_INPUT, SCENE_PARENT_ARCHIVE, PREVIOUS_SHA)\n    control =',
        '        SCENE_PARENT_SHA, SCENE_PARENT_INPUT, SCENE_PARENT_ARCHIVE, PREVIOUS_SHA)\n'
        '    previous, ordered, linked = verify_previous(hybrid, linked, ordered, LATEST_PARENT,\n'
        '        LATEST_SHA, LATEST_INPUT, LATEST_ARCHIVE, SCENE_PARENT_SHA)\n    control =')
    recipe = once(recipe, 'prefix-retired named texture table baseline {SCENE_PARENT_SHA[:8]}', 'named texture table baseline {LATEST_SHA[:8]}')
    freeze(out / "build_candidate.py", recipe.encode())
    if not delta:
        print(out / "build_candidate.py")
        return

    spec_raw = delta.read_bytes()
    spec = json.loads(spec_raw)
    assert spec["parent_exe_sha256"] == PARENT_SHA and spec.get("layout_changes", False) is False
    effective = upstream["effective_source_inputs"]
    changes = {name: value["sha256"] for name, value in sorted(spec["files"].items())}
    assert {PurePosixPath(name).name for name in changes if name.endswith(".c")} <= SCOPES[name]
    key = digest(json.dumps(changes, sort_keys=True).encode())[:16]
    snapshot = out / "integrated-inputs" / key
    for member, expected in changes.items():
        relative = PurePosixPath(member)
        assert relative.parent == PurePosixPath("runtime") and relative.suffix in {".c", ".h", ".inc"}
        src = (delta.parent / member) if (delta.parent / member).is_file() else delta.parent / "lane" / member
        raw = src.read_bytes()
        assert digest(raw) == expected and expected != effective.get(member)
        if member in effective and relative.suffix != ".c":
            assert member in PRIVATE[name]
        freeze(snapshot / "lane" / member, raw)
    proofs = {"lane.json": {"files": list(changes), "layout_changes": False},
              "composition.json": {"parent_exe_sha256": PARENT_SHA, "parent_input_manifest_sha256": verified["input_manifest_sha256"],
                  "scope_source_sha256": digest(spec_raw), "effective_lane_sha256": changes, "compile_units": sorted(SCOPES[name])}}
    for member, proof in proofs.items():
        freeze(snapshot / member, (json.dumps(proof, indent=2) + "\n").encode())
    print(snapshot)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("scope", choices=sorted(SCOPES))
    parser.add_argument("--delta", type=Path)
    args = parser.parse_args()
    stage(args.scope, args.delta)
