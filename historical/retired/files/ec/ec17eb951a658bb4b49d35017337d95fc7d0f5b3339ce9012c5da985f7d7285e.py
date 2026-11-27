"""Build the exact private area fixture inside a bounded Win32 job."""

from datetime import datetime, timezone
import json
import os
from pathlib import Path
import subprocess
import sys


HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[2] / 'tools/protected_harness'))
from isolated_desktop import launch
from protected_launch import CommitPressure, MIB, require_start_commit, wait_with_commit_guard


def main(output):
    if not output.is_relative_to(HERE) or output.exists():
        raise ValueError('Use a fresh private derivative output path')
    # One captured C compile at a time, then one existing-object LLD invocation.
    compiler_limit_mib, external_reserve_mib = 1280, 1024
    before = require_start_commit(compiler_limit_mib + external_reserve_mib, reserve_mib=external_reserve_mib)
    tag = datetime.now(timezone.utc).strftime('%Y%m%d-%H%M%S-%f')
    log = HERE / f'build-guard-{tag}.log'
    receipt = {'before_launch_mib': before, 'job_limit_mib': compiler_limit_mib,
               'external_reserve_mib': external_reserve_mib}
    process = None
    try:
        argv = [sys.executable, '-B', str(HERE / 'build_driver.py'), str(output)]
        with log.open('xb') as stream, launch(argv, cwd=HERE, env=os.environ, stdout=stream,
                                              commit_limit_bytes=compiler_limit_mib * MIB) as process:
            receipt['exit_code'] = wait_with_commit_guard(process, 150, receipt, reserve_mib=external_reserve_mib,
                                                           poll_seconds=0.05)
    except CommitPressure as error:
        receipt['commit_refusal'] = error.receipt
        raise
    except subprocess.TimeoutExpired:
        receipt['timeout'] = True
        raise
    finally:
        if process is not None:
            receipt['isolation'] = process.test_desktop
        log.with_suffix('.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf8')
    print(log.read_text(encoding='utf8', errors='replace'), end='', flush=True)
    if receipt['exit_code']:
        raise SystemExit(receipt['exit_code'])


if __name__ == '__main__':
    main(Path(sys.argv[1]).resolve())
