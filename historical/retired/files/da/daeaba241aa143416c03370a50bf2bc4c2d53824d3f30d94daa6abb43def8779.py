import ctypes as C,time,json,re,struct,hashlib,sys
from pathlib import Path
lib=C.CDLL(str(Path(__file__).with_name('resource-effects-probe.dll')))
lib.rc_effect_compile.argtypes=[C.POINTER(C.c_uint32),C.c_size_t];lib.rc_effect_compile.restype=C.c_void_p
lib.rc_effect_free.argtypes=[C.c_void_p]
Read=C.CFUNCTYPE(C.c_int,C.c_void_p,C.c_uint32,C.c_uint32,C.c_uint64,C.c_size_t,C.c_void_p)
Builtin=C.CFUNCTYPE(C.c_int,C.c_void_p,C.c_uint32,C.c_uint32,C.POINTER(C.c_uint64),C.POINTER(C.c_uint64))
class Inputs(C.Structure):
    _fields_=[('read',Read),('context',C.c_void_p),('direct',C.c_uint32),('groups',C.c_uint32*3),('local',C.c_uint32*3),('workspace',C.c_void_p),('bytes',C.c_size_t),('builtin',C.c_void_p)]
class Range(C.Structure):
    _fields_=[('kind',C.c_uint32),('set',C.c_uint32),('binding',C.c_uint32),('begin',C.c_uint64),('size',C.c_uint64)]
lib.rc_effect_evaluate.argtypes=[C.c_void_p,C.POINTER(Inputs),C.POINTER(Range),C.c_size_t,C.POINTER(C.c_size_t)]
lib.rc_effect_read_ranges.argtypes=[C.c_void_p,C.POINTER(Inputs),C.c_uint32,C.c_uint32,C.POINTER(Range),C.c_size_t,C.POINTER(C.c_size_t)]
for name in ['rc_effect_supported','rc_effect_write_count','rc_effect_workspace_size']:
    f=getattr(lib,name);f.argtypes=[C.c_void_p];f.restype=C.c_size_t
keys=re.findall(r'\| `([0-9a-f]{64})` \| (?:CS|VS)',Path(__file__).with_name('gpa-write-range-audit.md').read_text())
if len(sys.argv)>1:keys=[k for k in keys if k.startswith(sys.argv[1])]
results=[]
for key in keys:
    p=Path('F:/Games/2X2Navi/shader-cache')/(key+'.spv')
    if p.exists():data=p.read_bytes();res=json.loads(p.with_suffix('.res.json').read_text())
    else:
        blobs={}
        with p.with_name('shader-cache.pack').open('rb') as packed:
            magic,n,_=struct.unpack('<8sII',packed.read(16));entries=packed.read(n*48)
            for k,kind,size,off in struct.iter_unpack('<32sIIQ',entries):
                if k.hex()==key:packed.seek(off);blobs[kind]=packed.read(size)
        data=blobs[1];res=json.loads(blobs[2])
    banks={x['binding']:x['slot'] for x in res['cbufs']};ssbo={x['binding'] for x in res['sbufs'] if not x.get('table')}
    w=(C.c_uint32*(len(data)//4)).from_buffer_copy(data);t=time.time();program=lib.rc_effect_compile(w,len(w))
    print(key[:8],program,lib.rc_effect_supported(program),lib.rc_effect_write_count(program),lib.rc_effect_workspace_size(program),'seconds',time.time()-t,flush=True)
    reads={}
    @Read
    def read(ctx,set,binding,offset,size,out):
        reads[(binding,offset,size)]=reads.get((binding,offset,size),0)+1
        if banks.get(binding)==4 and offset<4096 and size==4:
            C.cast(out,C.POINTER(C.c_uint32))[0]=1 if offset%8 else 0x100000+(offset//8)*0x10000
            return 1
        if binding in banks and banks[binding]!=1 and offset<4096 and size==4:
            C.cast(out,C.POINTER(C.c_uint32))[0]=0 if res['stage']=='vs' else 64
            return 1
        if res['stage']=='vs' and binding in ssbo and offset<256 and size==4:
            C.cast(out,C.POINTER(C.c_uint32))[0]=1 if offset%8 else 0x100000+(offset//8)*0x100
            return 1
        return 0
    @Builtin
    def builtin(ctx,b,component,lo,hi):
        if b!=42:return 0
        lo[0]=0;hi[0]=31;return 1
    scratch=C.create_string_buffer(lib.rc_effect_workspace_size(program));inputs=Inputs(read,None,1,(C.c_uint32*3)(8,1,1),(C.c_uint32*3)(128,1,1),C.cast(scratch,C.c_void_p),len(scratch));ranges=(Range*128)();count=C.c_size_t();t=time.time()
    if res['stage']=='vs':inputs.direct=0;inputs.builtin=C.cast(builtin,C.c_void_p)
    result=lib.rc_effect_evaluate(program,C.byref(inputs),ranges,128,C.byref(count));elapsed=time.time()-t;print('evaluation',result,count.value,'seconds',elapsed,'reads',len(reads),'bindings',sorted({x[0] for x in reads}),flush=True)
    row={'key':key,'sha256':hashlib.sha256(data).hexdigest(),'stage':res['stage'],'supported':lib.rc_effect_supported(program),'writes':lib.rc_effect_write_count(program),'workspace':len(scratch),'synthetic_result':result,'ranges':[{'kind':r.kind,'binding':r.binding,'begin':r.begin,'size':r.size} for r in ranges[:count.value]],'evaluate_seconds':elapsed,'read_bindings':sorted({x[0] for x in reads})}
    if res['stage']=='vs':
        row['read_footprints']=[]
        for b in ssbo:
            rr=lib.rc_effect_read_ranges(program,C.byref(inputs),0,b,ranges,128,C.byref(count));row['read_footprints'].append({'binding':b,'result':rr,'ranges':[{'begin':r.begin,'size':r.size} for r in ranges[:count.value]]})
            print('read footprint',row['read_footprints'][-1])
    results.append(row)
    lib.rc_effect_free(program)
Path(__file__).with_name('effect-synthetic-cache-probe.json').write_text(json.dumps({'note':'Synthetic immutable inputs only; not runtime capture or route acceptance. C1 and CS SSBO reads unavailable.','modules':results},indent=2))
