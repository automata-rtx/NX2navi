"""Run a bounded required-allocation validation job on a private Win32 desktop."""

from argparse import ArgumentParser
from hashlib import file_digest
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


HERE = Path(__file__).resolve().parent
WORKTREE = HERE.parents[1]
PROJECT = WORKTREE.parents[1]
sys.path[:0] = [str(WORKTREE / 'tools/protected_harness'), str(PROJECT / 'tools')]
from isolated_desktop import launch
from protected_launch import MIB, require_start_commit, wait_with_commit_guard
import run_game


def digest(path):
    with path.open('rb') as stream:
        return file_digest(stream, 'sha256').hexdigest()


def private_job(command, directory, env, output, limit, timeout):
    reserve = 1024
    commit = {'before_launch_mib': require_start_commit(limit + reserve, reserve_mib=reserve),
              'job_limit_mib': limit, 'external_reserve_mib': reserve}
    with output.open('xb') as stream, launch(command, cwd=directory, env=env, stdout=stream,
            commit_limit_bytes=limit * MIB) as process:
        code = wait_with_commit_guard(process, timeout, commit, reserve_mib=reserve, poll_seconds=0.05)
    return code, commit, process.test_desktop


def build(driver, prewarm=False):
    log = HERE / f'{driver.name}-link.log'
    command = [sys.executable, '-B', str(HERE / 'build_native.py'), str(driver)]
    if prewarm:
        command.append('--prewarm')
    code, commit, isolation = private_job(command, HERE, os.environ, log, 1280, 180)
    print(log.read_text(encoding='utf8', errors='replace'), end='')
    log.with_suffix('.json').write_text(json.dumps({'exit_code': code, 'isolation': isolation, 'commit': commit},
                                                 indent=2) + '\n')
    if code:
        raise SystemExit(code)


def run(driver, mode):
    proof = json.loads((driver / 'verified-build.json').read_text())
    executable = driver / 'ocarina.exe'
    assert digest(executable) == proof['sha256'] and digest(driver / 'probe-sources.zip') == proof['archive']
    reference = HERE.with_name('resource-core-hybrid-area-result-cadence')
    source = json.loads((reference / 'verified-build.json').read_text())
    assert proof['parent'] == source['sha256']
    dependency = json.loads((HERE.with_name('resource-core-hybrid-03') / 'gameplay/resource-path-game-stage.json').read_text())
    dll_dir = Path(dependency['stage'])
    for name, expected in dependency['file_sha256'].items():
        if re.fullmatch(r'sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll',
                        name, re.IGNORECASE):
            assert digest(dll_dir / name) == expected
    require_start_commit(2048, reserve_mib=1024)
    out = driver / f'run-{mode}'
    out.mkdir()
    profile = out / 'profile'
    profile.mkdir()
    log = out / 'probe.log'
    settings = dict(PROBE_REQUIRED_RECLAIM=str(mode), REQUIRED_RECLAIM_TRACE='1', MEMORY='mirror',
                    PIPE_PREBUILD='0', PIPE_SYNC='1', VK_VALIDATION='1', REPLAY_ASYNC='0',
                    DLAA='0', FSR4='0', FRAMEGEN='off', INPUT='none',
                    SHADER_CACHE=str(out / 'shader-cache'))
    env = {key: val for key, val in os.environ.items() if not key.startswith('NX2NAVI_')}
    env.update({f'NX2NAVI_{key}': val for key, val in settings.items()})
    env['PATH'] = str(dll_dir) + os.pathsep + env['PATH']
    run_game.GPU_LOCK = PROJECT / 'build/.gpu-run.lock'
    lease = run_game.take_gpu_lock(out)
    try:
        code, commit, isolation = private_job([str(executable), '--profile', str(profile), '--probe-vkexec'],
                                             out, env, log, 1024, 45)
    finally:
        run_game.release_gpu_lock(lease)
    raw = log.read_text(encoding='utf8', errors='replace')
    receipt = {'mode': mode, 'driver': proof['sha256'], 'log_sha256': digest(log), 'commit': commit,
               'isolation': isolation, 'exit_code': code}
    line = re.search(r'required-reclaim-probe: mode=(\d+) domain=(\d+) bytes_released=(\d+) held=1 allocated=(-?\d+) '
                     r'pixels=(\d+) guard_bytes=(\d+)', raw)
    if line is not None:
        actual, domain, released, result, pixels, guards = map(int, line.groups())
        receipt['numeric'] = dict(mode=actual, domain=domain, released=released, result=result, pixels=pixels, guards=guards)
        receipt['passed'] = (not code and mode == actual and guards > 4096 and (
            (mode == 3 and not released and result == 1 and not pixels) or
            (mode in (1, 2) and released > 0 and result == 0 and pixels == 260 * 260 and
             re.search(r'resource-core required-image reclaim mask=0x2 remaining=(?:0x)?0\b', raw) is not None)))
    (out / 'run.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf8')
    print(json.dumps(receipt, indent=2), flush=True)
    if not receipt.get('passed'):
        raise SystemExit(1)


