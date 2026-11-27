"""Build the editable source once through make_game, replay both saves, and trim disposable objects."""

from argparse import ArgumentParser
from hashlib import file_digest
import json
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys


HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
ROOT = BUILD.parent
GAMES = Path('F:/Games')
INSTALL = GAMES / '2X2Navi'
MATERIALIZE = HERE / 'materialize.py'
GAMEPLAY = BUILD / 'resource-core-hybrid-combined-on-cadence/gameplay/check_basics.py'
PUBLISHER = ROOT / 'tools/publish_latest_build.py'


def read(path):
    return json.loads(path.read_bytes())


def sha(path):
    with path.open('rb') as stream:
        return file_digest(stream, 'sha256').hexdigest()


def run(script, *args):
    subprocess.run([sys.executable, '-B', str(script), *map(str, args)], cwd=ROOT, check=True)


def accepted_reports(root, digest, source, build_receipt, area_return):
    reports = {}
    for path in sorted(root.glob('*/basics.json'), key=lambda item: item.stat().st_mtime_ns):
        data = read(path)
        save = data.get('save')
        if (save not in ('field', 'kokiri') or not data.get('passed') or data.get('exit_code') != 0 or
                data.get('world_loaded') is not True or data.get('protected_state_unchanged') is not True or
                data.get('graphics_sanity', {}).get('passed') is not True or
                data.get('executable_sha256') != digest or data.get('source_candidate_sha256') != source or
                data.get('ordinary_build_receipt_sha256') != build_receipt):
            continue
        if save == 'field' and area_return and not (data.get('same_process_area_return') or {}).get('passed'):
            continue
        reports[save] = (path, data)
    return reports


def compact(out, kit, reports, proof):
    cache = out / 'build-cache'
    verify_links = runpy.run_path(str(MATERIALIZE))['verify_links']
    source = read(cache / 'isolated-inputs.json')
    verify_links(INSTALL, out, source)
    assert sha(out / 'ocarina.exe') == proof['sha256']
    assert sha(kit / 'build/source-kit.json') == proof['source_receipt']
    response = cache / 'link.rsp'
    names = response.read_text(encoding='utf-8').splitlines()
    assert len(set(names)) == len(names) == proof['linked_objects']
    obj = cache / 'obj'
    assert obj.resolve(strict=True) == obj and obj.is_relative_to(out)
    checked = runpy.run_path(str(HERE / 'normal_runtime.py'))['checked']
    inventory = {}
    disposable = []
    for name in names:
        assert re.fullmatch(r'"[^"\r\n]+"', name)
        path = Path(name[1:-1])
        info = checked(path, obj)
        digest = sha(path)
        inventory[path.relative_to(obj).as_posix()] = {'bytes': info.st_size, 'sha256': digest, 'links': info.st_nlink}
        if info.st_nlink == 1 and path.suffix in ('.o', '.res', '.rco'):
            disposable.append((path, info, digest))
    result = {'executable_sha256': proof['sha256'], 'source_artifact': proof['source_artifact'],
              'compile_receipt_sha256': sha(cache / 'normal-build.json'), 'link_response_sha256': sha(response),
              'accepted_saves': reports, 'objects': inventory}
    (cache / 'normal-object-closure.json').write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
    before = shutil.disk_usage(out).free
    for path, old, digest in disposable:
        info = checked(path, obj)
        assert info.st_nlink == old.st_nlink == 1 and info.st_size == old.st_size and sha(path) == digest
        path.unlink()
    verify_links(INSTALL, out, source)
    assert sha(out / 'ocarina.exe') == proof['sha256']
    return {'removed_objects': len(disposable), 'bytes': sum(info.st_size for _, info, _ in disposable),
            'observed_free_bytes': shutil.disk_usage(out).free - before}


