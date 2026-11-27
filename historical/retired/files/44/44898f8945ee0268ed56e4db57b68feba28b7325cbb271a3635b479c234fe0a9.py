from pathlib import Path
from hashlib import sha256
from difflib import unified_diff
import json
base=Path('build/private-ubo-fragments')
changes={'runtime/vk_exec.h':('header.txt','int vk_exec_current_submit_prep('),
         'runtime/vk_exec_draw.c':('body.txt','static int uniform_pointer_value(')}
changes['runtime/vk_exec.h']=('header.txt','typedef struct VkExecPointerReadback')
digests={}
patch=[]
for name,(body,anchor) in changes.items():
    p=Path(name)
    data=p.read_bytes()
    text=data.decode()
    assert text.count(anchor)==1,name
    content=(base/body).read_text(encoding='utf-8-sig').rstrip()+'\n\n'
    if name.endswith('.h'):
        # Keep the projection API alongside the other inline journal declarations.
        start=text.index('VkExecUniformUpdateRead vk_exec_uniform_update_native(')
        end=text.index(';',start)+2
        change=text[:end]+'\n'+content+text[end:]
    else:
        change=text.replace(anchor,content+anchor,1)
    path=base/'edit'/name
    path.parent.mkdir(parents=True,exist_ok=True)
    path.write_bytes(change.encode())
    digests[name]=[sha256(data).hexdigest(),sha256(path.read_bytes()).hexdigest()]
    patch.extend(unified_diff(text.splitlines(keepends=True),change.splitlines(keepends=True),'a/'+name,'b/'+name))
(base/'reviewed.patch').write_bytes(''.join(patch).encode())
digests['patch']=sha256((base/'reviewed.patch').read_bytes()).hexdigest()
(base/'hashes.json').write_text(json.dumps(digests,indent=2)+'\n')
print(json.dumps(digests,indent=2))
