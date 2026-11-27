from collections import Counter
from hashlib import sha256
from pathlib import Path
import gzip, json, re, struct, sys
sys.path.insert(0, str(Path('tools').resolve()))
from pack_shader_cache import read_pack

root = Path('build/resource-core-hybrid-mesh-range-capture')
keys = json.loads(Path('build/resource-core-hybrid-mesh-key-capture/mesh-keys.json').read_text())
op_text = Path('tools/vendor/ryujinx/src/Spv.Generator/spirv.cs').read_text(encoding='utf-8-sig').split('public enum Op', 1)[1]
names = {int(n): v for v, n in re.findall(r'\b(Op\w+) = (\d+),?', op_text)}
names.update({5294:'OpEmitMeshTasksEXT', 5295:'OpSetMeshOutputsEXT', 5299:'OpWritePackedPrimitiveIndices4x8NV'})
packs = [*Path('D:/NX2NaviPrivateDiagnostics/resource-path-cache').glob('*/seed/shader-cache.pack'),
         Path('F:/Games/2X2Navi/shader-cache/shader-cache.pack')]
ix = {p: read_pack(p) for p in packs}
write_pointer = {62:0, 63:0, 64:0, 99:0, 228:0, 319:0, **dict.fromkeys([*range(229,243), 318, 5614, 5615, 6035],2)}
def payload(p, key, kind):
    pair = ix[p].get((kind, key))
    if pair:
        offset, size = pair
        with p.open('rb') as f:
            f.seek(offset)
            return f.read(size)

for record in keys:
    stage = record['stage']
    key = bytes.fromhex(record['key'])
    blobs = [blob for p in packs if (blob := payload(p, key, 1)) is not None]
    assert blobs and all(blob == blobs[0] for blob in blobs)
    blob = blobs[0]
    words = struct.unpack(f'<{len(blob)//4}I',blob)
    ins = []
    at = 5
    while at < len(words):
        count, opcode = words[at] >> 16, words[at] & 65535
        assert count and at + count <= len(words)
        ins.append((at, opcode, words[at+1:at+count]))
        at += count
    ptr_types = {v[0]:v[1:] for _, op,v in ins if op == 32}
    ptr_types_by_id = {v[1]:v[0] for _,op,v in ins if op in {55,59,60,61,65,66,67,70,83,120,121,122,123,124,169,245} and v[0] in ptr_types}
    def category(op, operands):
        pointer = operands[write_pointer[op]]
        if op == 99:
            return 'image'
        return ptr_types.get(ptr_types_by_id.get(pointer), ('unknown',))[0]
    writes = Counter((names.get(op,op), category(op,v)) for _,op,v in ins if op in write_pointer)
    print(stage, 'sha256=', sha256(blob).hexdigest(), 'copies=',len(blobs),'words=',len(words),'writes=',dict(writes))
    print('  extensions', Counter((op, names.get(op,op)) for _,op,v in ins if op>=4096))
    print('  external writes', [(at,names.get(op,op),v) for at,op,v in ins if op in write_pointer and category(op,v) not in {3,4,6,7,5402}])
    print('  calls',[(at,v) for at,op,v in ins if op==57])
    print('  entry',[(at,v[:3]) for at,op,v in ins if op in {15,16}])
    all_instructions = '\n'.join(f'{at:6} {names.get(op,str(op)):35} {" ".join(map(str,v))}' for at,op,v in ins)
    (root/f'audit-4070-{stage}.txt').write_text(all_instructions + '\n', encoding='ascii')
    reflections = [payload(p, key, 2) for p in packs if payload(p, key, 2)]
    assert reflections and all(reflect == reflections[0] for reflect in reflections)
    reflect = json.loads(reflections[0])
    print('  reflection', {name: v for name,v in reflect.items() if ('queried' in name or 'storage' in name or name in {'resources', 'sbufs', 'ubos'})})

