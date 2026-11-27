"""Compose immutable compatibility descriptor ownership on the exact typed-storage parent."""

import json
from pathlib import Path
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-typed-storage-owner'
PARENT_SHA = 'ef39481eb9e142dd9c8c1526f5e809f0f1eb2f50a4c0f95aa654bf2c9dcf82dc'
helpers = runpy.run_path(str(HERE.parent / 'resource-core-hybrid-d32-transfer-custody/compose.py'))
digest, read, replace, write = (helpers[name] for name in ('digest', 'read', 'replace', 'write'))


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    name = 'runtime/vk_exec_draw.c'
    with ZipFile(archive) as bundle:
        raw = bundle.read(name)
    assert digest(raw) == read(manifest)['effective_source_inputs'][name]
    result = runpy.run_path(str(HERE / 'pool.py'))['draw'](raw.decode(), replace).encode()
    composition = {'parent_exe_sha256': PARENT_SHA, 'composer_sha256': digest(Path(__file__).read_bytes()),
                   'effective_lane_sha256': {name: digest(result)}}
    lane = HERE / 'integrated-inputs' / digest(json.dumps(composition, sort_keys=True).encode())[:16]
    path = lane / 'lane' / name
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists():
        assert path.read_bytes() == result
    else:
        path.write_bytes(result)
    write(lane / 'composition.json', composition)
    write(lane / 'lane.json', {'layout_changes': False, 'files': [name]})
    recipe = (PARENT / 'build_candidate.py').read_text(encoding='utf8')
    settings = {'IMMUTABLE_PARENT': f'OUT.parent / {PARENT.name!r}', 'IMMUTABLE_SHA': repr(proof['sha256']),
                'IMMUTABLE_INPUT': repr(proof['input_manifest_sha256']), 'IMMUTABLE_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-25c98b19"\n',
        ''.join(f'{key} = {value}\n' for key, value in settings.items()) + 'BASELINE = OUT / "baseline-ef39481e"\n')
    for old, new in [('with ZipFile(TYPED_PARENT /', 'with ZipFile(IMMUTABLE_PARENT /'),
                     ('check_runnable(TYPED_PARENT, TYPED_SHA)', 'check_runnable(IMMUTABLE_PARENT, IMMUTABLE_SHA)'),
                     ('"exe_sha256": TYPED_SHA, "inputs"', '"exe_sha256": IMMUTABLE_SHA, "inputs"'),
                     ('"parent_exe_sha256": TYPED_SHA,', '"parent_exe_sha256": IMMUTABLE_SHA,'),
                     ('"parent": TYPED_SHA,', '"parent": IMMUTABLE_SHA,'),
                     ('baseline {TYPED_SHA[:8]}', 'baseline {IMMUTABLE_SHA[:8]}'),
                     ("NATIVE_UNITS = {'vk_exec_draw.c', 'vk_texture.c', 'vk_memory.c'}",
                      "NATIVE_UNITS = {'vk_exec_draw.c'}")]:
        recipe = replace(recipe, old, new)
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n', '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, IMMUTABLE_PARENT,
        IMMUTABLE_SHA, IMMUTABLE_INPUT, IMMUTABLE_ARCHIVE, TYPED_SHA)
    control = previous["baseline_link_control"]
''')
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
