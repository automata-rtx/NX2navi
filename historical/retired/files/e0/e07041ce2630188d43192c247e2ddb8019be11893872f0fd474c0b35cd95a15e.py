"""Refresh the durable editable source handoff from a verified two-save descendant."""

from argparse import ArgumentParser
from hashlib import file_digest
import json
from pathlib import Path
from shutil import copyfile
import subprocess
import sys


HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
ROOT = BUILD.parent


def read(path):
    return json.loads(path.read_bytes())


def sha(path):
    with path.open('rb') as source:
        return file_digest(source, 'sha256').hexdigest()


def main():
    cli = ArgumentParser(description=__doc__)
    cli.add_argument('candidate', type=Path)
    cli.add_argument('--cached-lift', type=Path, required=True)
    cli.add_argument('--supersedes', type=Path, help='Previous verified sibling for an audited source delta')
    cli.add_argument('--changed-source', action='append', default=[])
    args = cli.parse_args()
    candidate = args.candidate.resolve(strict=True)
    if candidate.parent != BUILD or not candidate.name.startswith('resource-core-hybrid-'):
        cli.error('Expected a normal candidate in this worktree')
    accepted = read(candidate / 'verified-build.json')
    digest = accepted['sha256']
    if accepted.get('diagnostic') or sha(candidate / 'ocarina.exe') != digest:
        raise ValueError('Candidate identity changed or it is diagnostic')
    target = ROOT / 'resource-path-source'
    previous = read(target / 'source-kit.json')
    if previous['artifact'] == digest:
        print(f'The handoff already pins {digest[:8]}')
        return
    lineage = {}
    for receipt in BUILD.glob('resource-core-hybrid-*/verified-build.json'):
        parent = read(receipt)
        if not parent.get('diagnostic') and 'parent_exe_sha256' in parent:
            lineage[parent['sha256']] = parent['parent_exe_sha256']
    current = digest
    seen = set()
    if args.supersedes:
        old = args.supersedes.resolve(strict=True)
        old_pin = read(old / 'verified-build.json')
        if (old.parent != BUILD or old_pin['sha256'] != previous['artifact'] or
                old_pin['parent_exe_sha256'] != accepted['parent_exe_sha256']):
            raise ValueError('Expected sibling of the active source checkpoint')
        for path, pin in [(old, old_pin), (candidate, accepted)]:
            if sha(path / 'input-manifest.json') != pin['input_manifest_sha256']:
                raise ValueError('Manifest hash mismatch')
        old_files, new_files = [read(d / 'input-manifest.json')['effective_source_inputs'] for d in (old, candidate)]
        changed = {k for k in old_files.keys() | new_files.keys() if old_files.get(k) != new_files.get(k)}
        if not changed or changed != set(args.changed_source):
            raise ValueError('Unexpected effective source changes')
        current = previous['artifact']
    while current != previous['artifact']:
        if current in seen or current not in lineage:
            raise ValueError('Candidate does not descend from the durable source checkpoint')
        seen.add(current)
        current = lineage[current]
    saves = {}
    for receipt in (candidate / 'gameplay/basics').glob('*/basics.json'):
        row = read(receipt)
        if row.get('executable_sha256') == digest and row.get('passed') is True:
            saves[row['save']] = {'passed': True, 'receipt_sha256': sha(receipt)}
    if saves.keys() != {'field', 'kokiri'}:
        raise ValueError('Both exact short-save receipts are required')
    tag = digest[:8]
    kit = HERE / f'kit-{tag}-cached-lift'
    export = HERE / f'source-handoff-{tag}'
    hydrated = BUILD / f'resource-path-source-{tag}'

    def materialize(script, *args):
        subprocess.run([sys.executable, '-B', str(script), *map(str, args)], cwd=ROOT, check=True)

    script = HERE / 'materialize.py'
    if not kit.exists():
        materialize(script, 'stage', candidate, digest, kit.name, '--cached-lift', args.cached_lift)
    if not export.exists():
        materialize(script, 'export-application', kit, export)
    if not hydrated.exists():
        materialize(export / 'materialize.py', 'hydrate', hydrated)
    manifest = read(export / 'source-kit.json')
    if manifest['artifact'] != digest or sha(hydrated / 'build/source-kit.json') != sha(export / 'source-kit.json'):
        raise ValueError('Export and independent hydration must match this candidate')
    old_proof = read(target / 'verification.json')
    keep = {'README.md', 'verification.json'}
    expected = {'source-kit.json', 'materialize.py'} | set(manifest['patch_parts'])
    if ({p.name for p in export.iterdir()} != expected or
            ({p.name for p in target.iterdir()} - keep) - expected or
            any(sha(export / name) != pin for name, pin in manifest['patch_parts'].items())):
        raise ValueError('Unexpected source package members')
    for path in export.iterdir():
        copyfile(path, target / path.name)
    verification = {'artifact': digest, 'git_base': manifest['git_base'],
                    'source_manifest_sha256': sha(target / 'source-kit.json'),
                    'application_files': len(manifest['source_files']),
                    'normal_runtime_objects': len(manifest['normal_runtime_objects']),
                    'packaged_git_staged_content_check': 'passed in isolated Git index',
                    'hydrated_changed_file_content_check': 'passed', 'hydration_exact_source_pin_validation': 'passed',
                    'short_save_checks': saves}
    if manifest['generated_application_inputs'] == previous['generated_application_inputs'] and 'runtime_header_regeneration' in old_proof:
        verification['runtime_header_regeneration'] = old_proof['runtime_header_regeneration']
    verification['payload_files'] = {p.name: sha(p) for p in target.iterdir() if p.name != 'verification.json'}
    (target / 'verification.json').write_text(json.dumps(verification, indent=2) + '\n', encoding='utf-8')
    print(f'Updated durable source handoff to {tag}')


if __name__ == '__main__':
    main()
