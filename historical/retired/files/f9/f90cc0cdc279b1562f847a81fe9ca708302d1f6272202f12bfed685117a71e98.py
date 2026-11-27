from pathlib import Path
import difflib
import hashlib
import json

work=Path(__file__).resolve().parent
root=work.parents[1]
out=work/'alias-covers'
paths=['runtime/resource_core_registry.c','runtime/resource_core_registry.h']
base={p:(work/'alias-fate'/p).read_text(encoding='utf-8') for p in paths}
live={p:(root/p).read_text(encoding='utf-8') for p in paths}

def block(text,start,end):
    at=text.index(start)
    return text[at:text.index(end,at)]

c,h=paths
current=block(live[c],'static RcRegistryResult native_image_fragments(','RcRegistryResult rc_registry_image_hold_release_extents(')
old=block(base[c],'RcRegistryResult rc_registry_native_image_fragments(','static void finish_writer_locked(')
marker='// Retire only the matching image hold set after a readback.'
declaration=block(live[h],'// True only if every demand has the same validated native winner.',marker)
patch={c:base[c].replace(old,current,1),h:base[h].replace(marker,declaration+marker,1)}
hashes={}
for p in paths:
    output=out/p
    output.parent.mkdir(parents=True,exist_ok=True)
    output.write_text(patch[p],encoding='utf-8',newline='\n')
    hashes[p]=[hashlib.sha256((work/'alias-fate'/p).read_bytes()).hexdigest(),hashlib.sha256(output.read_bytes()).hexdigest()]
(out/'reviewed.patch').write_text(''.join(''.join(difflib.unified_diff(base[p].splitlines(keepends=True),
    patch[p].splitlines(keepends=True),'a/'+p,'b/'+p)) for p in paths),encoding='utf-8',newline='\n')
hashes['patch']=hashlib.sha256((out/'reviewed.patch').read_bytes()).hexdigest()
(out/'hashes.json').write_text(json.dumps(hashes,indent=2)+'\n',encoding='utf-8')
print(json.dumps(hashes,indent=2))
