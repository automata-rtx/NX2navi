"""Freeze exact queue-frontier source for GPA or same-image attachment validation."""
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
MIRROR_PARENT = BUILD / "resource-core-hybrid-finite-mirror-ordered"
MIRROR_SHA = "56a6df9d698f723a84829f8c4737978e36fd55be247936ff085c55a49ae6cf98"
GPA_PARENT = BUILD / "resource-core-hybrid-finite-gpa-on-mirror"
GPA_SHA = "68f69401bc053ed05a8f4792f415accae5c5281c18ee1ab573e092eee26ef462"
FOOTPRINT_PARENT = BUILD / "resource-core-hybrid-finite-gpa-footprint"
FOOTPRINT_SHA = "011d4401f241e43216b9b2d6e027be34d690bd168048d1fa87c3b2dd4ddba0f9"
BOUND_PARENT = BUILD / "resource-core-hybrid-bound-buffer-on-footprint"
BOUND_SHA = "50ad4c9a2520771a4ac95ad5be6d26abd922e0191ca4b06e4b39f91edc4c1a20"
ARRAY_PARENT = BUILD / "resource-core-hybrid-converted-arrays"
ARRAY_SHA = "ba192f3f666e9956a26ddc7442007c95f2cace0f4ed560f4a175eaa428fe8c52"
TRANSFER_PARENT = BUILD / "resource-core-hybrid-buffer-image-on-array"
TRANSFER_SHA = "4cfab5cd108d84c4a520b3711b48f0ed72d659df12d244d2b07c6a429b8e956d"
READBACK_PARENT = BUILD / "resource-core-hybrid-native-image-readback"
READBACK_SHA = "1f2e4de674cbb808d66d2e9462980ffeae866bf8775c104c058ef45177a368c4"
MESH_PARENT = BUILD / "resource-core-hybrid-mesh-indirect-on-readback"
MESH_SHA = "24713ae8a49042396cf4741ad8707a72a399240eb3867c05c528c7d0ffb474b1"
SEGMENTS_PARENT = BUILD / "resource-core-hybrid-converted-segments-on-mesh"
SEGMENTS_SHA = "fdd563ad3a40a3a9882e25296dc8017901889d59ac4f3cbfc764a73fedd2f955"
PHYSICAL_PARENT = BUILD / "resource-core-hybrid-native-physical-guards-on-segments-buffer-output"
PHYSICAL_SHA = "9278dd81d80b2a587993485a0df0884a7ced33e760beea71c6925b820019e67c"
RESIDENT_PARENT = BUILD / "resource-core-hybrid-converted-resident-on-segments"
RESIDENT_SHA = "0645592ed40deb7d856f5a67c3a0fb09829c6d7157fb625447c5d092d330ec69"
RESIDUAL_PARENT = BUILD / "resource-core-hybrid-admission-residual-on-resident"
RESIDUAL_SHA = "938557ff80bf042289ab96929b449a578169bb093d44b83be347e4771d208708"
WRITER_PARENT = BUILD / "resource-core-hybrid-native-writer-set-on-residual"
WRITER_SHA = "0d29167f245c0521eac69a28c7f4d2df72b203af76169666ef4e5b496f5577eb"
AREA_BUFFER_PARENT = BUILD / "resource-core-hybrid-area-part-buffer-complete"
AREA_BUFFER_SHA = "d2ce226d9dc8c021937bf01deeee883b13584ba277771bb6c6cab2c004fbab47"
RECIPE = BUILD / "resource-core-hybrid-finite-mirror-ordered" / "build_candidate.py"
OUT = BUILD / "resource-core-hybrid-finite-gpa"
REQUIRED = {"vk_exec_draw.c", "vk_gpa.c", "vk_memory.c"}
PRIVATE = {"runtime/vk_gpa.h", "runtime/vk_gpa_table_binding.inc", "runtime/vk_regular_buffer.h"}


def digest(raw):
    return sha256(raw).hexdigest()


