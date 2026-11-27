from pathlib import Path
import difflib,re,subprocess
stage=Path('build/flat3d-resource-owner')
selections={
 'runtime/vk_texture.c':{57,868,889,2232,2498,2517,2526,2585,7063,7700,7713,7724,7797,8342},
 'runtime/vk_exec_draw.c':{1832,1868,3473,3540,4060,4073,4123,4142,4650,4697,4972,5037,5138,5391,6967},
 'runtime/texture_resource.h':{53},
}
for f in ['flat3d_lifetime_check.py','flat3d_preflight_check.py','resource_pool_receipts_check.py','resource_binding_receipt_check.py','texture_descriptor_provenance_check.py']:
 selections['tests/'+f]=None
def merge_hunks(path, lines):
    before=Path(path).read_text().splitlines()
    after=(stage/path).read_text().splitlines()
    diff=list(difflib.unified_diff(before,after,fromfile='a/'+path,tofile='b/'+path,lineterm=''))
    output=diff[:2]
    included=set()
    for i in range(2,len(diff)):
        if diff[i].startswith('@@'):
            at=int(re.match(r'@@ -(\d+)',diff[i])[1])
            keep=lines is None or at in lines
            if keep: included.add(at)
        if keep: output.append(diff[i])
    if lines is not None and included!=lines:
        raise RuntimeError(f'{path} hunk drift, missing {lines-included}')
    return output
patch=stage/'live-flat3d.patch'
patch.write_bytes(('\n'.join(l for f,h in selections.items() for l in merge_hunks(f,h))+'\n').encode())
subprocess.run(['git','apply','--check','--ignore-space-change',str(patch)],check=True)
subprocess.run(['git','apply','--ignore-space-change',str(patch)],check=True)
