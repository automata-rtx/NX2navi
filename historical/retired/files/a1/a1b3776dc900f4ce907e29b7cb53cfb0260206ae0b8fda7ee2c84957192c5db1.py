"""Check the bounded native derivative with the captured production Clang flags."""

from hashlib import sha256
import json
from pathlib import Path
import runpy
import subprocess
from tempfile import TemporaryDirectory


HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
RECIPE = runpy.run_path(str(ROOT / 'build_candidate.py'))
PATCH = runpy.run_path(str(HERE / 'patch_probe.py'))


def main():
    read = RECIPE['read_json']
    receipt = read(ROOT / 'source-check.json')
    capture = read(RECIPE['HYBRID'] / 'input-manifest.json')
    parent = ROOT.with_name('resource-core-hybrid-direct-sampled-on-volume')
    paths = list((ROOT / 'integrated-inputs').glob('*/composition.json'))
    overlays = []
    for manifest in paths:
        proof = read(manifest)
        if proof['parent'] == receipt['parent'] and proof['effective_lane_sha256'] == receipt['lane_inputs']:
            overlays.append(manifest.parent / 'lane/runtime')
    patch_root, = overlays
    layers = (RECIPE['BASELINE'] / 'runtime', parent / 'inputs/runtime', patch_root)
    effective = {path.name: path for layer in layers for path in layer.iterdir() if path.is_file()}

    def original(name):
        source = effective[name]
        content = source.read_bytes()
        assert sha256(content).hexdigest() == receipt['effective_source_inputs'][f'runtime/{name}'], source
        return content.decode('utf8')

    source = RECIPE['SOURCE'] / 'runtime'
    with TemporaryDirectory(prefix='captured-syntax-', dir=HERE) as directory:
        scratch = Path(directory)
        derived = scratch / 'runtime'
        PATCH['stage'](derived, original)
        effective.update({path.name: path for path in derived.iterdir() if path.is_file()})
        overlay = scratch / 'overlay.json'
        RECIPE['write_json'](overlay, {'version': 0, 'use-external-names': False, 'case-sensitive': False,
            'roots': [{'type': 'file', 'name': str(source / name), 'external-contents': str(path)}
                      for name, path in sorted(effective.items())]})
        commands = {}
        for name in ('memory.c', 'vk_exec.c', 'vk_exec_probe.c'):
            args = capture['compile'].get(name, capture['compile']['vk_texture.c']).copy()
            args[args.index('-ivfsoverlay') + 1] = str(overlay)
            at = args.index('-o')
            args[at:at + 2] = ['-fsyntax-only']
            args.remove('-c')
            args[-1] = str(source / name)
            subprocess.run(args, cwd=HERE, env=RECIPE['link_environment'](capture), check=True,
                           creationflags=subprocess.CREATE_NO_WINDOW)
            commands[name] = sha256((derived / name).read_bytes()).hexdigest()
        RECIPE['write_json'](HERE / 'source-check.json', {'parent': receipt['parent'], 'runtime': receipt['lane_inputs'],
                'fixture_units': commands, 'fixture_includes': {name: sha256((derived / name).read_bytes()).hexdigest()
                for name in ('focused_result_probe.inc', 'focused_result_triangle_spv.h')}})
        print('Captured syntax passed for', ', '.join(commands))


if __name__ == '__main__':
    main()
