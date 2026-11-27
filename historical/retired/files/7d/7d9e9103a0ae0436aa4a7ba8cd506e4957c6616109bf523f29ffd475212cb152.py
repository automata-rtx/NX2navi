from pathlib import Path
import ctypes as C
import json, struct, sys
sys.path[:0] = ['tools','tests']
from pack_shader_cache import read_pack
from resource_core_effects_capsule import configure, Inputs, READ, BUILTIN, Range

root = Path('build/resource-core-hybrid-mesh-finite-writes/offline')
pack = next(Path('D:/NX2NaviPrivateDiagnostics/resource-path-cache').glob('*/seed/shader-cache.pack'))
key = bytes.fromhex('f52ee38c5a67f19f404498cde0f3c92896e9303cdfc9782a7d43c4ebb4030207')
offset,size=read_pack(pack)[(1,key)]
with pack.open('rb') as f:
    f.seek(offset)
    module=f.read(size)
lib=C.CDLL(str((root/'effects.dll').resolve()))
configure(lib)

def evaluate(blob, x, allow=True):
    data=(C.c_uint32*(len(blob)//4)).from_buffer_copy(blob)
    prog=lib.rc_effect_compile(data,len(data))
    if not prog:
        return {'supported':False,'parse':False}
    try:
        if not lib.rc_effect_supported(prog):
            return {'supported':False,'parse':True}
        scratch=C.create_string_buffer(lib.rc_effect_workspace_size(prog))
        dep=[]
        @READ
        def read(ctx, set_, binding, off, size, dest):
            dep.append((set_,binding,off,size))
            if not allow or (set_,binding,off,size)!=(0,6,0x780,4):
                return 0
            C.memmove(dest,struct.pack('<I',x),4)
            return 1
        args=Inputs(read,None,0,(C.c_uint32*3)(),(C.c_uint32*3)(),C.cast(scratch,C.c_void_p),len(scratch),BUILTIN())
        ranges=(Range*32)()
        n=C.c_size_t()
        status=lib.rc_effect_evaluate(prog,C.byref(args),ranges,len(ranges), C.byref(n))
        return {'supported':True, 'status':status, 'ranges':[(r.kind,r.set,r.binding,r.begin,r.size) for r in ranges[:n.value]], 'reads':dep}
    finally:
        lib.rc_effect_free(prog)

rows=[]
for x in (0,3,4,15,0x2a349a00,0xffffffdf,0xffffffe0,0xffffffff):
    result=evaluate(module,x)
    rows.append({'c0':hex(x),**result})
print(json.dumps(rows,indent=2))
for row in rows:
    x=int(row['c0'],16)
    assert row == {'c0': hex(x),'supported':True,'status':0,
                   'ranges':[(1,0,5,((32+(x&15))>>2)*4,4)],
                   'reads':[(0,6,0x780,4)]},row
assert evaluate(module,0,False)=={'supported':True,'status':1,'ranges':[],'reads':[(0,6,0x780,4)]}
print('Exact cached module and unavailable immutable input checks passed')
def altered(blob, at, delete, words):
    words = tuple(words)
    return blob[:4*at] + struct.pack(f'<{len(words)}I', *words) + blob[4*(at+delete):]

def word(blob, at):
    return struct.unpack_from('<I',blob,4*at)[0]

# A separately addressed second load must require its own matching input.
other_uniform = altered(module, 52103, 1, [2558])
result = evaluate(other_uniform, 0)
assert result == {'supported':True, 'status':1, 'ranges':[],
                  'reads':[(0,6,0x780,4),(0,6,0x784,4)]}, result

# Memory-qualified loads do not join into the immutable plain-load plan.
volatile = altered(module, 52084, 4, [(5<<16)|61,4,10074,10073,1])
assert not evaluate(volatile,0)['supported']

# One independently unprovable write in the same module refuses all ranges.
next_id = word(module, 3)
extra_write = altered(module, 52148, 0, [(6<<16)|65,11482,next_id,36,2548,10068,
                                         (3<<16)|62,next_id,10085])
extra_write = altered(extra_write, 3, 1, [next_id+1])
assert not evaluate(extra_write,0)['supported']

# Address-chain stride multiplication cannot wrap like explicit shader IAdd.
large_delta = altered(module, 3410, 1, [0xffffff00])
large_index = altered(large_delta, 52126, 1, [2548])
result = evaluate(large_index, 0)
assert result == {'supported':True,'status':1,'ranges':[],'reads':[(0,6,0x780,4)]},result
print('Independent/volatile loads, additional unresolved write and address-overflow checks passed')
# Renderer normally memoizes the exact output. A changed driver word must miss,
# and a repeated value must replay the same range with a validated dependency.
lib.rc_effect_memo_size.restype=C.c_size_t
lib.rc_effect_memo_init.argtypes=[C.c_void_p,C.c_size_t]
lib.rc_effect_memo_init.restype=C.c_void_p
lib.rc_effect_evaluate_memo.argtypes=[C.c_void_p,C.POINTER(Inputs),C.c_void_p,C.POINTER(Range),
                                     C.c_size_t,C.POINTER(C.c_size_t),C.POINTER(C.c_int)]
words=(C.c_uint32*(len(module)//4)).from_buffer_copy(module)
program=lib.rc_effect_compile(words,len(words))
memo_mem=C.create_string_buffer(lib.rc_effect_memo_size())
memo=lib.rc_effect_memo_init(memo_mem,len(memo_mem))
scratch=C.create_string_buffer(lib.rc_effect_workspace_size(program))
selected=0
@READ
def memo_read(ctx,set_,binding,off,size,dest):
    if (set_,binding,off,size)!=(0,6,0x780,4):
        return 0
    C.memmove(dest,struct.pack('<I',selected),4)
    return 1

args=Inputs(memo_read,None,0,(C.c_uint32*3)(),(C.c_uint32*3)(),C.cast(scratch,C.c_void_p),len(scratch),BUILTIN())
ranges=(Range*2)()
count=C.c_size_t()
reused=C.c_int()
for selected,expected_offset,expected_reused in [(0,32,0),(15,44,0),(15,44,1)]:
    status=lib.rc_effect_evaluate_memo(program,C.byref(args),memo,ranges,len(ranges),C.byref(count),C.byref(reused))
    assert (status,count.value,ranges[0].begin,ranges[0].size,reused.value)==(0,1,expected_offset,4,expected_reused)
lib.rc_effect_free(program)
print('Memo revalidates the immutable word and changes the exact output when its input changes')
