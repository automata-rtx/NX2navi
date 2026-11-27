"""Use the retained direct compute storage writer and identify lost placed draw lineage."""

import json
from pathlib import Path
import re
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-dispatch-write-envelope'
DECLINE = HERE.parent / 'resource-core-hybrid-native-copy-domain/draw-decline-on-2232'
PARENT_SHA = '3aa5129be9247bcfec44f69e391e865bd8574315fb766f958ff94b002ad2751a'
helpers = runpy.run_path(str(PARENT / 'compose.py'))
digest, read, replace, write = (helpers[name] for name in ('digest', 'read', 'replace', 'write'))


def draw(text):
    text = replace(text, '        if (!published) published = compute_storage_output_issued(ex, image);\n', '')
    text = replace(text, '        for (uint32_t j = 0; !published && j < cx->plane_storage_count; ++j) {',
        '''        if (!published) published = compute_storage_output_issued(ex, image);
        for (uint32_t j = 0; !published && j < cx->plane_storage_count; ++j) {''')
    return replace(text, '''    if (native_opcode == OP_DISPATCH || native_opcode == OP_DISPATCH_IND)
        plane_storage_before_dispatch(ex, info, d);
    if (native_opcode == OP_DISPATCH) {
        compute_storage_prepare_outputs(ex, info, d);
        compute_storage_retain_reads(ex, info, d, nd);
    }''', '''    if (native_opcode == OP_DISPATCH) compute_storage_prepare_outputs(ex, info, d);
    if (native_opcode == OP_DISPATCH || native_opcode == OP_DISPATCH_IND)
        plane_storage_before_dispatch(ex, info, d);
    if (native_opcode == OP_DISPATCH) compute_storage_retain_reads(ex, info, d, nd);''')


def plane(text):
    anchor = '''            cx->native_output.plane.plane.recipe.image == image) continue;

        vk_texture_lock();'''
    return replace(text, anchor, '''            cx->native_output.plane.plane.recipe.image == image) continue;

        // A retained original compute writer already owns this descriptor's publication.
        uint32_t selected = 0;
        while (selected < cx->compute_write_count && cx->compute_writes[selected].write.plane.recipe.image != image)
            selected++;
        if (selected < cx->compute_write_count) continue;

        vk_texture_lock();''')


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    effective = read(manifest)['effective_source_inputs']
    staged_manifest = DECLINE / 'composition-manifest.json'
    declined = read(staged_manifest)
    assert declined['parent_exe_sha256'] == proof['parent_exe_sha256']
    payloads = {}
    with ZipFile(archive) as bundle:
        for name, hashes in declined['files'].items():
            assert digest(bundle.read(name)) == hashes['parent'] == effective[name]
            raw = (DECLINE / name).read_bytes()
            assert digest(raw) == hashes['candidate']
            payloads[name] = raw
        for filename, transform in [('vk_exec_draw.c', draw), ('vk_image_plane_draw.inc', plane)]:
            name = 'runtime/' + filename
            raw = bundle.read(name)
            assert digest(raw) == effective[name]
            payloads[name] = transform(raw.decode()).encode()
    composition = {'parent_exe_sha256': PARENT_SHA,
                   'placed_draw_decline_manifest_sha256': digest(staged_manifest.read_bytes()),
                   'composer_sha256': digest(Path(__file__).read_bytes()),
                   'effective_lane_sha256': {name: digest(data) for name, data in payloads.items()}}
    token = digest(json.dumps(composition, sort_keys=True).encode())[:16]
    lane = HERE / 'integrated-inputs' / token
    for name, data in payloads.items():
        path = lane / 'lane' / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if path.exists():
            assert path.read_bytes() == data
        else:
            path.write_bytes(data)
    write(lane / 'composition.json', composition)
    write(lane / 'lane.json', {'layout_changes': False, 'files': list(payloads)})

    recipe = (PARENT / 'build_candidate.py').read_text(encoding='utf8')
    settings = {'STORAGE_PARENT': f'OUT.parent / {PARENT.name!r}', 'STORAGE_SHA': repr(proof['sha256']),
                'STORAGE_INPUT': repr(proof['input_manifest_sha256']), 'STORAGE_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-22325fd2"\n',
        ''.join(f'{name} = {value}\n' for name, value in settings.items()) + 'BASELINE = OUT / "baseline-3aa5129b"\n')
    recipe = replace(recipe, 'with ZipFile(DISPATCH_PARENT / "source-overlay.zip") as archive:',
        'with ZipFile(STORAGE_PARENT / "source-overlay.zip") as archive:')
    recipe = replace(recipe, 'check_runnable(DISPATCH_PARENT, DISPATCH_SHA)', 'check_runnable(STORAGE_PARENT, STORAGE_SHA)')
    recipe = replace(recipe, '"exe_sha256": DISPATCH_SHA, "inputs": expected', '"exe_sha256": STORAGE_SHA, "inputs": expected')
    recipe = replace(recipe, '"parent_exe_sha256": DISPATCH_SHA,', '"parent_exe_sha256": STORAGE_SHA,')
    recipe = replace(recipe, '"parent": DISPATCH_SHA,', '"parent": STORAGE_SHA,')
    recipe = replace(recipe, 'baseline {DISPATCH_SHA[:8]}', 'baseline {STORAGE_SHA[:8]}')
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n',
        '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, STORAGE_PARENT,
        STORAGE_SHA, STORAGE_INPUT, STORAGE_ARCHIVE, DISPATCH_SHA)
    control = previous["baseline_link_control"]
''')
    recipe = re.sub(r'^NATIVE_UNITS = .*$',
        "NATIVE_UNITS = {'vk_exec.c', 'vk_exec_draw.c', 'vk_memory.c', 'vk_texture.c'}", recipe, flags=re.M, count=1)
    private = ''.join(f'    {name!r},\n' for name in payloads if not name.endswith('.c'))
    recipe = replace(recipe, 'NATIVE_PRIVATE = {\n', 'NATIVE_PRIVATE = {\n' + private)
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
