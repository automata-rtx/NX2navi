"""Compose the historical named-table lane against the frozen source artifact."""

import json
from pathlib import Path
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-immutable-compat-pool'
PARENT_SHA = '8664e22545487e966504bd27ef3cde943ae86eb451fa46bbc7d709301ac4610b'
helpers = runpy.run_path(str(HERE.parent / 'resource-core-hybrid-d32-transfer-custody/compose.py'))
digest, read, replace, write = (helpers[name] for name in ('digest', 'read', 'replace', 'write'))


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    effective = read(manifest)['effective_source_inputs']
    transforms = runpy.run_path(str(HERE / 'history.py'))
    filenames = {'vk_exec_draw.c': 'draw', 'vk_texture_table.h': 'header',
                 'texture_table_draw.inc': 'table', 'texture_table_sample.inc': 'sample'}
    payloads = {}
    with ZipFile(archive) as bundle:
        for filename, transform in filenames.items():
            name = 'runtime/' + filename
            raw = bundle.read(name) if name in bundle.namelist() else (PARENT / 'baseline-ef39481e' / name).read_bytes()
            assert digest(raw) == effective[name]
            payloads[name] = transforms[transform](raw.decode(), replace).encode()
    composition = {'parent_exe_sha256': PARENT_SHA,
                   'effective_lane_sha256': {name: digest(raw) for name, raw in payloads.items()}}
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
    settings = {'HISTORY_PARENT': f'OUT.parent / {PARENT.name!r}', 'HISTORY_SHA': repr(proof['sha256']),
                'HISTORY_INPUT': repr(proof['input_manifest_sha256']), 'HISTORY_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-ef39481e"\n',
        ''.join(f'{key} = {value}\n' for key, value in settings.items()) + 'BASELINE = OUT / "baseline-8664e225"\n')
    for old, new in [('with ZipFile(IMMUTABLE_PARENT /', 'with ZipFile(HISTORY_PARENT /'),
                     ('check_runnable(IMMUTABLE_PARENT, IMMUTABLE_SHA)', 'check_runnable(HISTORY_PARENT, HISTORY_SHA)'),
                     ('"exe_sha256": IMMUTABLE_SHA, "inputs"', '"exe_sha256": HISTORY_SHA, "inputs"'),
                     ('"parent_exe_sha256": IMMUTABLE_SHA,', '"parent_exe_sha256": HISTORY_SHA,'),
                     ('"parent": IMMUTABLE_SHA,', '"parent": HISTORY_SHA,'),
                     ('baseline {IMMUTABLE_SHA[:8]}', 'baseline {HISTORY_SHA[:8]}'),
                     ("NATIVE_UNITS = {'vk_exec_draw.c'}", "NATIVE_UNITS = {'vk_exec_draw.c', 'vk_texture.c'}")]:
        recipe = replace(recipe, old, new)
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n', '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, HISTORY_PARENT,
        HISTORY_SHA, HISTORY_INPUT, HISTORY_ARCHIVE, IMMUTABLE_SHA)
    control = previous["baseline_link_control"]
''')
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
