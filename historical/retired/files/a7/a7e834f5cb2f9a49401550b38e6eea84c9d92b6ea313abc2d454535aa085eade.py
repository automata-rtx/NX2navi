"""Compose the native graphics residency changes on the exact accepted normal build."""

import json
from pathlib import Path
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-texture-pressure-service'
PARENT_SHA = 'f9bd08dd419add3ef9f994be1738757605f59864595ae3c06bc1fc8f2b734916'
helpers = runpy.run_path(str(PARENT / 'compose.py'))
digest, read, replace, write = (helpers[name] for name in ('digest', 'read', 'replace', 'write'))
graphics = runpy.run_path(str(HERE / 'graphics.py'))
libraries = runpy.run_path(str(HERE / 'libraries.py'))


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    effective = read(manifest)['effective_source_inputs']
    transforms = {'vk.h': 'header', 'vk_exec_draw.c': 'draw', 'vk_pipeline.c': 'pipeline'}
    payloads = {}
    with ZipFile(archive) as bundle:
        for filename, transform in transforms.items():
            name = 'runtime/' + filename
            raw = bundle.read(name)
            assert digest(raw) == effective[name]
            text = graphics[transform](raw.decode(), replace)
            if transform == 'pipeline':
                text = libraries['pipeline'](text, replace)
            payloads[name] = text.encode()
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
    settings = {'GRAPHICS_PARENT': f'OUT.parent / {PARENT.name!r}', 'GRAPHICS_SHA': repr(proof['sha256']),
                'GRAPHICS_INPUT': repr(proof['input_manifest_sha256']), 'GRAPHICS_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-bf4f355f"\n',
        ''.join(f'{key} = {value}\n' for key, value in settings.items()) + 'BASELINE = OUT / "baseline-f9bd08dd"\n')
    for old, new in [('with ZipFile(PRESSURE_PARENT /', 'with ZipFile(GRAPHICS_PARENT /'),
                     ('check_runnable(PRESSURE_PARENT, PRESSURE_SHA)', 'check_runnable(GRAPHICS_PARENT, GRAPHICS_SHA)'),
                     ('"exe_sha256": PRESSURE_SHA, "inputs"', '"exe_sha256": GRAPHICS_SHA, "inputs"'),
                     ('"parent_exe_sha256": PRESSURE_SHA,', '"parent_exe_sha256": GRAPHICS_SHA,'),
                     ('"parent": PRESSURE_SHA,', '"parent": GRAPHICS_SHA,'),
                     ('baseline {PRESSURE_SHA[:8]}', 'baseline {GRAPHICS_SHA[:8]}'),
                     ("NATIVE_UNITS = {'vk_texture.c'}", "NATIVE_UNITS = {'vk_exec_draw.c', 'vk_pipeline.c'}")]:
        recipe = replace(recipe, old, new)
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n', '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, GRAPHICS_PARENT,
        GRAPHICS_SHA, GRAPHICS_INPUT, GRAPHICS_ARCHIVE, PRESSURE_SHA)
    control = previous["baseline_link_control"]
''')
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
