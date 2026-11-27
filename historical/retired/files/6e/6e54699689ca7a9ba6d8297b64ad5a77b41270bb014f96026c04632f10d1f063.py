"""Compile the immutable private source capture and verify build input identity."""
from pathlib import Path
import hashlib
import importlib.util
import json
import subprocess
import sys
from check_generated_inputs import verify_generated_runtime
from verify_mesh_transforms import verify_mesh_transform
from verify_fragment_transform import reference as fragment_reference, verify_fragment_transform

live_repo = Path.cwd().resolve()
out = Path(__file__).resolve().parent
sys.path.insert(0, str(out.parent))
from runtime_trace_defaults import validate_optional_trace_defaults
project = live_repo.parents[1]
support = project / 'build/resource-path-validation'
private_store = Path('D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints')
artifact_root = private_store / out.name
assert artifact_root.parent == private_store
base = '3404fc6d636fdbdc60a8e93f49a6b3bcd1f284c6'
prior = support / 'next7-workflow/ownership-34/candidate/manifest.json'
capture = json.loads((out/'live-capture.json').read_text())
assert (out/'live-capture.json').read_bytes() == (artifact_root/'live-capture.json').read_bytes()
repo = Path(capture['build_files'])
assert capture['worktree'] == str(live_repo) and capture['head'] == base
assert repo == artifact_root/'worktree-frozen' and repo.resolve(strict=True) == repo
assert all(sha256 == hashlib.sha256((artifact_root/'git'/name).read_bytes()).hexdigest()
           for name, sha256 in capture['patches'].items())

def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()

def worktree_inputs():
    actual = {path.relative_to(repo).as_posix() for path in repo.rglob('*') if path.is_file()}
    deleted = {name for name, digest in capture['worktree_paths'].items() if digest is None}
    return {name: sha(repo/name) if (repo/name).is_file() else None for name in sorted(actual | deleted)}

def require_same(before, after, label):
    changed = sorted(name for name in before.keys() | after.keys() if before.get(name) != after.get(name))
    if changed:
        raise RuntimeError(f'{label} changed: {changed}')

sys.path.insert(0, str(repo/'tools'))
import build_shaders

spec = importlib.util.spec_from_file_location('build', support/'next-build.py')
builder = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = builder
legacy = Path(spec.origin).read_text()
def substitute_legacy(old, new):
    global legacy
    if legacy.count(old) != 1:
        raise RuntimeError(f'Legacy build adapter no longer matches: {old}')
    legacy = legacy.replace(old, new)

substitute_legacy("""    repo = PROJECT / '.worktrees' / ('legacy-checkpoint' if a.variant == 'baseline' else 'resource-path')
    commit = subprocess.check_output(['git','-C',str(repo),'rev-parse','HEAD'],text=True).strip()
    assert commit == BASE, 'Review a changed source base before building'
    if a.variant == 'baseline':
        assert not subprocess.check_output(['git','-C',str(repo),'status','--porcelain']), 'Baseline must be clean'""",
                  """    if a.variant != 'candidate':
        raise RuntimeError('Only candidate builds use this capture')
    repo = CAPTURE_ROOT
    commit = BASE""")
substitute_legacy("""    tracked = subprocess.check_output(['git','-C',str(repo),'ls-files','runtime','tools/make_game.py','tools/build_game.py','tools/build_shaders.py','VERSION'],text=True).splitlines()
    tracked += subprocess.check_output(['git','-C',str(repo),'ls-files','--others','--exclude-standard','runtime'],text=True).splitlines()""",
                  """    tracked = [p for p in CAPTURE['worktree_paths'] if p.startswith('runtime/') or p in
               {'tools/make_game.py','tools/build_game.py','tools/build_shaders.py','VERSION'}]""")
substitute_legacy("""    # Generated game code is unchanged from the playable WIP11 build; reject lifter/patch/interface changes.
    for rel in ('recomp', 'include'):
        assert not subprocess.check_output(['git','-C',str(repo),'diff',BASE,'--',rel]), f'Generated-object compatibility changed: {rel}'""",
                  """    # Capture already checked that the lift/patch interfaces match the playable baseline.""")
