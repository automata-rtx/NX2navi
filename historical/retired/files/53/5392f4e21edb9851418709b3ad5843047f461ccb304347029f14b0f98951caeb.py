"""Run the numeric direct-native fixture in its private profile."""
import argparse
import json
from pathlib import Path
from runpy import run_path
import subprocess
from types import SimpleNamespace


HERE = Path(__file__).resolve().parent


def main():
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument('native', type=Path)
    args.add_argument('--origin', choices=('mapped', 'opaque'))
    options = args.parse_args()
    native = options.native.resolve(strict=True)
    functions = run_path(str(HERE.parent / 'resource-core-hybrid-05-on-06/focused-native/run.py'))
    run_probe = functions['run_probe']
    overrides = {'NX2NAVI_DIRECT_NATIVE_SAMPLE_OBS': '1', 'NX2NAVI_PIPE_BINARIES': '0',
                 'NX2NAVI_PIPELINE_CACHE': str(native / 'pipeline-cache.bin')}
    if options.origin:
        overrides['NX2NAVI_DIRECT_ORIGIN_MAPPED'] = str(int(options.origin == 'mapped'))

    def run_child(*call, **named):
        named['env'].update(overrides)
        return subprocess.run(*call, **named)

    run_probe.__globals__['subprocess'] = SimpleNamespace(run=run_child, STDOUT=subprocess.STDOUT)
    run_probe(native, False, False, False, False)
    receipt = native / 'run.json'
    proof = json.loads(receipt.read_bytes())
    proof['settings'].update({key.removeprefix('NX2NAVI_'): value for key, value in overrides.items()})
    proof['selected_native_views'] = [row for row in (native / 'probe.log').read_text(encoding='utf-8').splitlines()
                                     if 'direct-native sample issued' in row]
    assert proof['exit_code'] == 0 and len(proof['selected_native_views']) == 4
    receipt.write_text(json.dumps(proof, indent=2) + '\n', encoding='utf-8')
    if options.origin:
        receipt.replace(native / f'{options.origin}-run.json')
        (native / 'probe.log').replace(native / f'{options.origin}-probe.log')


if __name__ == '__main__':
    main()
