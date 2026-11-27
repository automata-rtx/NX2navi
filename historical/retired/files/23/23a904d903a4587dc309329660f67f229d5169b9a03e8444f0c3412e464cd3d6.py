"""Check the exact-parent unnamed Vulkan pooled dispatch fixture on a private desktop."""

from argparse import ArgumentParser
from hashlib import file_digest
import json
import os
from pathlib import Path
import re
import runpy
from shutil import copy2
import subprocess
import sys


HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
WORKTREE = BUILD.parent
PROJECT = WORKTREE.parents[1]


def sha(path):
    with path.open('rb') as stream:
        return file_digest(stream, 'sha256').hexdigest()


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('candidate', type=Path, nargs='?', default=HERE)
    parser.add_argument('--driver', type=Path, required=True, help='verified synthetic probe derivative')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--mutation', action='store_true', help='require the same-part old/new set witness')
    mode.add_argument('--history-prefix', action='store_true', help='require the held original authored cut')
    parser.add_argument('--check', type=Path, help='verify an existing probe log without launching')
    args = parser.parse_args()
    candidate = args.candidate.resolve(strict=True)
    if candidate.parent != BUILD or not candidate.name.startswith('resource-core-hybrid-'):
        parser.error('Expected a normal candidate from this worktree')
    proof = json.loads((candidate / 'verified-build.json').read_bytes())
    driver = args.driver.resolve(strict=True)
    assert driver.parent == candidate / 'focused-native'
    fixture = json.loads((driver / 'verified-build.json').read_bytes())
    executable = driver / 'ocarina.exe'
    assert sha(candidate / 'ocarina.exe') == proof['sha256'] == fixture['pinned_candidate_sha256']
    assert sha(executable) == fixture['sha256']
    assert sha(driver / 'probe-sources.zip') == fixture['source_archive_sha256']
    case = candidate / 'focused-native' / fixture['sha256'][:16]
    attempt = 1
    while (case / f'attempt-{attempt}').exists():
        attempt += 1
    stage = args.check.resolve(strict=True).parent if args.check else case / f'attempt-{attempt}'
    log = args.check or stage / 'probe.log'
    status = stage / 'exit-code'
    if not args.check:
        stage.mkdir(parents=True)
        binary = stage / executable.name
        os.link(executable, binary)
        seed = json.loads((BUILD / 'resource-core-hybrid-03/gameplay/resource-path-game-stage.json').read_bytes())
        allowed = re.compile(r'sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll', re.I)
        for name, digest in seed['file_sha256'].items():
            if allowed.fullmatch(name) or name in {'romfs-index.bin', 'romfs-check.json'}:
                source = Path(seed['stage']) / name
                assert sha(source) == digest
                copy2(source, stage / name)
                assert sha(stage / name) == digest
        for name in ('romfs', 'exefs'):
            target = Path(seed['asset_links'][name]).resolve(strict=True)
            destination = stage / name
            link_env = dict(os.environ, NX2_PROBE_ASSET_TARGET=str(target), NX2_PROBE_ASSET_LINK=str(destination))
            subprocess.run(['powershell.exe', '-NoProfile', '-NonInteractive', '-Command',
                            "$ErrorActionPreference='Stop'; New-Item -ItemType Junction "
                            "-Path $env:NX2_PROBE_ASSET_LINK -Target $env:NX2_PROBE_ASSET_TARGET | Out-Null"],
                           env=link_env, check=True)
            assert destination.resolve(strict=True) == target
        profile = stage / 'profile'
        profile.mkdir()
        env = {k: v for k, v in os.environ.items() if not k.startswith('NX2NAVI_')}
        settings = {'PROBE_POOL_DISPATCH': '1', 'POOL_COMPATIBILITY_OBS': '1', 'VK_VALIDATION': '1',
                    'REPLAY_ASYNC': '0', 'REPLAY_PIPE': '0', 'REPLAY_WORKERS': '0', 'PIPE_PREBUILD': '0',
                    'FRAMEGEN': 'off', 'DLAA': '0', 'FSR4': '0', 'FULLSCREEN': '0', 'INPUT': 'none',
                    'FEEDBACK': '0', 'WB_SPLIT': '0', 'VK_RECORDER': '0', 'SHADER_CACHE': str(stage / 'shader-cache')}
        if args.history_prefix:
            settings.update(TEXTURE_TABLE_TRACE='1', TEXTURE_TABLE_TRACE_CELL='17')
        env.update({f'NX2NAVI_{name}': value for name, value in settings.items()})
        launch = runpy.run_path(str(WORKTREE / 'tools/protected_harness/isolated_desktop.py'))['launch']
        sys.path.insert(0, str(PROJECT / 'tools'))
        import run_game
        run_game.GPU_LOCK = PROJECT / 'build/.gpu-run.lock'
        lease = run_game.take_gpu_lock(stage)
        try:
            with log.open('w', encoding='utf-8') as output:
                with launch([str(binary), '--profile', str(profile), '--probe-vkexec'],
                            cwd=stage, env=env, stdout=output) as process:
                    process.wait(timeout=45)
                status.write_text(str(process.returncode), encoding='ascii')
        finally:
            run_game.release_gpu_lock(lease)
        assert sha(binary) == fixture['sha256']
    records = log.read_text(encoding='utf-8', errors='replace')
    assert not status.exists() or int(status.read_text(encoding='ascii')) == 0, (
        records.rsplit('FATAL:', 1)[-1].splitlines()[0].strip() if 'FATAL:' in records else
        'Native probe exited before accepting the numeric fixture')
    shares = [dict(pair.split('=', 1) for pair in line.split('pool-compatibility selected ', 1)[1].split())
              for line in records.splitlines() if 'pool-compatibility selected ' in line]
    if args.history_prefix:
        shares = [dict(pair.split('=', 1) for pair in line.split('texture-table issued ', 1)[1].split())
                  for line in records.splitlines() if 'texture-table issued ' in line]
        first, resumed, newest = shares
        assert first['pool_id'] == resumed['pool_id'] == newest['pool_id'] != '0'
        assert first['authored'] == resumed['authored'] != newest['authored']
        assert int(resumed['queue_prefix']) > 0 and first['part'] != resumed['part']
        assert 'texture-table prefix-retained cell=17' in records
        assert 'historical cell reused after queue point=' + resumed['queue_prefix'] in records
        assert 'historical named pool checked 96 exact RGBA values and 48 unchanged-cell controls' in records
        vectors, controls = 96, 48
    elif args.mutation:
        old, new = shares
        assert old['scene'] == new['scene'] and old['part'] == new['part'] and int(old['part']) > 0
        assert old['set'] != new['set'] and int(old['ordinal']) < int(new['ordinal'])
        assert all(row['authored_pool'] == '0' and row['live_views'] == '2' for row in shares)
        assert 'immutable unnamed pool checked 64 exact RGBA values and 32 unchanged-cell controls' in records
        vectors, controls = 64, 32
    else:
        assert any(row['authored_pool'] == '0' and int(row['part']) > 0 and int(row['live_views']) >= 2
                   for row in shares), 'No unnamed real recording part owned both selected native descriptors'
        assert 'ordered pooled DispatchIndirect wrote 32 exact RGBA values' in records
        vectors, controls = 32, 0
    result = {'passed': True, 'candidate': proof['sha256'], 'driver': fixture['sha256'],
              'exact_rgba_vectors': vectors, 'selected_sets': shares, 'unchanged_cell_controls': controls,
              'log_sha256': sha(log),
              'validation_layer_unavailable': 'VK_LAYER_KHRONOS_validation is not installed' in records}
    if not args.check:
        (stage / 'numeric.json').write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
    print(json.dumps(result))


if __name__ == '__main__':
    main()