def append_parent(recipe, prior, latest, prior_label, latest_label, prior_baseline, parent_root, proof, ancestor):
    one = RULES["once"]
    sha = proof["sha256"]
    recipe = one(recipe, f'BASELINE = OUT / "baseline-{prior_baseline}"',
        f'{latest}_PARENT = OUT.parent / {parent_root.name!r}\n'
        f'{latest}_SHA = {sha!r}\n{latest}_INPUT = {proof["input_manifest_sha256"]!r}\n'
        f'{latest}_ARCHIVE = {proof["archive_sha256"]!r}\nBASELINE = OUT / "baseline-{sha[:8]}"')
    for old, new in (
        (f'    with ZipFile({prior}_PARENT / "source-overlay.zip") as archive:', f'    with ZipFile({latest}_PARENT / "source-overlay.zip") as archive:'),
        (f'{{"exe_sha256": {prior}_SHA, "inputs": expected}}', f'{{"exe_sha256": {latest}_SHA, "inputs": expected}}'),
        (f'    check_runnable({prior}_PARENT, {prior}_SHA)', f'    check_runnable({latest}_PARENT, {latest}_SHA)'),
        (f'{{"parent": {prior}_SHA, "lane": lane,', f'{{"parent": {latest}_SHA, "lane": lane,'),
        (f'"parent_exe_sha256": {prior}_SHA, "artifact_root"', f'"parent_exe_sha256": {latest}_SHA, "artifact_root"'),
        (f'"parent_input_manifest_sha256": {prior}_INPUT,', f'"parent_input_manifest_sha256": {latest}_INPUT,'),
        (f'{prior_label} {{{prior}_SHA[:8]}}', f'{latest_label} {{{latest}_SHA[:8]}}'),
        (f'        {prior}_SHA, {prior}_INPUT, {prior}_ARCHIVE, {ancestor})\n    control =',
         f'        {prior}_SHA, {prior}_INPUT, {prior}_ARCHIVE, {ancestor})\n'
         f'    previous, ordered, linked = verify_previous(hybrid, linked, ordered, {latest}_PARENT,\n'
         f'        {latest}_SHA, {latest}_INPUT, {latest}_ARCHIVE, {prior}_SHA)\n    control ='),
    ):
        recipe=one(recipe,old,new)
    return recipe


