"""Remove redundant local executables/objects after retaining the exact staged binary and verified sources."""
from pathlib import Path
import json, sys
here=Path(__file__).resolve().parent
for name in sys.argv[1:]:
    out=(here/name).resolve()
    assert out.parent==here and name.startswith('ownership-')
    assert (out/'source-snapshot.zip').is_file()
    assert (out/'candidate/diagnostic/stage/ocarina.exe').is_file()
    targets=[out/'candidate/ocarina.exe',out/'candidate/diagnostic/ocarina.exe']
    for folder in (out/'candidate/objects',out/'candidate/diagnostic/objects'):
        if folder.exists():
            assert not folder.is_symlink()
            targets.extend(p for p in folder.rglob('*') if p.is_file())
    removed=[]
    for p in targets:
        assert p.resolve().is_relative_to(out) and not p.is_symlink()
        if p.is_file():
            removed.append({'path':str(p.relative_to(out)),'bytes':p.stat().st_size})
            p.unlink()
    for folder in (out/'candidate/objects',out/'candidate/diagnostic/objects'):
        if folder.exists():
            for d in sorted((p for p in folder.rglob('*') if p.is_dir()),key=lambda p:len(p.parts),reverse=True): d.rmdir()
            folder.rmdir()
    record={'removed':removed,'bytes_removed':sum(p['bytes'] for p in removed),
            'kept':'Exact staged diagnostic, source snapshot, manifests, compact frames and compressed logs.'}
    (out/'duplicate-cleanup.json').write_text(json.dumps(record,indent=2)+'\n')
    print(name,record['bytes_removed'],'bytes removed')
