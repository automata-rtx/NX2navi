"""Compile the dirty resource-path checkout and verify build input identity."""
from pathlib import Path
import hashlib
import importlib.util
import json
import subprocess
import sys
from check_generated_inputs import verify_generated_runtime

repo = Path.cwd().resolve()
out = Path(__file__).resolve().parent
project = repo.parents[1]
support = project / 'build/resource-path-validation'
private_store = Path('D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints')
artifact_root = private_store / out.name
assert artifact_root.parent == private_store
base = '3404fc6d636fdbdc60a8e93f49a6b3bcd1f284c6'
prior = support / 'next7-workflow/ownership-34/candidate/manifest.json'

def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()

def git(*args):
    return subprocess.check_output(['git', *args], cwd=repo)

def worktree_inputs():
    names = git('ls-files', '-z', '--cached', '--others', '--exclude-standard').split(b'\0')
    paths = {name.decode('utf-8') for name in names if name}
    paths.update(path.relative_to(repo).as_posix() for path in (repo/'runtime').rglob('*')
                 if path.is_file() and path.suffix in {'.h','.inc'})
    return {name: sha(repo/name) if (repo/name).is_file() else None for name in sorted(paths)}

def require_same(before, after, label):
    changed = sorted(name for name in before.keys() | after.keys() if before.get(name) != after.get(name))
    if changed:
        raise RuntimeError(f'{label} changed: {changed}')

sys.path.insert(0, str(repo/'tools'))
import build_shaders

spec = importlib.util.spec_from_file_location('build', support/'next-build.py')
builder = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = builder
spec.loader.exec_module(builder)
builder.ROOT, builder.PROJECT, builder.BASE = artifact_root, project, base

if git('rev-parse', 'HEAD').decode().strip() != base:
    raise RuntimeError('Unexpected worktree base')
before = worktree_inputs()
status = git('status', '--porcelain=v1', '-z', '--untracked-files=all')
index = hashlib.sha256(git('ls-files', '--stage', '-z')).hexdigest()
prior_manifest = json.loads(prior.read_text())
generated = {name: sha(Path(name)) for name in prior_manifest['generated_objects']}
require_same(prior_manifest['generated_objects'], generated, 'Previously verified generated objects')

def external_files():
    cache = Path('F:/Games/2X2Navi/build-cache')
    shader_dir = project/'build/save-thumbnail-test'
    shaders = []
    for source, header in build_shaders.sources(repo/'runtime'):
        if header.is_file():
            if source.suffix == '.py' and build_shaders.read_text(header) != build_shaders.assembled_text(source):
                raise RuntimeError(f'Generated shader in active runtime include order is stale: {header}')
            # The compile's first runtime include path already belongs to the verified worktree inventory.
            continue
        shaders.append(shader_dir/header.relative_to(repo/'runtime'))
    compiler = Path(prior_manifest['compiler'])
    external = shaders + [p for folder in ('lift', 'gen') for p in (cache/folder).glob('*') if p.is_file()]
    external += [prior, support/'next-build.py', project/'build/wip11-play/link.rsp',
                 compiler, compiler.with_name('clang++.exe'), compiler.with_name('ld.exe'), compiler.with_name('libclang-cpp.dll')]
    return {str(path): sha(path) for path in sorted(external)}

required_probe_headers = {
    repo/'runtime/sample_restore_probe_spv.h': repo/'tools/make_sample_restore_probe.py',
    repo/'runtime/pool_restore_probe_spv.h': repo/'tools/make_pool_restore_probe.py',
    repo/'runtime/pool_dispatch_probe_spv.h': repo/'tools/make_pool_dispatch_probe.py',
    repo/'runtime/fallback_probe_spv.h': repo/'tools/make_fallback_probe.py',
}
shader_discovery = {header: source for source, header in build_shaders.sources(repo/'runtime')}
for header, source in required_probe_headers.items():
    if shader_discovery.get(header) != source or not header.is_file():
        raise RuntimeError(f'Native probe input must be a registered deterministic runtime header: {header}')
    if build_shaders.read_text(header) != build_shaders.assembled_text(source):
        raise RuntimeError(f'Native probe input differs from its registered deterministic generator: {header}')
external = external_files()
log = {
    'head': base,
    'version': (repo/'VERSION').read_text().strip(),
    'worktree': str(repo),
    'worktree_status': status.decode().split('\0')[:-1],
    'worktree_paths': before,
    'index_sha256': index,
    'external_inputs': external,
    'generated_objects': generated,
    'runtime_generated_headers': {str(header.relative_to(repo).as_posix()): sha(header)
                                  for _, header in build_shaders.sources(repo/'runtime') if header.is_file()},
    'compiler_version': subprocess.check_output([prior_manifest['compiler'], '--version'], text=True).splitlines(),
}
(out/'inputs-before.json').write_text(json.dumps(log, indent=2))
print(f"Verified {len(before)} worktree paths, {len(external)} external inputs and {len(generated)} matching lifted objects before compilation.", flush=True)
sys.argv = ['next-build.py','candidate','--jobs','4']
# The legacy sanity check opens the fallback header even when -I runtime supplies the active generated file.
# Validate that same active file here without writing to any shared build tree or changing the compiler arguments.
shader_fallback = project/'build/save-thumbnail-test'
active_headers = {shader_fallback/header.relative_to(repo/'runtime'): header
                  for _, header in build_shaders.sources(repo/'runtime') if header.is_file()}
read_shader_header = build_shaders.read_text
build_shaders.read_text = lambda path: read_shader_header(active_headers.get(path, path))
try:
    private_store.mkdir(exist_ok=True)
    assert private_store.resolve(strict=True) == private_store and not private_store.is_junction()
    artifact_root.mkdir()
    assert artifact_root.resolve(strict=True) == artifact_root and not artifact_root.is_junction()
    generated_proof = verify_generated_runtime(repo, shader_fallback, artifact_root / 'generated-inputs')
    log['generated_input_proof'] = {'path': str(generated_proof), 'sha256': sha(generated_proof)}
    (out/'inputs-before.json').write_text(json.dumps(log, indent=2))
    builder.main()
finally:
    build_shaders.read_text = read_shader_header
require_same(before, worktree_inputs(), 'Worktree sources')
require_same(external, external_files(), 'External build inputs')
fresh_generated = {name: sha(Path(name)) for name in generated}
require_same(generated, fresh_generated, 'Generated game objects')
if status != git('status', '--porcelain=v1', '-z', '--untracked-files=all'):
    raise RuntimeError('Worktree staged/unstaged status changed during the build')
if hashlib.sha256(git('ls-files', '--stage', '-z')).hexdigest() != index:
    raise RuntimeError('Git index content changed during the build')
manifest = json.loads((artifact_root/'candidate/manifest.json').read_text())
require_same(generated, manifest['generated_objects'], 'Linked generated game objects')
if manifest['sha256'] != sha(Path(manifest['exe'])):
    raise RuntimeError('Linked executable hash changed')
summary = {k: v for k, v in manifest.items() if k in ('variant', 'version', 'base', 'exe', 'sha256', 'runtime_objects', 'compiler')}
summary.update(source_verification='All worktree and identified external build inputs matched before and after compilation and linking.',
               worktree_paths=len(before), lifted_game_objects=len(generated), external_inputs=len(external),
               compiler_version=log['compiler_version'], diagnostic_overlay=False, runtime_launched=False,
               artifact_root=str(artifact_root), generated_input_proof=log["generated_input_proof"])
(out/'verified-build.json').write_text(json.dumps(summary, indent=2) + '\n')
print(json.dumps(summary, indent=2), flush=True)