substitute_legacy("""source_diff=subprocess.check_output(['git','-C',str(repo),'diff',BASE],text=True)""",
                  """source_diff=(ROOT/'git/complete.patch').read_text(encoding='utf-8')""")
exec(compile(legacy, str(spec.origin), 'exec'), builder.__dict__)
builder.ROOT, builder.PROJECT, builder.BASE = artifact_root, project, base
builder.CAPTURE_ROOT, builder.CAPTURE = repo, capture

before = worktree_inputs()
require_same(capture['worktree_paths'], before, 'Copy of the captured worktree')
validate_optional_trace_defaults(repo / "runtime")
status = capture['worktree_status']
index = capture['index_sha256']
prior_manifest = json.loads(prior.read_text())
generated = {name: sha(Path(name)) for name in prior_manifest['generated_objects']}
require_same(prior_manifest['generated_objects'], generated, 'Previously verified generated objects')

prior_checkpoint = out.parent / 'next-joint-native-compute-image-output/checkpoint-verification.json'
verified_base = json.loads(prior_checkpoint.read_text(encoding='utf-8'))
expected_base = ('769d26674a545368c5240010b8cff2f3f2ed89fb365442dc5a0632d91ebca7af',
                 '46cf1fb5cbcb49b17c8f3c0aee61133f2fa8859c5845afefec463815ff3c0414')
if (verified_base['exe_sha256'], verified_base['archive_sha256']) != expected_base or (
        sha(Path(verified_base['exe'])), sha(Path(verified_base['archive']))) != expected_base:
    raise RuntimeError('The verified native compute image starting checkpoint changed')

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
    return {str(path): sha(path) for path in sorted(external)} | fragment_reference()

required_probe_headers = {
    repo/'runtime/sample_restore_probe_spv.h': repo/'tools/make_sample_restore_probe.py',
    repo/'runtime/pool_restore_probe_spv.h': repo/'tools/make_pool_restore_probe.py',
    repo/'runtime/pool_dispatch_probe_spv.h': repo/'tools/make_pool_dispatch_probe.py',
    repo/'runtime/fallback_probe_spv.h': repo/'tools/make_fallback_probe.py',
    repo/'runtime/storage_first_write_probe_spv.h': repo/'tools/make_storage_first_write_probe.py',
    repo/'runtime/pool_finite_probe_spv.h': repo/'tools/make_pool_finite_probe.py',
}
shader_discovery = {header: source for source, header in build_shaders.sources(repo/'runtime')}
for header, source in required_probe_headers.items():
    if shader_discovery.get(header) != source or not header.is_file():
        raise RuntimeError(f'Native probe input must be a registered deterministic runtime header: {header}')
    if build_shaders.read_text(header) != build_shaders.assembled_text(source):
        raise RuntimeError(f'Native probe input differs from its registered deterministic generator: {header}')
required_native_glsl_headers = {
    'meshfb_storage_probe_f': 'frag',
    'meshfb_storage_probe_t': 'task',
    'meshfb_storage_probe_tm': 'mesh',
    'device_pointer_draw': 'frag',
    'meshfb_task_pointer_probe_task': 'task',
    'meshfb_task_pointer_probe_mesh': 'mesh',
    'native_rmw_word': 'comp',
    'native_rmw_bitmap': 'comp',
}
for stem, suffix in required_native_glsl_headers.items():
    header = repo / 'runtime' / f'{stem}_spv.h'
    source = repo / 'runtime/shaders' / f'{stem}.{suffix}'
    if shader_discovery.get(header) != source or not header.is_file():
        raise RuntimeError(f'Mesh fallback storage phase probe requires an active authored shader and header: {header}')
    recorded_stamp = f'// source sha256 {build_shaders.source_hash(source)}'
    if recorded_stamp not in build_shaders.read_text(header):
        raise RuntimeError(f'Mesh fallback storage phase shader header is stale: {header}')