def prewarm(driver):
    # The renderer's optional reservation still requires its own roughly 4 GiB operating margin.
    require_start_commit(5248, reserve_mib=1024)
    proof = json.loads((driver / 'verified-build.json').read_text())
    binary = driver / 'ocarina.exe'
    assert proof['source']['maximum_pipelines'] == 8 and proof['source']['parent'] == proof['parent']
    assert digest(binary) == proof['sha256'] and digest(driver / 'probe-sources.zip') == proof['archive']
    reference = HERE.with_name('resource-core-hybrid-area-result-cadence')
    closure = json.loads((reference / 'gameplay/resource-path-game-stage.json').read_text())
    source = Path(closure['stage'])
    from hashlib import sha256
    seed = closure['shader_cache_seed_sha256']
    key = sha256(json.dumps(seed, sort_keys=True).encode()).hexdigest()
    pack = Path('D:/NX2NaviPrivateDiagnostics/resource-path-cache') / key / 'seed/shader-cache.pack'
    assert pack.is_file() and not pack.is_symlink() and pack.resolve(strict=True) == pack
    with pack.open('rb') as handle:
        assert handle.read(8) == b'TKSPACK1'
    identity = pack.stat()

    out = driver / 'prewarm-run'
    attempt = 2
    while out.exists():
        out = driver / f'prewarm-run-{attempt}'
        attempt += 1
    out.mkdir()
    records = out / 'records'
    records.mkdir()
    for name in ('shader-answers.bin', 'shader-prepared.bin'):
        original = source / name
        checksum = closure['file_sha256'][name]
        assert digest(original) == checksum
        shutil.copyfile(original, records / name)
        assert digest(records / name) == checksum
    libraries = {'sdl3.dll', 'libgcc_s_seh-1.dll', 'libopus-0.dll', 'libstdc++-6.dll',
                 'libvpx-1.dll', 'libwinpthread-1.dll', 'libzstd.dll'}
    known = {name.casefold(): (name, checksum) for name, checksum in closure['file_sha256'].items()}
    for library in libraries:
        name, checksum = known[library]
        assert digest(source / name) == checksum
    for name in ('nx2navi_xlate.exe', 'nx2navi_xlate.id'):
        assert digest(source / name) == closure['file_sha256'][name]
    env = {key: val for key, val in os.environ.items() if not key.startswith('NX2NAVI_')}
    settings = dict(PROBE_PREWARM_MEMORY='1', PROBE_PREWARM_PACK=str(pack),
                    PROBE_PREWARM_RECORDS=str(records / 'pipeline-keys.bin'), SHADER_CARRY='0',
                    XLATE=str(source / 'nx2navi_xlate.exe'),
                    SHADER_CACHE=str(out / 'shader-cache'), PIPELINE_CACHE=str(out / 'pipeline-cache.bin'),
                    PIPE_PREBUILD='0', LIB_PREBUILD='0', LIB_WARM='0', PIPE_BINARIES='0',
                    MEMORY='mirror', VK_RECORDER='0', REPLAY_ASYNC='0', INPUT='none',
                    DLAA='0', FSR4='0', FRAMEGEN='off')
    env.update({f'NX2NAVI_{key}': val for key, val in settings.items()})
    env['PATH'] = str(source) + os.pathsep + env['PATH']
    profile = out / 'profile'
    profile.mkdir()
    run_game.GPU_LOCK = PROJECT / 'build/.gpu-run.lock'
    lease = run_game.take_gpu_lock(out)
    log = out / 'probe.log'
    try:
        require_start_commit(5248, reserve_mib=1024)
        code, commit, isolation = private_job([str(binary), '--profile', str(profile), '--probe-vkexec'],
                                             out, env, log, 1024, 45)
    finally:
        run_game.release_gpu_lock(lease)
    end = pack.stat()
    assert (identity.st_ino, identity.st_size, identity.st_mtime_ns) == (end.st_ino, end.st_size, end.st_mtime_ns)
    text = log.read_text(encoding='utf8', errors='replace')
    evidence = [line for line in text.splitlines() if line.startswith('prewarm-memory:')]
    operations = [dict(re.findall(r'(\w+)=([^\s]+)', line)) for line in evidence]
    creates = [row for row in operations if row.get('operation') == 'after-driver-create' and row.get('created') == '1']
    destroys = [row for row in operations if row.get('operation') == 'after-immediate-destroy']
    group = {row.get('operation'): row for row in operations if 'retained-destroy' in row.get('operation', '')}
    memo = dict(created=len(creates), immediate_destroyed=len(destroys))
    if len(group) == 2:
        before, after = group['before-retained-destroy'], group['after-retained-destroy']
        memo['retained_destroy_process_delta_mib'] = round(float(after['process_mib']) - float(before['process_mib']), 2)
        memo['retained_destroy_heap_free_delta_bytes'] = int(after['device_free_bytes']) - int(before['device_free_bytes'])
    receipt = {'driver': proof['sha256'], 'log_sha256': digest(log), 'readonly_compact_input': seed['shader-cache.pack'],
               'translator_id_file_sha256': closure['file_sha256']['nx2navi_xlate.id'],
               'runner_sha256': digest(Path(__file__)), 'commit': commit, 'isolation': isolation,
               'exit_code': code, 'operations': evidence, 'measurement': memo}
    (out / 'run.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(*evidence, sep='\n', flush=True)
    if code or len(creates) != 8 or len(destroys) != 4:
        raise SystemExit(1)


if __name__ == '__main__':
    cli = ArgumentParser(description=__doc__)
    cli.add_argument('driver', type=Path)
    choices = cli.add_mutually_exclusive_group(required=True)
    choices.add_argument('--build', action='store_true')
    choices.add_argument('--build-prewarm', action='store_true')
    choices.add_argument('--prewarm', action='store_true')
    choices.add_argument('--mode', type=int, choices=(1, 2, 3))
    args = cli.parse_args()
    driver = args.driver.resolve()
    if driver.parent != HERE:
        cli.error('Use a private derivative directory in this stage')
    if args.build or args.build_prewarm:
        build(driver, args.build_prewarm)
    elif args.prewarm:
        prewarm(driver)
    else:
        run(driver, args.mode)
