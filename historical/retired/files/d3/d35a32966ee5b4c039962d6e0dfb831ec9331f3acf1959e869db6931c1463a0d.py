"""Check the exact reclaim composition using captured compiler arguments."""

from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
import runpy
import subprocess
import sys
from tempfile import TemporaryDirectory


HERE = Path(__file__).resolve().parent
PARENT = HERE.with_name('resource-core-hybrid-area-result-cadence')
LANE = HERE / 'based-on-6b97'
sys.path.insert(0, str(HERE.parents[1] / 'tools/protected_harness'))
from isolated_desktop import launch
from protected_launch import MIB, require_start_commit, wait_with_commit_guard


def read(path):
    return json.loads(path.read_text(encoding='utf8'))


def main(focused, prewarm):
    recipe = runpy.run_path(str(PARENT / 'build_candidate.py'))
    base = recipe['BASELINE'] / 'runtime'
    source = recipe['SOURCE'] / 'runtime'
    captures = read(recipe['HYBRID'] / 'input-manifest.json')
    parent = read(PARENT / 'input-manifest.json')
    composition = read(LANE / 'composition-manifest.json')
    assert composition['parent_exe_sha256'] == parent['sha256']
    layers = (base, PARENT / 'inputs/runtime') if prewarm else (base, PARENT / 'inputs/runtime', LANE / 'runtime')
    files = {p.name: p for layer in layers
             for p in layer.iterdir() if p.is_file()}
    if not prewarm:
        for relative, proof in composition['files'].items():
            assert proof['parent'] == parent['effective_source_inputs'][relative]
            assert sha256(files[Path(relative).name].read_bytes()).hexdigest() == proof['candidate']
    fixture = {}
    units = composition['rebuild_units'] + ['vk_sync.c']
    if focused:
        fixture = read(HERE / 'fixture/manifest.json')
        for name, digest in fixture.items():
            path = HERE / 'fixture/runtime' / name
            assert sha256(path.read_bytes()).hexdigest() == digest
            files[name] = path
        units.append('vk_exec_probe.c')
    if prewarm:
        chosen = HERE / 'prewarm-fixture'
        evidence = read(chosen / 'manifest.json')
        assert evidence['parent'] == parent['sha256']
        fixture = evidence['files']
        for name, digest in fixture.items():
            target = chosen / 'runtime' / name
            assert sha256(target.read_bytes()).hexdigest() == digest
            files[name] = target
        units = ['vk_pipeline.c', 'vk_exec_probe.c', 'gfx_shader.c']
    receipts = {}
    with TemporaryDirectory(prefix='required-reclaim-syntax-', dir=HERE) as temp:
        private = Path(temp).resolve(strict=True)
        overlay = private / 'overlay.json'
        recipe['write_json'](overlay, {'version': 0, 'use-external-names': False, 'case-sensitive': False,
            'roots': [{'type': 'file', 'name': str(source / name), 'external-contents': str(path)}
                      for name, path in sorted(files.items())]})
        env = recipe['link_environment'](captures)
        for name in units:
            command = captures['compile'].get(name, captures['compile']['vk_texture.c']).copy()
            command[command.index('-ivfsoverlay') + 1] = str(overlay)
            index = command.index('-o')
            command[index:index + 2] = ['-fsyntax-only']
            command.remove('-c')
            command[-1] = str(source / name)
            # The exact captured production syntax suite peaked at 71.5 MiB for one unit.
            limit, reserve = 256, 1024
            report = {'before_launch_mib': require_start_commit(limit + reserve, reserve_mib=reserve)}
            out = private / 'clang.log'
            with out.open('wb') as log, launch(command, cwd=private, env=env, stdout=log,
                    commit_limit_bytes=limit * MIB) as process:
                report['exit_code'] = wait_with_commit_guard(process, 15, report, reserve_mib=reserve, poll_seconds=0.05)
            if report['exit_code']:
                print(out.read_text(encoding='utf8', errors='replace'), flush=True)
                raise subprocess.CalledProcessError(report['exit_code'], command)
            report['peak_commit_bytes'] = process.test_desktop['job_peak_commit_bytes']
            receipts[name] = report
    report_name = 'prewarm-source-check.json' if prewarm else 'fixture-source-check.json' if focused else 'source-check.json'
    recipe['write_json'](HERE / report_name, {'composition': None if prewarm else composition,
                                             'fixture': fixture, 'guarded_syntax': receipts})
    print('Captured syntax passed for', ', '.join(receipts))


if __name__ == '__main__':
    cli = ArgumentParser(description=__doc__)
    mode = cli.add_mutually_exclusive_group()
    mode.add_argument('--fixture', action='store_true')
    mode.add_argument('--prewarm', action='store_true')
    args = cli.parse_args()
    main(args.fixture, args.prewarm)
