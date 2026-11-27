import concurrent.futures
import json
from pathlib import Path
import subprocess
import sys

p = Path(__file__).resolve().parents[1]
q = Path(sys.argv[1]).resolve()
base = json.loads((p/'overlay.json').read_text())
syntax = json.loads((p/'source-check.json').read_text())
files = {f.name: f for f in (q/'runtime').iterdir()}
seen = set()
cmd0 = list(syntax['syntax']['vk_memory.c'])
virtual = Path(cmd0[-1]).parent
for r in base['roots']:
    f = Path(r['name'])
    if f.parent == virtual and f.name in files:
        r['external-contents'] = files[f.name].as_posix()
        seen.add(f.name)
for name in files.keys() - seen:
    base['roots'].append({'type': 'file', 'name': (virtual/name).as_posix(), 'external-contents': files[name].as_posix()})
o = q/'syntax-overlay.json'
o.write_text(json.dumps(base))

def check(f):
    cmd = cmd0.copy()
    cmd[2] = str(o)
    cmd[-1] = str(virtual/f)
    r = subprocess.run(cmd, capture_output=True, text=True)
    return f, r.returncode, r.stderr

with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
    results = list(pool.map(check, [name for name in files if name.endswith('.c')]+['vk_texture.c']))
(q/'syntax-check.json').write_text(json.dumps(results, indent=2)+'\n')
for x in results:
    print(*x)
assert not any(x[1] for x in results)
