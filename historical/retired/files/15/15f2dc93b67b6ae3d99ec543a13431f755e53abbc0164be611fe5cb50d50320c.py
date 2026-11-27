"""Integrate native fallback custody and the bounded authored D32 consumer witness."""

import json
from pathlib import Path
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-d32-copy-pair'
PARENT_SHA = 'f1d35c70d901547dd41701ea8c378d93a86303ba4064d1414c0f36213a160915'
BASE = HERE.parent / 'resource-core-hybrid-d32-transfer-custody/compose.py'
AUDIT = HERE.parent / 'resource-core-hybrid-direct-sampled-native'
helpers = runpy.run_path(str(BASE))
digest, read, replace, write = (helpers[name] for name in ('digest', 'read', 'replace', 'write'))
custody = runpy.run_path(str(HERE / 'custody.py'))
observer = runpy.run_path(str(AUDIT / 'compose_depth_alias_observer.py'))


def transfer_observer(text):
    actual = '        vkCmdCopyImage(ex->cb, input, VK_IMAGE_LAYOUT_GENERAL, destination, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);'
    historical = '        vkCmdCopyImage(ex->cb, input, VK_IMAGE_LAYOUT_GENERAL, d.img->image, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);'
    traced = observer['transfer'](replace(text, actual, historical))
    traced = replace(traced, historical, actual)
    return replace(traced, 'cp.srcSubresource, cp.srcOffset, cp.extent, output.native != NULL);',
                   'cp.srcSubresource, cp.srcOffset, cp.extent, output.native && retained.defined);')


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    effective = read(manifest)['effective_source_inputs']
    edits = {'vk_native_image_plane.h': 'header', 'vk_native_image_plane_memory.inc': 'memory',
             'vk_texture_uses.h': 'uses', 'vk_exec_xfer.c': 'xfer'}
    observations = {'vk_exec.c': observer['exec_main'], 'vk_exec_draw.c': observer['draw'],
                    'vk_texture.c': observer['texture'], 'vk_exec_xfer.c': transfer_observer}
    payloads = {}
    with ZipFile(archive) as bundle:
        for filename in dict.fromkeys([*edits, *observations]):
            name = 'runtime/' + filename
            raw = bundle.read(name) if name in bundle.namelist() else (PARENT / 'baseline-4525f776' / name).read_bytes()
            assert digest(raw) == effective[name]
            text = raw.decode()
            if filename in edits:
                text = custody[edits[filename]](text, replace)
            if filename in observations:
                text = observations[filename](text)
            payloads[name] = text.encode()
    for filename in ('depth_alias_observer.h', 'depth_alias_observer.inc'):
        payloads['runtime/' + filename] = (AUDIT / filename).read_bytes()
    composition = {'parent_exe_sha256': PARENT_SHA, 'composer_sha256': digest(Path(__file__).read_bytes()),
                   'effective_lane_sha256': {name: digest(data) for name, data in payloads.items()}}
    lane = HERE / 'integrated-inputs' / digest(json.dumps(composition, sort_keys=True).encode())[:16]
    for name, raw in payloads.items():
        path = lane / 'lane' / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if path.exists():
            assert path.read_bytes() == raw
        else:
            path.write_bytes(raw)
    write(lane / 'composition.json', composition)
    write(lane / 'lane.json', {'layout_changes': False, 'files': list(payloads)})
    recipe = (PARENT / 'build_candidate.py').read_text(encoding='utf8')
    settings = {'OPAQUE_PARENT': f'OUT.parent / {PARENT.name!r}', 'OPAQUE_SHA': repr(proof['sha256']),
                'OPAQUE_INPUT': repr(proof['input_manifest_sha256']), 'OPAQUE_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-4525f776"\n',
        ''.join(f'{key} = {value}\n' for key, value in settings.items()) + 'BASELINE = OUT / "baseline-f1d35c70"\n')
    for old, new in [('with ZipFile(PAIR_PARENT /', 'with ZipFile(OPAQUE_PARENT /'),
                     ('check_runnable(PAIR_PARENT, PAIR_SHA)', 'check_runnable(OPAQUE_PARENT, OPAQUE_SHA)'),
                     ('"exe_sha256": PAIR_SHA, "inputs"', '"exe_sha256": OPAQUE_SHA, "inputs"'),
                     ('"parent_exe_sha256": PAIR_SHA,', '"parent_exe_sha256": OPAQUE_SHA,'),
                     ('"parent": PAIR_SHA,', '"parent": OPAQUE_SHA,'),
                     ('baseline {PAIR_SHA[:8]}', 'baseline {OPAQUE_SHA[:8]}'),
                     ("NATIVE_UNITS = {'vk_exec_xfer.c', 'vk_memory.c', 'vk_texture.c'}",
                      "NATIVE_UNITS = {'vk_exec.c', 'vk_exec_draw.c', 'vk_exec_xfer.c', 'vk_memory.c', 'vk_texture.c'}")]:
        recipe = replace(recipe, old, new)
    recipe = replace(recipe, 'NATIVE_PRIVATE = {\n',
                     'NATIVE_PRIVATE = {\n    "runtime/depth_alias_observer.h", "runtime/depth_alias_observer.inc",\n')
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n', '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, OPAQUE_PARENT,
        OPAQUE_SHA, OPAQUE_INPUT, OPAQUE_ARCHIVE, PAIR_SHA)
    control = previous["baseline_link_control"]
''')
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
