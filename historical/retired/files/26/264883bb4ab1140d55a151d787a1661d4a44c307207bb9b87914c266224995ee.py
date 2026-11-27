"""Compare the registry and backing representation at prior native object boundaries."""
import hashlib
import json
from pathlib import Path
import re
import subprocess

p = Path(__file__).resolve().parent
base = p.with_name('resource-core-hybrid-10-on-09')/'baseline/runtime'
lane = p/'lane/runtime'
clang = Path.home()/'AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe'
common = set(re.findall(r"\}\s*(Rc\w+)\s*;", (base/'resource_core_registry.h').read_text()))
test = '#include <stdio.h>\n#include "resource_core_registry.h"\nint main(void) {\n'
for n in sorted(common):
    test += f'    printf("{n} %zu %zu\\n", sizeof({n}), _Alignof({n}));\n'
test += '    return 0;\n}\n'
out = p/'focused-host'
source = out/'registry-abi.c'
source.write_text(test)
results = {}
for label, runtime in [('parent',base),('candidate',lane)]:
    exe = out/f'registry-abi-{label}.exe'
    subprocess.run([clang, '-I'+str(runtime), source, '-o', exe], check=True)
    rows = subprocess.check_output([exe], text=True).splitlines()
    results[label] = {name: [int(sz),int(al)] for name,sz,al in map(str.split, rows)}
changed = {n:[results['parent'][n],results['candidate'][n]]
           for n in sorted(common) if results['parent'][n] != results['candidate'][n]}
sources = {}
for name in changed:
    key = re.compile(r"\b"+name+r"\b")
    sources[name] = sorted(f.relative_to(base).as_posix() for f in base.rglob('*.c')
                           if key.search(f.read_text(errors='replace')))
(out/'registry-abi.json').write_text(json.dumps({'changed':changed,'direct_callers':sources},indent=2)+'\n')
print(json.dumps(changed))
print(sorted({f for sa in sources.values() for f in sa}))
