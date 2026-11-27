"""Preserve diagnostic identities and remove only this investigation's redundant build artifacts."""
from pathlib import Path
import gzip, hashlib, json, shutil, zipfile
HERE=Path(__file__).resolve().parent
PROJECT=HERE.parents[2]
REPO=PROJECT/'.worktrees/resource-path'
roots=[HERE/'attribution',HERE/'attribution-publication']
def digest(p):
    with p.open('rb') as f:return hashlib.file_digest(f,'sha256').hexdigest()
removed=[]
for root in roots:
    assert root.resolve().parent==HERE.resolve()
    manifest=json.loads((root/'candidate/diagnostic/manifest.json').read_text())
    stage=root/'candidate/diagnostic/stage/ocarina.exe'
    assert digest(stage)==manifest['sha256']
    run=root/'runs/candidate-01-kokiri'
    assert json.loads((run/'diagnostic.json').read_text())['core_checks_passed']
    for p in (run/'work-analysis.json',):
        if p.exists():
            raw=p.read_bytes();z=p.with_suffix(p.suffix+'.gz')
            z.write_bytes(gzip.compress(raw,mtime=0));assert gzip.decompress(z.read_bytes())==raw
            removed.append((str(p),p.stat().st_size));p.unlink()
    # Each staged image is an independent copy. The older exact binary stays compressed for reproducibility.
    if root.name=='attribution':
        z=root/'diagnostic-executable.exe.gz'
        with stage.open('rb') as source,z.open('wb') as target:
            with gzip.GzipFile(fileobj=target,mode='wb',mtime=0) as packed:shutil.copyfileobj(source,packed)
        with gzip.open(z,'rb') as source:assert hashlib.file_digest(source,'sha256').hexdigest()==manifest['sha256']
        removed.append((str(stage),stage.stat().st_size));stage.unlink()
    for p in (root/'candidate/ocarina.exe',root/'candidate/diagnostic/ocarina.exe'):
        expected=json.loads((p.parent/'manifest.json').read_text())['sha256']
        assert digest(p)==expected
        removed.append((str(p),p.stat().st_size));p.unlink()
    # Delete regular object files only, never recurse through shared-data junctions or player directories.
    for directory in (root/'candidate/objects',root/'candidate/diagnostic'):
        assert directory.resolve().is_relative_to(root.resolve()) and not directory.is_symlink()
        for p in directory.glob('*.o'):
            assert p.is_file() and not p.is_symlink() and p.resolve().is_relative_to(root.resolve())
            removed.append((str(p),p.stat().st_size));p.unlink()
    (root/'artifact-retention.json').write_text(json.dumps(dict(
        exact_diagnostic_sha256=manifest['sha256'],
        retained_executable=str(root/'diagnostic-executable.exe.gz') if root.name=='attribution' else str(stage),
        note='Duplicate executables and runtime object files removed after completed diagnostic; rebuild before restaging.'),indent=2)+'\n')
with zipfile.ZipFile(HERE/'attribution-source-delta.zip','w',compression=zipfile.ZIP_DEFLATED) as archive:
    for name in ('runtime/replay_work_trace.h','runtime/replay_work_impl.h','runtime/vk_exec_draw.c',
                 'runtime/vk_texture.c','runtime/vk_texture_uses.h','tests/replay_work_timing_check.c',
                 'tests/replay_work_timing_check.py','docs/resource-core-design.md'):
        archive.write(REPO/name,name)
record=dict(removed_bytes=sum(n for _,n in removed),removed=removed,
            source_base='candidate-20-source.zip',delta='attribution-source-delta.zip',
            source_delta_sha256=digest(HERE/'attribution-source-delta.zip'))
(HERE/'attribution-cleanup.json').write_text(json.dumps(record,indent=2)+'\n')
print(json.dumps({k:v for k,v in record.items() if k!='removed'},indent=2))
