"""Archive this verified dirty source state and verify local recovery evidence."""
from pathlib import Path
import hashlib
import io
import json
import subprocess
import zipfile

root = Path.cwd().resolve()
out = Path(__file__).resolve().parent
metadata = (out/'inputs-before.json').read_bytes()
record = json.loads(metadata)
summary = (out/'verified-build.json').read_bytes()
build = json.loads(summary)
artifact_root = Path(build['artifact_root'])
assert artifact_root.resolve(strict=True) == artifact_root and not artifact_root.is_junction()
assert artifact_root == Path('D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints') / out.name

def git(*args):
    return subprocess.check_output(['git', *args], cwd=root)

def digest(value):
    return hashlib.sha256(value).hexdigest()

assert git('rev-parse', 'HEAD').decode().strip() == record['head']
assert digest(git('ls-files', '--stage', '-z')) == record['index_sha256']
assert git('status', '--porcelain=v1', '-z', '--untracked-files=all').decode().split('\0')[:-1] == record['worktree_status']
entries = {}
deleted = []
for entry in record['worktree_status']:
    if len(entry) < 4 or entry[2] != ' ' or any(code in entry[:2] for code in 'RU'):
        raise RuntimeError(f'Unexpected Git status entry: {entry!r}')
    name = entry[3:]
    path = root / name
    if path.resolve().parent != root and not path.resolve().is_relative_to(root):
        raise RuntimeError(f'Checkpoint path leaves worktree: {name}')
    if (path.parts[-1].lower().endswith(('.key', '.keys', '.nca', '.nsp', '.rom', '.profraw')) or
        path.name.lower() == 'config.local.toml'):
        raise RuntimeError(f'Non-source file requires review before archiving: {name}')
    expected = record['worktree_paths'][name]
    if expected is None:
        if path.exists():
            raise RuntimeError(f'Deleted path now exists: {name}')
        deleted.append(name)
        continue
    if path.is_symlink():
        raise RuntimeError(f'Unexpected symbolic link in source snapshot: {name}')
    content = path.read_bytes()
    if digest(content) != expected:
        raise RuntimeError(f'Previously validated source now differs: {name}')
    entries[name] = content
for name, expected in record.get('runtime_generated_headers', {}).items():
    path = root / name
    resolved = path.resolve(strict=True)
    if path.is_symlink() or not resolved.is_relative_to(root / 'runtime') or not path.name.endswith('_spv.h'):
        raise RuntimeError(f'Unexpected generated shader header: {name}')
    content = path.read_bytes()
    if digest(content) != expected or expected != record['worktree_paths'][name]:
        raise RuntimeError(f'Previously validated shader header now differs: {name}')
    entries[name] = content
patches = {
    'staged.patch': git('-c', 'core.safecrlf=false', 'diff', '--cached', '--binary'),
    'unstaged.patch': git('-c', 'core.safecrlf=false', 'diff', '--binary'),
}

if digest(git('ls-files', '--stage', '-z')) != record['index_sha256']:
    raise RuntimeError('Git index changed while archiving the source')
memory = io.BytesIO()
with zipfile.ZipFile(memory, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
    for name, content in entries.items():
        archive.writestr('worktree/' + name, content)
    for name, content in patches.items():
        archive.writestr('git/' + name, content)
    archive.writestr('git/deleted.json', json.dumps(deleted, indent=2))
    archive.writestr('verified-build.json', summary)
    archive.writestr('inputs-before.json', metadata)
checkpoint = artifact_root/'source-checkpoint.zip'
with checkpoint.open('xb') as stream:
    stream.write(memory.getvalue())
with zipfile.ZipFile(checkpoint) as archive:
    assert archive.testzip() is None
    for name in entries:
        assert digest(archive.read('worktree/' + name)) == record['worktree_paths'][name], name
    for name, content in patches.items():
        assert archive.read('git/' + name) == content

exe = Path(build['exe'])
assert exe.relative_to(artifact_root).as_posix() == "candidate/ocarina.exe"
with exe.open('rb') as stream:
    assert hashlib.file_digest(stream, 'sha256').hexdigest() == build['sha256']
verification = {
    'version': build['version'],
    'head': build['base'],
    'archive': str(checkpoint),
    'archive_sha256': digest(checkpoint.read_bytes()),
    'archived_sources': len(entries),
    'deleted_tracked_paths': deleted,
    'exe': str(exe),
    'exe_sha256': build['sha256'],
}
handoff = json.dumps(verification, indent=2) + '\n'
(out/'checkpoint-verification.json').write_text(handoff)
(artifact_root/'checkpoint-verification.json').write_text(handoff)
(artifact_root/'verified-build.json').write_bytes(summary)
print(json.dumps(verification, indent=2))
