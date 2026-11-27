"""Retain reviewed in-game samples and compressed events; remove only the private raw capture files."""
from pathlib import Path
import gzip, json, shutil, sys
here = Path(__file__).resolve().parent
out = (here/sys.argv[1]).resolve()
assert out.parent == here and out.name.startswith('ownership-')
scene = 'field' if '--field' in sys.argv else 'kokiri'
raw = out/('visual-field' if scene == 'field' else 'visual')/'attempt-01'
dest = out/f'runs/candidate-01-{scene}/visual-evidence'
dest.mkdir(exist_ok=True)
selected = [s for s in sys.argv[2:] if s != '--field']
for name in selected:
    matches = list(raw.glob('*/'+name))
    assert matches and all(p.read_bytes() == matches[0].read_bytes() for p in matches), name
    shutil.copyfile(matches[0], dest/name)
removed = 0
for folder in raw.iterdir():
    assert folder.is_dir() and not folder.is_symlink()
    for p in folder.iterdir():
        assert p.is_file() and not p.is_symlink() and p.resolve().is_relative_to(out)
        if p.suffix == '.tsv':
            with p.open('rb') as src, gzip.open(dest/(folder.name+'-'+p.name+'.gz'), 'wb') as target:
                shutil.copyfileobj(src,target)
        removed += p.stat().st_size
        p.unlink()
    folder.rmdir()
raw.rmdir()
(dest/'review.json').write_text(json.dumps(dict(samples=selected, observed='Expected scene geometry and visible materials present in inspected samples; limited static visual check, not proof for all frames or areas.', raw_bytes_removed=removed),indent=2)+'\n')
print('Retained reviewed samples and compressed events; removed',removed,'raw bytes')
