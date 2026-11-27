"""Run the named exact-material test on a private background desktop."""
import argparse
import json
from pathlib import Path
from runpy import run_path
import subprocess
import sys
from types import SimpleNamespace


HERE = Path(__file__).resolve().parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('native', type=Path)
    parser.add_argument('--fallback', action='store_true', help='exercise the native-only path under actual commit pressure')
    options = parser.parse_args()
    native = options.native.resolve(strict=True)
    sys.path.insert(0, str(HERE.parent.parent / 'tools/protected_harness'))
    from isolated_desktop import launch
    from protected_launch import MIB, require_start_commit, wait_with_commit_guard

    generic = run_path(str(HERE.parent / 'resource-core-hybrid-05-on-06/focused-native/run.py'))
    run_probe = generic['run_probe']
    settings = {'BACKGROUND_WINDOW': '1', 'INPUT': 'none', 'PIPE_BINARIES': '0', 'PIPE_SKIP': 'none',
                'VRAM_HEADROOM': '0', 'POOL_CREATE_MS': '0', 'TEXTURE_TABLE_TRACE': '1',
                'TEXTURE_TABLE_TRACE_CELL': '18', 'PIPELINE_CACHE': str(native / 'pipeline-cache.bin')}
    if options.fallback:
        settings['NAMED_HELD_FALLBACK'] = '1'
    desktop, memory = {}, {}

    def child(args, *, cwd, env, stdout, stderr, timeout):
        env.update({f'NX2NAVI_{key}': value for key, value in settings.items()})
        # An immutable capture is optional and uses the existing commit margin, capped at 4096 MiB.
        # The fallback control needs only the protected external floor while it renders without a capture.
        reserve, child_limit = (1024 if options.fallback else 4224), 1024
        memory['before_launch_mib'] = require_start_commit(child_limit + reserve, reserve_mib=reserve)
        if options.fallback and memory['before_launch_mib'] >= 4096:
            raise ValueError('The native fallback mode waits for naturally low commit headroom')
        with launch(args, cwd=cwd, stdout=stdout, stderr=stderr, env=env, commit_limit_bytes=child_limit * MIB) as process:
            desktop['name'] = process.test_desktop
            try:
                code = wait_with_commit_guard(process, timeout, memory, reserve_mib=reserve, poll_seconds=0.05)
            finally:
                memory['peak_job_mib'] = process.peak_commit_bytes() / MIB
        return subprocess.CompletedProcess(args, code)

    run_probe.__globals__['subprocess'] = SimpleNamespace(run=child, STDOUT=subprocess.STDOUT)
    receipt_path = native / 'run.json'
    try:
        run_probe(native, False, False, False, False)
    finally:
        if receipt_path.is_file():
            receipt = json.loads(receipt_path.read_bytes())
            receipt['settings'].update(settings)
            receipt.update(test_desktop=desktop, commit_headroom=memory)
            receipt_path.write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
    receipt = json.loads(receipt_path.read_bytes())
    log = (native / 'probe.log').read_text(encoding='utf-8', errors='replace')
    if options.fallback:
        assert log.count('resource-core texture-table issued ') == 2
        assert 'ordinary=0' in log and 'named-native-fallback fixture passed pixels=2048' in log
        mode = 'native-fallback'
    else:
        assert log.count('resource-core texture-table issued ') == 4
        assert 'named-held registration=' in log and 'named-held fixture passed pixels=4096' in log
        mode = 'material-mutation'
    receipt['issued'] = [line for line in log.splitlines() if 'resource-core texture-table issued ' in line]
    (native / f'{mode}.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
