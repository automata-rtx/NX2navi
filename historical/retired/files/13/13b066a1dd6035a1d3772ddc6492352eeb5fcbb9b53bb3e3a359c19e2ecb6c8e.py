"""Run one exact named-pool native pressure challenge."""
import argparse
import json
from pathlib import Path
from runpy import run_path
import subprocess
from types import SimpleNamespace


HERE = Path(__file__).resolve().parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('native', type=Path)
    native = parser.parse_args().native.resolve(strict=True)
    functions = run_path(str(HERE.parent / 'resource-core-hybrid-05-on-06/focused-native/run.py'))
    run_probe = functions['run_probe']
    overrides = {'NX2NAVI_PIPE_BINARIES': '0', 'NX2NAVI_PIPE_SKIP': 'none', 'NX2NAVI_VRAM_HEADROOM': '0',
                 'NX2NAVI_POOL_CREATE_MS': '0', 'NX2NAVI_TEXTURE_TABLE_TRACE': '1', 'NX2NAVI_TEXTURE_TABLE_TRACE_CELL': '18',
                 'NX2NAVI_PIPELINE_CACHE': str(native / 'pipeline-cache.bin')}

    def child(*call, **options):
        options['env'].update(overrides)
        return subprocess.run(*call, **options)

    run_probe.__globals__['subprocess'] = SimpleNamespace(run=child, STDOUT=subprocess.STDOUT)
    run_probe(native, False, False, False, False)
    receipt = native / 'run.json'
    proof = json.loads(receipt.read_bytes())
    proof['settings'].update({key.removeprefix('NX2NAVI_'): value for key, value in overrides.items()})
    rows = (native / 'probe.log').read_text(encoding='utf-8').splitlines()
    proof['shared_refusals'] = [row for row in rows if 'texture-table outcome=shared-capacity' in row]
    proof['actual_table_issues'] = [row for row in rows if 'texture-table issued' in row]
    refusal = proof['shared_refusals']
    issues = proof['actual_table_issues']
    assert proof['exit_code'] == 0 and len(refusal) == 1 and 'cell=18 ' in refusal[0] and 'pending=1 ' in '\n'.join(issues)
    receipt.write_text(json.dumps(proof, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
