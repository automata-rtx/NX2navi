"""Run the complete existing budget suite plus the immediate required-admission controls."""

from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory


HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
BASE = HERE.with_name('resource-core-hybrid-area-result-cadence') / 'baseline-d2ce226d'
LANE = HERE / 'based-on-6b97/runtime'
sys.path.insert(0, str(REPO / 'tools/protected_harness'))
from isolated_desktop import launch
from protected_launch import MIB, require_start_commit, wait_with_commit_guard


def main():
    compiler = Path(os.environ['LOCALAPPDATA']) / 'Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe'
    env = dict(os.environ, PATH=str(compiler.parent) + os.pathsep + os.environ['PATH'])
    original = (REPO / 'tests/resource_core_budget_check.c').read_text(encoding='utf8')
    original = original.replace('../runtime/resource_core_budget', 'resource_core_budget')
    anchor = 'int main(void) {'
    assert original.count(anchor) == 1
    body = original.replace(anchor, (HERE / 'host_cases.inc').read_text(encoding='utf8') + '\n' +
                            anchor + '\n    immediate_required_reclaim();')
    with TemporaryDirectory(prefix='required-reclaim-host-', dir=HERE) as temp:
        private = Path(temp).resolve(strict=True)
        source, binary = private / 'check.c', private / 'check.exe'
        source.write_text(body, encoding='utf8')
        compilation = [str(compiler), '-std=c17', '-O0', '-I', str(LANE), '-I', str(BASE / 'runtime'),
                       str(source), '-o', str(binary)]
        observations = []
        for command in (compilation, [str(binary)]):
            reserve = 1024
            observed = {'before_launch_mib': require_start_commit(512 + reserve, reserve_mib=reserve)}
            with (private / 'check.log').open('wb') as log, launch(command, cwd=private, env=env, stdout=log,
                    commit_limit_bytes=512 * MIB) as process:
                observed['exit_code'] = wait_with_commit_guard(process, 12, observed, reserve_mib=reserve, poll_seconds=0.05)
            observed['isolated'] = process.test_desktop
            observed['log'] = (private / 'check.log').read_text(encoding='utf8', errors='replace')
            print(observed['log'], end='')
            if observed['exit_code']:
                raise SystemExit(observed['exit_code'])
            observations.append(observed)
    proof = {'budget_source': sha256((LANE / 'resource_core_budget.c').read_bytes()).hexdigest(),
             'production_helpers_and_controlled_telemetry': observations}
    (HERE / 'host-check.json').write_text(json.dumps(proof, indent=2) + '\n', encoding='utf8')


if __name__ == '__main__':
    main()
