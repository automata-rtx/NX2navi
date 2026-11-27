from pathlib import Path
import difflib
location=Path('build/history-flat3d-provider')
for f in ['runtime/vk_texture.c','runtime/vk_exec_draw.c','runtime/texture_resource.h','runtime/vk_exec.h','tests/flat3d_lifetime_check.py','tests/flat3d_preflight_check.py','tests/resource_pool_receipts_check.py','tests/resource_binding_receipt_check.py','tests/texture_descriptor_provenance_check.py']:
    paths=[Path(f),location/f]
    base,stage=[p.read_text().splitlines() for p in paths]
    out=list(difflib.unified_diff(base,stage,fromfile=str(paths[0]),tofile=str(paths[1]),n=3,lineterm=''))
    (location/(Path(f).name+'.diff')).write_text('\n'.join(out)+'\n')
    print(f,len(out))
    for l in out:
        if l.startswith('@@'): print(l)

