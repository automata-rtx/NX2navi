"""Compose the previously verified resource changes on the accepted cadence checkpoint."""

from hashlib import sha256
import json
from pathlib import Path
import re
import runpy


HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
PARENT = BUILD / 'resource-core-hybrid-area-result-cadence'
RECLAIM = BUILD / 'resource-core-hybrid-required-texture-reclaim'
NAMED = BUILD / 'resource-core-hybrid-named-admission'
DIRECT = BUILD / 'resource-core-hybrid-direct-sampled-native'
CS = BUILD / 'resource-core-hybrid-compute-storage-cancel-on-direct'
PREPAID = BUILD / 'resource-core-hybrid-compute-storage-prepaid-on-direct'


def digest(data):
    return sha256(data).hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def write(path, value):
    path.write_text(json.dumps(value, indent=2) + '\n', encoding='utf8')


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    assert proof['sha256'].startswith('6b9774fb') and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest((PARENT / 'source-overlay.zip').read_bytes()) == proof['archive_sha256']
    hashes = read(manifest)['effective_source_inputs']
    overlays = {}
    basis = {}

    def source(name):
        if name in overlays:
            return overlays[name]
        targets = (PARENT / 'inputs/runtime', PARENT / 'baseline-d2ce226d/runtime')
        path = next(root / name for root in targets if (root / name).is_file())
        raw = path.read_bytes()
        assert digest(raw) == hashes['runtime/' + name], name
        return raw.decode('utf8').replace('\r\n', '\n')

    def put(name, body):
        overlays[name] = body

    def apply(path, transforms):
        basis[path.parent.name + '/' + path.name] = digest(path.read_bytes())
        edits = runpy.run_path(str(path))
        for name, method in transforms.items():
            put(name, edits[method](source(name)))

    apply(NAMED / 'compose.py', {'vk_texture.c': 'texture', 'vk_texture_allocation.h': 'allocation',
          'vk_texture_table.h': 'table_header', 'texture_table_sample.inc': 'sample', 'texture_table_draw.inc': 'draw_table'})
    apply(RECLAIM / 'compose.py', {'vk_texture_allocation.h': 'image', 'resource_core_budget.c': 'budget_impl',
          'resource_core_budget.h': 'budget_api', 'vk_exec_draw.c': 'scratch', 'vk_usnap.c': 'arena'})
    apply(DIRECT / 'compose_origin.py', {'vk_texture.c': 'texture', 'vk_exec_draw.c': 'draw',
          'direct_sample_native.h': 'declaration', 'direct_native_draw.inc': 'binding', 'selected_native_sample.inc': 'evidence'})
    put('native_sample_origin.inc', (DIRECT / 'native_sample_origin.inc').read_text(encoding='utf8'))
    apply(NAMED / 'compose_hold.py', {'vk_texture_table.h': 'table_header', 'texture_table_view_hold.inc': 'view_hold',
          'texture_table_draw.inc': 'table', 'vk_exec_draw.c': 'draw', 'vk_texture_uses.h': 'uses'})

    def one(body, old, new):
        assert body.count(old) == 1, (old[:120], body.count(old))
        return body.replace(old, new, 1)

    def compute(path):
        script = path / 'compose.py'
        text = script.read_text(encoding='utf8')
        content = text[text.index('\nn=source('):text.index('\n(HERE/"lane.json")')]
        exec(compile(content, str(script), 'exec'), dict(HERE=path, source=source, put=put, one=one))

    with_non_compute = overlays.copy()
    try:
        compute(PREPAID)
        storage = PREPAID
    except (AssertionError, ValueError, StopIteration):
        overlays.clear()
        overlays.update(with_non_compute)
        compute(CS)
        storage = CS
    basis[storage.name + '/compose.py'] = digest((storage / 'compose.py').read_bytes())
    files = {'runtime/' + name: digest(body.encode('utf8')) for name, body in sorted(overlays.items())}
    composition = {'parent_exe_sha256': proof['sha256'], 'effective_lane_sha256': files,
                   'transforms': basis, 'compute_source': storage.name}
    token = digest(json.dumps(composition, sort_keys=True).encode())[:16]
    lane = HERE / 'integrated-inputs' / token
    for name, body in overlays.items():
        destination = lane / 'lane/runtime' / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        if destination.exists():
            assert digest(destination.read_bytes()) == files['runtime/' + name]
        else:
            destination.write_bytes(body.encode('utf8'))
    write(lane / 'composition.json', composition)
    write(lane / 'lane.json', {'layout_changes': False, 'files': list(files)})

    recipe = (RECLAIM / 'build_candidate.py').read_text(encoding='utf8')
    units = sorted({name for name in overlays if name.endswith('.c')} | {'vk_exec.c', 'vk_exec_xfer.c', 'vk_memory.c'})
    # The private image header is shared by replay, transfers, and memory sealing.
    recipe, count = re.subn(r'^NATIVE_UNITS = .*$', 'NATIVE_UNITS = {' + ', '.join(map(repr, units)) + '}', recipe, flags=re.M)
    assert count == 1
    includes = ''.join(f'    {name!r},\n' for name in files if not name.endswith('.c'))
    recipe = recipe.replace('NATIVE_PRIVATE = {\n', 'NATIVE_PRIVATE = {\n' + includes, 1)
    compile(recipe, str(HERE / 'build_candidate.py'), 'exec')
    (HERE / 'build_candidate.py').write_text(recipe, encoding='utf8')
    print(lane)
    print(f'{len(files)} source changes, {len(units)} TUs, {storage.name}')


if __name__ == '__main__':
    compose()