def stage(manifest, out=OUT, source_subdir="lane", changed_units=REQUIRED,
          compile_units=REQUIRED, private_headers=PRIVATE, source_parent=None):
    proposal = manifest.read_bytes()
    reviewed = json.loads(proposal)
    parent_sha = source_parent or reviewed["parent_exe_sha256"]
    exact_roots = {PARENT_SHA: PARENT, MIRROR_SHA: MIRROR_PARENT, GPA_SHA: GPA_PARENT,
                   FOOTPRINT_SHA: FOOTPRINT_PARENT, BOUND_SHA: BOUND_PARENT, ARRAY_SHA: ARRAY_PARENT,
                   TRANSFER_SHA: TRANSFER_PARENT, READBACK_SHA: READBACK_PARENT, MESH_SHA: MESH_PARENT,
                   SEGMENTS_SHA: SEGMENTS_PARENT, PHYSICAL_SHA: PHYSICAL_PARENT, RESIDENT_SHA: RESIDENT_PARENT,
                   RESIDUAL_SHA: RESIDUAL_PARENT, WRITER_SHA: WRITER_PARENT, AREA_BUFFER_SHA: AREA_BUFFER_PARENT}
    assert parent_sha in exact_roots and not reviewed.get("layout_changes", False)
    base_root = exact_roots[parent_sha]
    if out == OUT and base_root == MIRROR_PARENT:
        out = BUILD / "resource-core-hybrid-finite-gpa-on-mirror"
    parent = json.loads((base_root / "verified-build.json").read_bytes())
    base = (base_root / "input-manifest.json").read_bytes()
    assert parent["sha256"] == parent_sha and digest(base) == parent["input_manifest_sha256"]
    assert digest((base_root / "source-overlay.zip").read_bytes()) == parent["archive_sha256"]
    effective = json.loads(base)["effective_source_inputs"]
    if source_parent:
        assert set(reviewed["rebuild_units"]) == compile_units
        assert all(effective.get(name) == info.get("parent") for name, info in reviewed["files"].items())
    hashes = {name: info["candidate" if source_parent else "sha256"] for name, info in sorted(reviewed["files"].items())}
    assert {PurePosixPath(name).name for name in hashes if name.endswith(".c")} == changed_units
    assert {name for name in hashes if not name.endswith(".c")} == private_headers
    assert changed_units <= compile_units

    recipe_base = base_root / "build_candidate.py" if base_root not in {PARENT, MIRROR_PARENT} else RECIPE
    recipe = recipe_base.read_text(encoding="utf-8")
    start, end = recipe.index("NATIVE_UNITS = "), recipe.index("\nNATIVE_PRIVATE = ")
    recipe = recipe[:start] + f"NATIVE_UNITS = {{{', '.join(map(repr, sorted(compile_units)))}}}\nOPTIONAL_UNITS = set()" + recipe[end:]
    one = RULES["once"]
    recipe = one(recipe, "NATIVE_PRIVATE = {", "NATIVE_PRIVATE = {\n    " + ", ".join(map(repr, sorted(private_headers))) + ",")
    if base_root == MIRROR_PARENT:
        recipe = one(recipe, 'BASELINE = OUT / "baseline-8ef0d12d"',
            f'MIRROR_PARENT = OUT.parent / {MIRROR_PARENT.name!r}\n'
            f'MIRROR_SHA = {MIRROR_SHA!r}\nMIRROR_INPUT = {parent["input_manifest_sha256"]!r}\n'
            f'MIRROR_ARCHIVE = {parent["archive_sha256"]!r}\nBASELINE = OUT / "baseline-56a6df9d"')
        changes = {
            '    with ZipFile(FRONTIER_PARENT / "source-overlay.zip") as archive:':
                '    with ZipFile(MIRROR_PARENT / "source-overlay.zip") as archive:',
            '{"exe_sha256": FRONTIER_SHA, "inputs": expected}': '{"exe_sha256": MIRROR_SHA, "inputs": expected}',
            '    check_runnable(FRONTIER_PARENT, FRONTIER_SHA)': '    check_runnable(MIRROR_PARENT, MIRROR_SHA)',
            '{"parent": FRONTIER_SHA, "lane": lane,': '{"parent": MIRROR_SHA, "lane": lane,',
            '"parent_exe_sha256": FRONTIER_SHA, "artifact_root"': '"parent_exe_sha256": MIRROR_SHA, "artifact_root"',
            '"parent_input_manifest_sha256": FRONTIER_INPUT,': '"parent_input_manifest_sha256": MIRROR_INPUT,',
            'placed frontier baseline {FRONTIER_SHA[:8]}': 'ordered device mirror baseline {MIRROR_SHA[:8]}',
            '        FRONTIER_SHA, FRONTIER_INPUT, FRONTIER_ARCHIVE, INLINE_SHA)\n    control =':
                '        FRONTIER_SHA, FRONTIER_INPUT, FRONTIER_ARCHIVE, INLINE_SHA)\n'
                '    previous, ordered, linked = verify_previous(hybrid, linked, ordered, MIRROR_PARENT,\n'
                '        MIRROR_SHA, MIRROR_INPUT, MIRROR_ARCHIVE, FRONTIER_SHA)\n    control =',
        }
        for before, after in changes.items():
            recipe = one(recipe, before, after)
    if base_root == GPA_PARENT:
        recipe = one(recipe, 'BASELINE = OUT / "baseline-56a6df9d"',
            f'GPA_PARENT = OUT.parent / {GPA_PARENT.name!r}\n'
            f'GPA_SHA = {GPA_SHA!r}\nGPA_INPUT = {parent["input_manifest_sha256"]!r}\n'
            f'GPA_ARCHIVE = {parent["archive_sha256"]!r}\nBASELINE = OUT / "baseline-68f69401"')
        changes = {
            '    with ZipFile(MIRROR_PARENT / "source-overlay.zip") as archive:':
                '    with ZipFile(GPA_PARENT / "source-overlay.zip") as archive:',
            '{"exe_sha256": MIRROR_SHA, "inputs": expected}': '{"exe_sha256": GPA_SHA, "inputs": expected}',
            '    check_runnable(MIRROR_PARENT, MIRROR_SHA)': '    check_runnable(GPA_PARENT, GPA_SHA)',
            '{"parent": MIRROR_SHA, "lane": lane,': '{"parent": GPA_SHA, "lane": lane,',
            '"parent_exe_sha256": MIRROR_SHA, "artifact_root"': '"parent_exe_sha256": GPA_SHA, "artifact_root"',
            '"parent_input_manifest_sha256": MIRROR_INPUT,': '"parent_input_manifest_sha256": GPA_INPUT,',
            'ordered device mirror baseline {MIRROR_SHA[:8]}': 'immutable GPA baseline {GPA_SHA[:8]}',
            '        MIRROR_SHA, MIRROR_INPUT, MIRROR_ARCHIVE, FRONTIER_SHA)\n    control =':
                '        MIRROR_SHA, MIRROR_INPUT, MIRROR_ARCHIVE, FRONTIER_SHA)\n'
                '    previous, ordered, linked = verify_previous(hybrid, linked, ordered, GPA_PARENT,\n'
                '        GPA_SHA, GPA_INPUT, GPA_ARCHIVE, MIRROR_SHA)\n    control =',
        }
        for before, after in changes.items():
            recipe = one(recipe, before, after)
    if base_root == FOOTPRINT_PARENT:
        recipe = one(recipe, 'BASELINE = OUT / "baseline-68f69401"',
            f'FOOTPRINT_PARENT = OUT.parent / {FOOTPRINT_PARENT.name!r}\n'
            f'FOOTPRINT_SHA = {FOOTPRINT_SHA!r}\nFOOTPRINT_INPUT = {parent["input_manifest_sha256"]!r}\n'
            f'FOOTPRINT_ARCHIVE = {parent["archive_sha256"]!r}\nBASELINE = OUT / "baseline-011d4401"')
        changes = {
            '    with ZipFile(GPA_PARENT / "source-overlay.zip") as archive:':
                '    with ZipFile(FOOTPRINT_PARENT / "source-overlay.zip") as archive:',
            '{"exe_sha256": GPA_SHA, "inputs": expected}': '{"exe_sha256": FOOTPRINT_SHA, "inputs": expected}',
            '    check_runnable(GPA_PARENT, GPA_SHA)': '    check_runnable(FOOTPRINT_PARENT, FOOTPRINT_SHA)',
            '{"parent": GPA_SHA, "lane": lane,': '{"parent": FOOTPRINT_SHA, "lane": lane,',
            '"parent_exe_sha256": GPA_SHA, "artifact_root"': '"parent_exe_sha256": FOOTPRINT_SHA, "artifact_root"',
            '"parent_input_manifest_sha256": GPA_INPUT,': '"parent_input_manifest_sha256": FOOTPRINT_INPUT,',
            'immutable GPA baseline {GPA_SHA[:8]}': 'physical GPA footprint baseline {FOOTPRINT_SHA[:8]}',
            '        GPA_SHA, GPA_INPUT, GPA_ARCHIVE, MIRROR_SHA)\n    control =':
                '        GPA_SHA, GPA_INPUT, GPA_ARCHIVE, MIRROR_SHA)\n'
                '    previous, ordered, linked = verify_previous(hybrid, linked, ordered, FOOTPRINT_PARENT,\n'
                '        FOOTPRINT_SHA, FOOTPRINT_INPUT, FOOTPRINT_ARCHIVE, GPA_SHA)\n    control =',
        }
        for before, after in changes.items():
            recipe = one(recipe, before, after)
    if base_root == BOUND_PARENT:
        recipe = one(recipe, 'BASELINE = OUT / "baseline-011d4401"',
            f'BOUND_PARENT = OUT.parent / {BOUND_PARENT.name!r}\n'
            f'BOUND_SHA = {BOUND_SHA!r}\nBOUND_INPUT = {parent["input_manifest_sha256"]!r}\n'
            f'BOUND_ARCHIVE = {parent["archive_sha256"]!r}\nBASELINE = OUT / "baseline-50ad4c9a"')
        changes = {
            '    with ZipFile(FOOTPRINT_PARENT / "source-overlay.zip") as archive:':
                '    with ZipFile(BOUND_PARENT / "source-overlay.zip") as archive:',
            '{"exe_sha256": FOOTPRINT_SHA, "inputs": expected}': '{"exe_sha256": BOUND_SHA, "inputs": expected}',
            '    check_runnable(FOOTPRINT_PARENT, FOOTPRINT_SHA)': '    check_runnable(BOUND_PARENT, BOUND_SHA)',
            '{"parent": FOOTPRINT_SHA, "lane": lane,': '{"parent": BOUND_SHA, "lane": lane,',
            '"parent_exe_sha256": FOOTPRINT_SHA, "artifact_root"': '"parent_exe_sha256": BOUND_SHA, "artifact_root"',
            '"parent_input_manifest_sha256": FOOTPRINT_INPUT,': '"parent_input_manifest_sha256": BOUND_INPUT,',
            'physical GPA footprint baseline {FOOTPRINT_SHA[:8]}': 'bound buffer baseline {BOUND_SHA[:8]}',
            '        FOOTPRINT_SHA, FOOTPRINT_INPUT, FOOTPRINT_ARCHIVE, GPA_SHA)\n    control =':
                '        FOOTPRINT_SHA, FOOTPRINT_INPUT, FOOTPRINT_ARCHIVE, GPA_SHA)\n'
                '    previous, ordered, linked = verify_previous(hybrid, linked, ordered, BOUND_PARENT,\n'
                '        BOUND_SHA, BOUND_INPUT, BOUND_ARCHIVE, FOOTPRINT_SHA)\n    control =',
        }
        for before, after in changes.items():
            recipe = one(recipe, before, after)
    if base_root == ARRAY_PARENT:
        recipe = append_parent(recipe, "BOUND", "ARRAY", "bound buffer baseline", "converted array baseline",
                               "50ad4c9a", ARRAY_PARENT, parent, "FOOTPRINT_SHA")
    if base_root == TRANSFER_PARENT:
        recipe = append_parent(recipe, "ARRAY", "TRANSFER", "converted array baseline", "buffer image baseline",
                               "ba192f3f", TRANSFER_PARENT, parent, "BOUND_SHA")
    if base_root == READBACK_PARENT:
        recipe = append_parent(recipe, "TRANSFER", "READBACK", "buffer image baseline", "native readback baseline",
                               "4cfab5cd", READBACK_PARENT, parent, "ARRAY_SHA")
    if base_root == MESH_PARENT:
        recipe = append_parent(recipe, "READBACK", "MESH", "native readback baseline", "mesh argument baseline",
                               "1f2e4de6", MESH_PARENT, parent, "TRANSFER_SHA")
    if base_root == SEGMENTS_PARENT:
        recipe = append_parent(recipe, "MESH", "SEGMENTS", "mesh argument baseline", "segmented array baseline",
                               "24713ae8", SEGMENTS_PARENT, parent, "READBACK_SHA")
    if base_root == PHYSICAL_PARENT:
        recipe = append_parent(recipe, "SEGMENTS", "PHYSICAL", "segmented array baseline", "physical writer baseline",
                               "fdd563ad", PHYSICAL_PARENT, parent, "MESH_SHA")
    if base_root == RESIDENT_PARENT:
        recipe = append_parent(recipe, "SEGMENTS", "RESIDENT", "segmented array baseline", "resident array baseline",
                               "fdd563ad", RESIDENT_PARENT, parent, "MESH_SHA")
    if base_root == RESIDUAL_PARENT:
        recipe = append_parent(recipe, "RESIDENT", "RESIDUAL", "resident array baseline", "residual allocation baseline",
                               "0645592e", RESIDUAL_PARENT, parent, "SEGMENTS_SHA")
    if base_root == WRITER_PARENT:
        recipe = append_parent(recipe, "RESIDUAL", "WRITER", "residual allocation baseline", "joint writer baseline",
                               "938557ff", WRITER_PARENT, parent, "RESIDENT_SHA")
    if base_root == AREA_BUFFER_PARENT:
        recipe = append_parent(recipe, "WRITER", "AREA_BUFFER", "joint writer baseline", "fill lifecycle baseline",
                               "0d29167f", AREA_BUFFER_PARENT, parent, "RESIDUAL_SHA")
    freeze = RULES["freeze"]
    freeze(out / "build_candidate.py", recipe.encode())

    # The inherited objects depend on the explicitly verified transitive compile closure too.
    key_material = [hashes, sorted(compile_units)] if base_root in {
        TRANSFER_PARENT, READBACK_PARENT, MESH_PARENT, SEGMENTS_PARENT, PHYSICAL_PARENT,
        RESIDENT_PARENT, RESIDUAL_PARENT, WRITER_PARENT, AREA_BUFFER_PARENT} else hashes
    key = digest(json.dumps(key_material, sort_keys=True).encode())[:16]
    snapshot = out / "integrated-inputs" / key
    for name, expected in hashes.items():
        assert PurePosixPath(name).parent == PurePosixPath("runtime")
        source = (manifest.parent / source_subdir / name).read_bytes()
        assert digest(source) == expected and expected != effective.get(name)
        freeze(snapshot / "lane" / name, source)
    proofs = {"lane.json": {"files": list(hashes), "layout_changes": False},
              "composition.json": {"parent_exe_sha256": parent_sha, "parent_input_manifest_sha256": parent["input_manifest_sha256"],
                  "scope_source_sha256": digest(proposal), "effective_lane_sha256": hashes, "compile_units": sorted(compile_units)}}
    for name, proof in proofs.items():
        freeze(snapshot / name, (json.dumps(proof, indent=2) + "\n").encode())
    print(snapshot)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("--attachment", action="store_true")
    parser.add_argument("--gpa-footprint", action="store_true")
    parser.add_argument("--buffer-image", action="store_true")
    parser.add_argument("--bound-buffer", action="store_true")
    parser.add_argument("--converted-array", action="store_true")
    parser.add_argument("--physical-scope", action="store_true")
    parser.add_argument("--image-readback", action="store_true")
    parser.add_argument("--mesh-argument", action="store_true")
    parser.add_argument("--converted-segments", action="store_true")
    parser.add_argument("--converted-resident", choices=("segments", "physical"))
    parser.add_argument("--admission-residual", action="store_true")
    parser.add_argument("--area-part-progress", action="store_true")
    parser.add_argument("--area-part-transfer-safe", action="store_true")
    parser.add_argument("--area-part-buffer-complete", action="store_true")
    parser.add_argument("--volume-material", action="store_true")
    args = parser.parse_args()
    manifest = args.manifest.resolve(strict=True)
    if args.attachment:
        parent = json.loads(manifest.read_bytes())["parent_exe_sha256"]
        leaf = "native-copy-domain-on-mirror" if parent == MIRROR_SHA else "native-copy-domain"
        stage(manifest, BUILD / ("resource-core-hybrid-" + leaf), "", {"vk_exec.c"},
              {"vk_exec.c", "vk_texture.c"}, {"runtime/vk_native_image_plane.h",
                "runtime/vk_native_image_plane_memory.inc", "runtime/vk_texture_uses.h"})
    elif args.gpa_footprint:
        stage(manifest, BUILD / "resource-core-hybrid-finite-gpa-footprint", private_headers={
            "runtime/vk_gpa.h", "runtime/vk_gpa_table_binding.inc", "runtime/vk_gpa_native_footprint.inc"})
    elif args.buffer_image:
        units = {"vk_exec_draw.c", "vk_exec_xfer.c"}
        parent = json.loads(manifest.read_bytes())["parent_exe_sha256"]
        leaf = {BOUND_SHA: "buffer-image-on-bound", ARRAY_SHA: "buffer-image-on-array",
                GPA_SHA: "buffer-image-projection"}[parent]
        stage(manifest, BUILD / ("resource-core-hybrid-" + leaf), "", units, units | {"vk_texture.c"}, {
            "runtime/vk_copy_buffer_image.h", "runtime/vk_copy_buffer_image_pitch.inc",
            "runtime/vk_copy_buffer_image_rows.inc", "runtime/vk_copy_buffer_image_snapshot.inc", "runtime/vk_texture_uses.h"})
    elif args.bound_buffer:
        parent = json.loads(manifest.read_bytes())["parent_exe_sha256"]
        units = {"vk_exec_draw.c", "vk_exec_xfer.c", "vk_memory.c", "vk_sync.c", "vk_texture.c", "vk_usnap.c", "vk_gpa.c"}
        if parent == GPA_SHA:
            leaf = "bound-buffer-packet"
            verified = json.loads((manifest.parent / "source-check.json").read_bytes())
            assert verified["parent"] == GPA_SHA and verified["composition"] == digest(manifest.read_bytes())
            assert set(verified["syntax"]) == units
        else:
            assert parent == FOOTPRINT_SHA
            leaf = "bound-buffer-on-footprint"
            witness = json.loads((manifest.parent / "native-equivalence.json").read_bytes())
            assert witness["production_parent"] == FOOTPRINT_SHA and witness["independent_unchanged_bind"] == "bind_finite_gpa"
        stage(manifest, BUILD / ("resource-core-hybrid-" + leaf), "", {"vk_exec_draw.c"}, units, {
            "runtime/vk_bind_prepared.h", "runtime/vk_regular_buffer.h", "runtime/vk_regular_device_buffer.h",
            "runtime/vk_regular_device_draw.inc", "runtime/vk_regular_device_memory.inc", "runtime/vk_resolved_buffer_draw.inc"})
    elif args.converted_array:
        stage(manifest, BUILD / "resource-core-hybrid-converted-arrays", "", {"vk_exec_draw.c"},
            {"vk_exec_draw.c", "vk_texture.c"}, {"runtime/vk_cpu_sample.h", "runtime/vk_cpu_sample_draw.inc",
                "runtime/vk_cpu_sample_source.inc", "runtime/vk_texture_content.h"}, BOUND_SHA)
    elif args.physical_scope:
        units = {"resource_command_effects.c", "resource_core_registry.c", "vk_exec.c", "vk_exec_draw.c", "vk_exec_xfer.c"}
        closure = units | {"vk_backend.c", "vk_gpa.c", "vk_memory.c", "vk_sync.c", "vk_texture.c", "vk_usnap.c"}
        spec = json.loads(manifest.read_bytes())
        partial = spec["same_image_partial"]
        explicit = spec.get("explicit_buffer_writes", False)
        if explicit:
            units.add("vk_memory.c")
        private = {"resource_command_effects.h", "resource_core_registry.h", "resource_core_physical_guard.inc", "vk_exec.h",
            "vk_gpa.h", "vk_gpa_native_footprint.inc", "vk_texture_uses.h", "vk_native_image_plane_memory.inc"}
        if partial:
            private.add("vk_native_image_plane.h")
        lineage = {TRANSFER_SHA: "-on-transfer", SEGMENTS_SHA: "-on-segments"}.get(spec["parent_exe_sha256"], "")
        feature = "-partial" if partial else ""
        output = "-buffer-output" if explicit else ""
        out = BUILD / ("resource-core-hybrid-native-physical-guards" + feature + lineage + output)
        stage(manifest, out, "", units, closure, {"runtime/" + name for name in private})
    elif args.image_readback:
        units = {"resource_command_effects.c", "vk_exec_xfer.c"}
        stage(manifest, BUILD / "resource-core-hybrid-native-image-readback", "", units,
            units | {"vk_texture.c", "vk_exec_draw.c"}, {"runtime/vk_texture_uses.h", "runtime/vk_copy_buffer_image.h",
                                      "runtime/vk_copy_buffer_image_rows.inc"})
    elif args.mesh_argument:
        closure = {"vk_exec_draw.c", "vk_memory.c", "vk_exec.c", "vk_texture.c",
                   "vk_exec_xfer.c", "vk_dlaa.c", "vk_contact.c"}
        stage(manifest, BUILD / "resource-core-hybrid-mesh-indirect-on-readback", "", {"vk_exec_draw.c"}, closure, {
            "runtime/vk_native_effect_history.inc", "runtime/vk_native_effects.h",
            "runtime/mesh_arg_types.inc", "runtime/mesh_argument_draw.inc"})
    elif args.converted_segments:
        stage(manifest, BUILD / "resource-core-hybrid-converted-segments-on-mesh", "", {"vk_texture.c"},
              {"vk_texture.c", "vk_exec_draw.c"}, {
                  "runtime/vk_converted_retry.inc", "runtime/vk_cpu_sample.h", "runtime/vk_cpu_sample_draw.inc",
                  "runtime/vk_cpu_sample_source.inc", "runtime/vk_texture_content.h",
                  "runtime/vk_texture_layer_capture.h", "runtime/vk_texture_layer_source.h", "runtime/vk_texture_layer_upload.h"},
              MESH_SHA)
    elif args.converted_resident:
        parent = PHYSICAL_SHA if args.converted_resident == "physical" else SEGMENTS_SHA
        stage(manifest, BUILD / ("resource-core-hybrid-converted-resident-on-" + args.converted_resident),
              "", {"vk_exec_draw.c"}, {"vk_texture.c", "vk_exec_draw.c"},
              {"runtime/vk_texture_content.h", "runtime/vk_cpu_sample_source.inc", "runtime/volume_observer.inc"}, parent)
    elif args.admission_residual:
        units = {"vk_exec_draw.c", "vk_pipeline.c", "vk_astc.c"}
        stage(manifest, BUILD / "resource-core-hybrid-admission-residual-on-resident", "", units, units,
              {"runtime/vk_cache_file.h", "runtime/vk_pipeline_cache_budget.inc"}, RESIDENT_SHA)
    elif args.area_part_progress or args.area_part_transfer_safe or args.area_part_buffer_complete:
        units = {"resource_command_effects.c", "resource_core_registry.c", "vk_exec.c", "vk_sync.c"}
        closure = units | {"vk_exec_draw.c", "vk_exec_xfer.c", "vk_texture.c"}
        leaf = "area-part-progress"
        if args.area_part_transfer_safe or args.area_part_buffer_complete:
            leaf = "area-part-transfer-safe"
            units.add("vk_exec_draw.c")
        if args.area_part_buffer_complete:
            leaf = "area-part-buffer-complete"
            units.add("vk_exec_xfer.c")
        stage(manifest, BUILD / ("resource-core-hybrid-" + leaf), "lane", units, closure,
              {"runtime/resource_command_effects.h", "runtime/resource_core_registry.h", "runtime/vk.h",
               "runtime/vk_texture_uses.h"})
    elif args.volume_material:
        units = {"vk_texture.c", "vk_exec_draw.c"}
        stage(manifest, BUILD / "resource-core-hybrid-volume-material-on-area", "", units, units,
              {"runtime/vk_cpu_sample_source.inc", "runtime/vk_cpu_sample.h", "runtime/vk_cpu_sample_draw.inc",
               "runtime/vk_texture_content.h", "runtime/volume_observer.inc", "runtime/volume_provider.inc"}, AREA_BUFFER_SHA)
    else:
        stage(manifest)
