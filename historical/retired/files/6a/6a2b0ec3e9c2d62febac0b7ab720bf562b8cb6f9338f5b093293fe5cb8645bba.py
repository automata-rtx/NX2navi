from pathlib import Path
import difflib,hashlib
stage=Path('build/image-foreign-census')
base=Path('build/diagnostic-next7-scoped-texture-proof/archived-input/runtime/resource_core_registry.c')
result=stage/'9324ac86-foreign-images.patch'
result.write_bytes(''.join(difflib.unified_diff(base.read_text().splitlines(keepends=True),
    (stage/'registry.c').read_text().splitlines(keepends=True),fromfile='a/runtime/resource_core_registry.c',
    tofile='b/runtime/resource_core_registry.c')).encode())
for p in (base,result,stage/'registry.c'):
 print(p,hashlib.sha256(p.read_bytes()).hexdigest())
