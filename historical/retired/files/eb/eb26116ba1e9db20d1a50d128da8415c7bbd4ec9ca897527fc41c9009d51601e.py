"""Run the offscreen native numeric oracle and retain its compact proof."""
import argparse
import json
from pathlib import Path
from runpy import run_path
import subprocess
from types import SimpleNamespace


HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('native', type=Path)
    args = parser.parse_args()
    native = args.native.resolve(strict=True)
    base = BUILD / 'resource-core-hybrid-05-on-06/focused-native/run.py'
    functions = run_path(str(base), run_name='native_volume_fixture')
    run_probe = functions['run_probe']
    overrides = {'NX2NAVI_VOLUME_SAMPLE_OBS': '1', 'NX2NAVI_TEX_FLAT3D': '1',
                 'NX2NAVI_PIPE_BINARIES': '0', 'NX2NAVI_PIPELINE_CACHE': str(native / 'pipeline-cache.bin')}

    def run_child(*current, **named):
        named['env'].update(overrides)
        return subprocess.run(*current, **named)

    run_probe.__globals__['subprocess'] = SimpleNamespace(run=run_child, STDOUT=subprocess.STDOUT)
    run_probe(native, False, False, False, False)
    receipt = native / 'run.json'
    proof = json.loads(receipt.read_bytes())
    data = (native / 'probe.log').read_text(encoding='utf-8')
    proof['volume_settings'] = overrides
    proof['volume_issues'] = [row for row in data.splitlines()
                              if 'volume-sample issued' in row and 'mode=pooled-shader' not in row]
    for name in ('captured-cpu', 'native-image', 'ordered-flat-copy'):
        assert any(f'origin={name}' in row for row in proof['volume_issues']), name
    assert proof['exit_code'] == 0
    receipt.write_text(json.dumps(proof, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
