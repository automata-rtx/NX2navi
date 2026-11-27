"""Integrate whole typed direct storage and the compatibility pool window fix."""

import json
from pathlib import Path
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-compat-pool-owner'
PARENT_SHA = '25c98b19a8cae6f3376330c7acd3baab045feee4d3062bfedd79f29ed645cb21'
helpers = runpy.run_path(str(HERE.parent / 'resource-core-hybrid-d32-transfer-custody/compose.py'))
digest, read, replace, write = (helpers[name] for name in ('digest', 'read', 'replace', 'write'))
edits = runpy.run_path(str(HERE / 'storage.py'))


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    effective = read(manifest)['effective_source_inputs']
    filenames = {
        'vk_texture.c': 'texture', 'vk_texture_uses.h': 'texture_uses',
        'vk_native_image_plane.h': 'header', 'vk_compute_storage_texture.inc': 'storage_texture',
        'vk_compute_storage_memory.inc': 'memory', 'vk_native_image_plane_memory.inc': 'plane_memory',
        'vk_compute_storage_draw.inc': 'draw',
    }
    payloads = {}
    with ZipFile(archive) as bundle:
        for filename, transform in filenames.items():
            name = 'runtime/' + filename
            raw = bundle.read(name) if name in bundle.namelist() else (PARENT / 'baseline-36edb093' / name).read_bytes()
            assert digest(raw) == effective[name]
            payloads[name] = edits[transform](raw.decode(), replace).encode()
        name = 'runtime/vk_exec_draw.c'
        raw = bundle.read(name)
        assert digest(raw) == effective[name]
        corrected = (PARENT / 'integrated-inputs/88d716638f6ed113/lane' / name).read_bytes()
        begin = b'    vk_texture_pool_work_begin_locked(pool_creation_deadline());\n'
        anchor = b'    int retry = 0;   // slots whose texture the creation budget left'
        assert raw.count(begin) == raw.count(anchor) == 1
        assert corrected == raw.replace(begin, b'').replace(anchor, begin + anchor)
        payloads[name] = corrected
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
    settings = {'TYPED_PARENT': f'OUT.parent / {PARENT.name!r}', 'TYPED_SHA': repr(proof['sha256']),
                'TYPED_INPUT': repr(proof['input_manifest_sha256']), 'TYPED_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-36edb093"\n',
        ''.join(f'{key} = {value}\n' for key, value in settings.items()) + 'BASELINE = OUT / "baseline-25c98b19"\n')
    for old, new in [('with ZipFile(POOL_PARENT /', 'with ZipFile(TYPED_PARENT /'),
                     ('check_runnable(POOL_PARENT, POOL_SHA)', 'check_runnable(TYPED_PARENT, TYPED_SHA)'),
                     ('"exe_sha256": POOL_SHA, "inputs"', '"exe_sha256": TYPED_SHA, "inputs"'),
                     ('"parent_exe_sha256": POOL_SHA,', '"parent_exe_sha256": TYPED_SHA,'),
                     ('"parent": POOL_SHA,', '"parent": TYPED_SHA,'),
                     ('baseline {POOL_SHA[:8]}', 'baseline {TYPED_SHA[:8]}'),
                     ("NATIVE_UNITS = {'vk_exec_draw.c', 'vk_texture.c'}",
                      "NATIVE_UNITS = {'vk_exec_draw.c', 'vk_texture.c', 'vk_memory.c'}")]:
        recipe = replace(recipe, old, new)
    recipe = replace(recipe, 'NATIVE_PRIVATE = {\n',
                     'NATIVE_PRIVATE = {\n    "runtime/vk_compute_storage_draw.inc",\n')
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n', '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, TYPED_PARENT,
        TYPED_SHA, TYPED_INPUT, TYPED_ARCHIVE, POOL_SHA)
    control = previous["baseline_link_control"]
''')
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
