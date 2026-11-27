"""Compose the normal selected depth descriptor lane on its two-save parent."""

import json
from pathlib import Path
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-d32-custody-fallback'
PARENT_SHA = '07e70218276de750d73ab6148441a076a99a5ea8c8762a5a0f83f471160269e7'
helpers = runpy.run_path(str(HERE.parent / 'resource-core-hybrid-d32-transfer-custody/compose.py'))
digest, read, replace, write = (helpers[name] for name in ('digest', 'read', 'replace', 'write'))
edits = runpy.run_path(str(HERE / 'depth.py'))


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    effective = read(manifest)['effective_source_inputs']
    filenames = {
        'direct_sample_native.h': 'header', 'native_sample_origin.inc': 'origin',
        'selected_native_sample.inc': 'selected', 'direct_native_draw.inc': 'draw_include',
        'vk_exec_draw.c': 'draw', 'depth_alias_observer.h': 'audit_header', 'depth_alias_observer.inc': 'audit',
    }
    payloads = {}
    with ZipFile(archive) as bundle:
        for filename, transform in filenames.items():
            name = 'runtime/' + filename
            raw = bundle.read(name) if name in bundle.namelist() else (PARENT / 'baseline-f1d35c70' / name).read_bytes()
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
    settings = {'DEPTH_PARENT': f'OUT.parent / {PARENT.name!r}', 'DEPTH_SHA': repr(proof['sha256']),
                'DEPTH_INPUT': repr(proof['input_manifest_sha256']), 'DEPTH_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-f1d35c70"\n',
        ''.join(f'{key} = {value}\n' for key, value in settings.items()) + 'BASELINE = OUT / "baseline-07e70218"\n')
    for old, new in [('with ZipFile(OPAQUE_PARENT /', 'with ZipFile(DEPTH_PARENT /'),
                     ('check_runnable(OPAQUE_PARENT, OPAQUE_SHA)', 'check_runnable(DEPTH_PARENT, DEPTH_SHA)'),
                     ('"exe_sha256": OPAQUE_SHA, "inputs"', '"exe_sha256": DEPTH_SHA, "inputs"'),
                     ('"parent_exe_sha256": OPAQUE_SHA,', '"parent_exe_sha256": DEPTH_SHA,'),
                     ('"parent": OPAQUE_SHA,', '"parent": DEPTH_SHA,'),
                     ('baseline {OPAQUE_SHA[:8]}', 'baseline {DEPTH_SHA[:8]}'),
                     ("NATIVE_UNITS = {'vk_exec.c', 'vk_exec_draw.c', 'vk_exec_xfer.c', 'vk_memory.c', 'vk_texture.c'}",
                      "NATIVE_UNITS = {'vk_exec.c', 'vk_exec_draw.c', 'vk_texture.c'}")]:
        recipe = replace(recipe, old, new)
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n', '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, DEPTH_PARENT,
        DEPTH_SHA, DEPTH_INPUT, DEPTH_ARCHIVE, OPAQUE_SHA)
    control = previous["baseline_link_control"]
''')
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