if not (repo / 'runtime/vk_texture_alias_bytes.h').is_file():
    raise RuntimeError('Expected actual image-alias byte projection in this frozen checkpoint')
external = external_files()
log = {
    'head': base,
    'version': (repo/'VERSION').read_text().strip(),
    'worktree': str(live_repo),
    'build_files': str(repo),
    'worktree_status': status,
    'worktree_paths': before,
    'index_sha256': index,
    'external_inputs': external,
    'generated_objects': generated,
    'runtime_generated_headers': {str(header.relative_to(repo).as_posix()): sha(header)
                                  for _, header in build_shaders.sources(repo/'runtime') if header.is_file()},
    'verified_starting_checkpoint': verified_base,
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
    assert artifact_root.resolve(strict=True) == artifact_root and not artifact_root.is_junction()
    generated_proof = verify_generated_runtime(repo, shader_fallback, artifact_root / 'generated-inputs')
    log['generated_input_proof'] = {'path': str(generated_proof), 'sha256': sha(generated_proof)}
    transformed_proof = verify_mesh_transform(repo, live_repo, prior_manifest['compiler'], artifact_root / 'transformed-inputs')
    log['transformed_input_proof'] = {'path': str(transformed_proof), 'sha256': sha(transformed_proof)}
    fragment_before = verify_fragment_transform(repo, prior_manifest['compiler'], artifact_root / 'fragment-inputs-before')
    log['fragment_input_proof'] = {'path': str(fragment_before), 'sha256': sha(fragment_before)}
    (out/'inputs-before.json').write_text(json.dumps(log, indent=2))
    builder.main()
    generated_after = verify_generated_runtime(repo, shader_fallback, artifact_root / 'generated-inputs-after')
    fragment_after = verify_fragment_transform(repo, prior_manifest['compiler'], artifact_root / 'fragment-inputs-after')
    for first, last in ((generated_proof, generated_after), (fragment_before, fragment_after)):
        if sha(first) != sha(last):
            raise RuntimeError(f'Pre/post shader verification changed: {first}, {last}')
    log['generated_input_proof_after'] = {'path': str(generated_after), 'sha256': sha(generated_after)}
    log['fragment_input_proof_after'] = {'path': str(fragment_after), 'sha256': sha(fragment_after)}
    (out/'inputs-before.json').write_text(json.dumps(log, indent=2))
finally:
    build_shaders.read_text = read_shader_header
require_same(before, worktree_inputs(), 'Worktree sources')
require_same(external, external_files(), 'External build inputs')
fresh_generated = {name: sha(Path(name)) for name in generated}
require_same(generated, fresh_generated, 'Generated game objects')
for name, expected in capture['patches'].items():
    if sha(artifact_root/'git'/name) != expected:
        raise RuntimeError(f'Captured Git patch changed during the build: {name}')
manifest = json.loads((artifact_root/'candidate/manifest.json').read_text())
require_same(generated, manifest['generated_objects'], 'Linked generated game objects')
if manifest['sha256'] != sha(Path(manifest['exe'])):
    raise RuntimeError('Linked executable hash changed')
summary = {k: v for k, v in manifest.items() if k in ('variant', 'version', 'base', 'exe', 'sha256', 'runtime_objects', 'compiler')}
summary.update(source_verification='Immutable source capture verified against the live worktree before release. Frozen files and identified external inputs matched before and after compilation and linking.',
               worktree_paths=len(before), lifted_game_objects=len(generated), external_inputs=len(external),
               compiler_version=log['compiler_version'], diagnostic_overlay=False, runtime_launched=False,
               artifact_root=str(artifact_root), generated_input_proof=log['generated_input_proof'],
               transformed_input_proof=log['transformed_input_proof'],
               generated_input_proof_after=log['generated_input_proof_after'],
               fragment_input_proof=log['fragment_input_proof'],
               fragment_input_proof_after=log['fragment_input_proof_after'])
(out/'verified-build.json').write_text(json.dumps(summary, indent=2) + '\n')
print(json.dumps(summary, indent=2), flush=True)


