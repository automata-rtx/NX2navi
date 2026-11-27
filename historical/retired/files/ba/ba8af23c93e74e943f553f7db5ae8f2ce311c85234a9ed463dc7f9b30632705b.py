"""Stage exact ordinary physical writers and attachment diagnostics after area cadence."""

from hashlib import sha256
import json
from pathlib import Path
import re


HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
PARENT = BUILD / 'resource-core-hybrid-area-result-cadence'
REFERENCE = BUILD / 'resource-core-hybrid-ordinary-physical-writers-on-area'
OUT = BUILD / 'resource-core-hybrid-ordinary-physical-writers-on-cadence'


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def read(path):
    return json.loads(path.read_text(encoding='utf8'))


def write(path, data):
    path.write_text(json.dumps(data, indent=2) + '\n', encoding='utf8')


def main():
    parent = read(PARENT / 'verified-build.json')
    assert digest(PARENT / 'input-manifest.json') == parent['input_manifest_sha256']
    assert digest(PARENT / 'source-overlay.zip') == parent['archive_sha256']
    effective = read(PARENT / 'input-manifest.json')['effective_source_inputs']
    layers = ['plain-writers-on-6b97', 'draw-decline-causal-on-6b97']
    inputs, files, pinned = {}, {}, {}
    for name in layers:
        layer = HERE / name
        manifest = layer / 'composition-manifest.json'
        recorded = read(manifest)
        assert recorded['parent_exe_sha256'] == parent['sha256']
        inputs[name] = digest(manifest)
        for relative, hashes in recorded['files'].items():
            assert relative not in files and hashes['parent'] == effective[relative]
            assert digest(layer / relative) == hashes['candidate'] != hashes['parent']
            files[relative] = layer / relative
            pinned[relative] = hashes['candidate']
    composition = {'effective_lane_sha256': pinned, 'parent_exe_sha256': parent['sha256'],
                   'authorized_inputs': inputs}
    pin = sha256(json.dumps(composition, sort_keys=True).encode()).hexdigest()[:16]
    assembly = OUT / 'integrated-inputs' / pin
    for relative, source in files.items():
        path = assembly / 'lane' / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        if path.exists():
            assert digest(path) == pinned[relative]
        else:
            path.write_bytes(source.read_bytes())
    write(assembly / 'composition.json', composition)
    write(assembly / 'lane.json', {'layout_changes': False, 'files': list(files)})

    recipe = (REFERENCE / 'build_candidate.py').read_text(encoding='utf8')
    for variable, value in {'RESULT_PARENT': f'OUT.parent / {PARENT.name!r}',
                            'RESULT_SHA': repr(parent['sha256']),
                            'RESULT_INPUT': repr(parent['input_manifest_sha256']),
                            'RESULT_ARCHIVE': repr(parent['archive_sha256'])}.items():
        recipe, changes = re.subn(rf'^{variable} = .*$', f'{variable} = {value}', recipe, flags=re.M)
        assert changes == 1, variable
    (OUT / 'build_candidate.py').write_text(recipe, encoding='utf8')
    print(assembly)


if __name__ == '__main__':
    main()