def main():
    cli = ArgumentParser(description=__doc__)
    cli.add_argument('candidate', type=Path)
    cli.add_argument('--msys', type=Path, required=True)
    cli.add_argument('--jobs', type=int, choices=(1, 2), default=2)
    cli.add_argument('--area-return', action='store_true')
    args = cli.parse_args()
    candidate = args.candidate.resolve(strict=True)
    if candidate.parent != BUILD or not candidate.name.startswith('resource-core-hybrid-'):
        cli.error('Expected the accepted normal candidate in this worktree')
    reference = read(candidate / 'verified-build.json')['sha256']
    tag = reference[:8]
    kit = HERE / f'kit-{tag}-cached-lift'
    out = GAMES / 'build' / f'resource-core-normal-{tag}'
    if read(ROOT / 'resource-path-source/source-kit.json')['artifact'] != reference or not kit.is_dir():
        run(HERE / 'refresh_handoff.py', candidate, '--cached-lift', INSTALL)
    cache = out / 'build-cache'
    if not out.exists():
        run(MATERIALIZE, 'prepare', kit, '--install', INSTALL, '--out', out)
    normal = cache / 'normal-build.json'
    if not normal.is_file():
        msys = args.msys
        if not (msys / 'bin/clang.exe').is_file() and (msys / 'ucrt64/bin/clang.exe').is_file():
            msys /= 'ucrt64'
        run(MATERIALIZE, 'compile', kit, '--install', INSTALL, '--out', out, '--msys', msys, '--jobs', args.jobs)
    proof = read(normal)
    assert proof['source_artifact'] == reference
    assert proof['sha256'] == sha(out / 'ocarina.exe') and proof['source_receipt'] == sha(kit / 'build/source-kit.json')
    assert proof['log_sha256'] == sha(cache / 'normal-build.log')
    report_root = candidate / 'gameplay/source-built' / proof['sha256'][:16]
    final = cache / 'normal-final-verification.json'
    if final.is_file():
        prior = read(final)
        receipt_digests = {sha(path) for path in report_root.glob('*/basics.json')}
        assert prior['ordinary_executable_sha256'] == proof['sha256'] and prior['source_artifact'] == reference
        assert set(prior['accepted_saves'].values()) <= receipt_digests
        if not args.area_return or prior.get('same_process_area_return'):
            run(PUBLISHER, '--build', candidate, '--source-built', out)
            print(json.dumps(prior))
            return
    build_receipt = sha(normal)
    accepted = accepted_reports(report_root, proof['sha256'], reference, build_receipt, args.area_return)
    controls = ['--foreground', '--resource-lineage', '--ordinary-build', out, '--source-kit', kit]
    if args.area_return:
        controls.append('--area-return')
    missing = [save for save in ('field', 'kokiri') if save not in accepted]
    if missing:
        run(GAMEPLAY, candidate, reference, *controls, *(arg for save in missing for arg in ('--save', save)))
        accepted = accepted_reports(report_root, proof['sha256'], reference, build_receipt, args.area_return)
    reports = {save: sha(path) for save, (path, _) in accepted.items()}
    ownership = {}
    summarize_ownership = runpy.run_path(str(GAMEPLAY.with_name('build_and_check.py')))['ownership']
    assert reports.keys() == {'field', 'kokiri'}
    for save, (path, _) in accepted.items():
        ownership[save] = summarize_ownership(path.with_name('correctness-lines.log'))
    area = accepted['field'][1].get('same_process_area_return')
    assert not args.area_return or (area and area['passed'])
    result = {'passed': True, 'source_artifact': reference, 'ordinary_executable': str(out / 'ocarina.exe'),
              'ordinary_executable_sha256': proof['sha256'], 'accepted_saves': reports,
              'ownership': ownership, 'same_process_area_return': area}
    closure = cache / 'normal-object-closure.json'
    if not closure.exists():
        result['compaction'] = compact(out, kit, reports, proof)
    final.write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
    run(PUBLISHER, '--build', candidate, '--source-built', out)
    print(json.dumps(result))


if __name__ == '__main__':
    main()
