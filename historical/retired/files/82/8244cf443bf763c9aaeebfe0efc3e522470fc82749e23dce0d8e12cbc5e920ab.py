from pathlib import Path
import difflib
import hashlib
import json

work=Path(__file__).resolve().parent
root=work.parents[1]
out=work/'alias-discovery'
paths=['runtime/resource_core_registry.c','runtime/resource_core_registry.h']
base={p:(work/'alias-covers'/p).read_text(encoding='utf-8') for p in paths}
live={p:(root/p).read_text(encoding='utf-8') for p in paths}

def insert(path,begin,end):
    start=live[path].index(begin)
    new=live[path][start:live[path].index(end,start)]
    assert base[path].count(end)==1
    return base[path].replace(end,new+end,1)

c,h=paths
edits={c:insert(c,'typedef struct { RcSourceRange range; RcRegistryPosition read; } NativeImageOverlap;',
    'RcRegistryResult rc_registry_image_hold_release_extents('),h:insert(h,'// Advisory discovery before native allocation.',
    '// Retire only the matching image hold set after a readback.')}
hashes={}
for p in paths:
    output=out/p
    output.parent.mkdir(parents=True,exist_ok=True)
    output.write_text(edits[p],encoding='utf-8',newline='\n')
    hashes[p]=[hashlib.sha256((work/'alias-covers'/p).read_bytes()).hexdigest(),hashlib.sha256(output.read_bytes()).hexdigest()]
(out/'reviewed.patch').write_text(''.join(''.join(difflib.unified_diff(base[p].splitlines(keepends=True),
    edits[p].splitlines(keepends=True),'a/'+p,'b/'+p)) for p in paths),encoding='utf-8',newline='\n')
hashes['patch']=hashlib.sha256((out/'reviewed.patch').read_bytes()).hexdigest()
(out/'hashes.json').write_text(json.dumps(hashes,indent=2)+'\n',encoding='utf-8')
print(json.dumps(hashes,indent=2))
