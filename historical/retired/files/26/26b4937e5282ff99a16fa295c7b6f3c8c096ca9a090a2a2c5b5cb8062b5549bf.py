"""Archive this verified dirty source state and verify local recovery evidence."""
from pathlib import Path
import hashlib
import io
import json
import zipfile

out = Path(__file__).resolve().parent
metadata = (out/'inputs-before.json').read_bytes()
record = json.loads(metadata)
summary = (out/'verified-build.json').read_bytes()
build = json.loads(summary)
artifact_root = Path(build['artifact_root'])
assert artifact_root.resolve(strict=True) == artifact_root and not artifact_root.is_junction()
assert artifact_root == Path('D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints') / out.name

root = Path(record['build_files'])
assert root == artifact_root/'worktree-frozen' and root.resolve(strict=True) == root
capture = json.loads((artifact_root/'live-capture.json').read_bytes())
assert capture['head'] == record['head'] and capture['index_sha256'] == record['index_sha256']
assert capture['worktree_paths'] == record['worktree_paths']

def digest(value):
    return hashlib.sha256(value).hexdigest()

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
patches = {name:(artifact_root/'git'/name).read_bytes() for name in ('staged.patch', 'unstaged.patch')}
assert all(digest(data) == capture['patches'][name] for name, data in patches.items())
transform = record['transformed_input_proof']
proof = Path(transform['path'])
assert proof.parent == artifact_root / 'transformed-inputs'
assert digest(proof.read_bytes()) == transform['sha256']
transform_content = {name:(proof.parent/name).read_bytes() for name in ('task.cs.spv', 'mesh.cs.spv')}
assert {name:digest(content) for name, content in transform_content.items()} == json.loads(proof.read_bytes())['actual_compute_modules']
transform_content[proof.name] = proof.read_bytes()
shader_content = {}
def evidence(field, folder):
    item = record[field]
    path = Path(item['path'])
    assert path.parent == artifact_root / folder and digest(path.read_bytes()) == item['sha256']
    shader_content[folder + '/' + path.name] = path.read_bytes()
    return path

generated_before = evidence('generated_input_proof', 'generated-inputs')
generated_after = evidence('generated_input_proof_after', 'generated-inputs-after')
assert generated_before.read_bytes() == generated_after.read_bytes()
probe = json.loads(generated_before.read_bytes())['headers']['native_rmw_bitmap_spv.h']
assert probe['header_sha256'] == record['worktree_paths']['runtime/native_rmw_bitmap_spv.h']
for name, module in probe['modules'].items():
    path = generated_before.parent / (name + '.spv')
    assert digest(path.read_bytes()) == module['sha256'] and not module['validation_exit']
    shader_content['generated-inputs/' + path.name] = path.read_bytes()
fragment_before = evidence('fragment_input_proof', 'fragment-inputs-before')
fragment_after = evidence('fragment_input_proof_after', 'fragment-inputs-after')
assert fragment_before.read_bytes() == fragment_after.read_bytes()
fragment = json.loads(fragment_before.read_bytes())
for name, expected in fragment['modules'].items():
    path = fragment_before.parent / name
    assert digest(path.read_bytes()) == expected
    shader_content['fragment-inputs-before/' + name] = path.read_bytes()
for absolute, expected in fragment['reference'].items():
    name = Path(absolute).name
    content = (fragment_before.parent / name).read_bytes()
    assert digest(content) == expected
    shader_content['fragment-inputs-before/' + name] = content
driver = (fragment_before.parent / 'fragment-transform.c').read_bytes()
assert digest(driver) == fragment['driver_sha256']
shader_content['fragment-inputs-before/fragment-transform.c'] = driver

memory = io.BytesIO()
with zipfile.ZipFile(memory, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
    for name, content in entries.items():
        archive.writestr('worktree/' + name, content)
    for name, content in patches.items():
        archive.writestr('git/' + name, content)
    for name, content in transform_content.items():
        archive.writestr('transformed/' + name, content)
    for name, content in shader_content.items():
        archive.writestr('shaders/' + name, content)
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
    for name, content in transform_content.items():
        assert archive.read('transformed/' + name) == content
    for name, content in shader_content.items():
        assert archive.read('shaders/' + name) == content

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
