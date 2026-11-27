"""Compose the shared compatibility pool provider after the verified depth lane."""

import json
from pathlib import Path
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-d32-descriptor-owner'
PARENT_SHA = '36edb09351fae237b23af3a90cac66598c5cfdc5c4871e1d184a7cb4ebab4019'
helpers = runpy.run_path(str(HERE.parent / 'resource-core-hybrid-d32-transfer-custody/compose.py'))
digest, read, replace, write = (helpers[name] for name in ('digest', 'read', 'replace', 'write'))
edits = runpy.run_path(str(HERE / 'pool.py'))


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    effective = read(manifest)['effective_source_inputs']
    filenames = {'vk.h': 'header', 'vk_texture.c': 'texture',
                 'vk_exec_draw.c': 'draw', 'texture_table_draw.inc': 'named'}
    payloads = {}
    with ZipFile(archive) as bundle:
        for filename, transform in filenames.items():
            name = 'runtime/' + filename
            raw = bundle.read(name) if name in bundle.namelist() else (PARENT / 'baseline-07e70218' / name).read_bytes()
            assert digest(raw) == effective[name]
            payloads[name] = edits[transform](raw.decode(), replace).encode()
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
    settings = {'POOL_PARENT': f'OUT.parent / {PARENT.name!r}', 'POOL_SHA': repr(proof['sha256']),
                'POOL_INPUT': repr(proof['input_manifest_sha256']), 'POOL_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-07e70218"\n',
        ''.join(f'{key} = {value}\n' for key, value in settings.items()) + 'BASELINE = OUT / "baseline-36edb093"\n')
    for old, new in [('with ZipFile(DEPTH_PARENT /', 'with ZipFile(POOL_PARENT /'),
                     ('check_runnable(DEPTH_PARENT, DEPTH_SHA)', 'check_runnable(POOL_PARENT, POOL_SHA)'),
                     ('"exe_sha256": DEPTH_SHA, "inputs"', '"exe_sha256": POOL_SHA, "inputs"'),
                     ('"parent_exe_sha256": DEPTH_SHA,', '"parent_exe_sha256": POOL_SHA,'),
                     ('"parent": DEPTH_SHA,', '"parent": POOL_SHA,'),
                     ('baseline {DEPTH_SHA[:8]}', 'baseline {POOL_SHA[:8]}'),
                     ("NATIVE_UNITS = {'vk_exec.c', 'vk_exec_draw.c', 'vk_texture.c'}",
                      "NATIVE_UNITS = {'vk_exec_draw.c', 'vk_texture.c'}")]:
        recipe = replace(recipe, old, new)
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n', '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, POOL_PARENT,
        POOL_SHA, POOL_INPUT, POOL_ARCHIVE, DEPTH_SHA)
    control = previous["baseline_link_control"]
''')
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
