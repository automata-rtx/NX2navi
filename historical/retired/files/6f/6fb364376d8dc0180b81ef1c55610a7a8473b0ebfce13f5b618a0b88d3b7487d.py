"""Check strict domain recognition after undoing Vulkan-only descriptor decorations."""
from ctypes import CDLL, POINTER, Structure, c_int16, c_int8, c_uint16, c_uint8, c_uint32, c_uint64
import json
from pathlib import Path
import struct
import sys

OUT = Path(__file__).resolve().parent
sys.path.insert(0, str(OUT))
from module_domains import decode

class Resource(Structure):
    _fields_ = [("set",c_uint16),("binding",c_uint16),("slot",c_int16),("type",c_uint16),
                ("format",c_uint8),("flags",c_uint8),("cbuf_slot",c_int8),("handle",c_uint16),
                ("count",c_uint16),("separate",c_uint8),("pool",c_uint8),("ptr",c_uint16),("exact",c_uint8)]


def check(data):
    words = list(struct.unpack(f"<{len(data)//4}I", data))
    instructions = list(decode(words))
    defs = {a[0]:(op,a) for _,op,a in instructions if op in {25,26,28,29,30,32}}
    constants = {a[1]:a[2] for _,op,a in instructions if op == 43 and len(a) == 3}
    variables = {a[1]:(a[0],a[2]) for _,op,a in instructions if op == 59}
    decos = {(a[0],a[1]):a[2] for _,op,a in instructions if op == 71 and len(a) == 3 and a[1] in {33,34}}
    readonly = {(a[0],a[1]) for _,op,a in instructions if op == 71 and len(a) == 2}
    member_readonly = {(a[0],a[1],a[2]) for _,op,a in instructions if op == 72 and len(a) == 3}
    by_var = {}
    pools, ubos, ssbos = [], [], []
    provenance = {}
    for ident,(ptr,cls) in variables.items():
        if (ident,33) not in decos or (ident,34) not in decos:
            continue
        set_id,binding = decos[ident,34],decos[ident,33]
        op,pointer=defs[ptr]
        assert op==32 and cls==pointer[1]
        t=pointer[2]
        op,element=defs.get(t,(0,[]))
        by_var[ident]=ident
        provenance[ident]=(set_id,binding)
        if set_id==2 and binding<=16:
            assert op==28
            length=constants[element[2]]
            op,a=defs[element[1]]
            if binding==16:
                assert op==26 and length==4096
                pools.append(Resource(binding=ident,count=length,pool=2))
            else:
                assert op==25 and length==32768 and a[6]==1
                type_code=(1,3,4,5)[a[2]] | (0x400 if a[3]==1 else 0) | (0x100 if a[4] else 0)
                pools.append(Resource(binding=ident,count=length,type=type_code,pool=1))
        elif cls==12 or (cls==2 and (t,3) in readonly):
            nonwritable=(ident,24) in readonly or all((t,i,24) in member_readonly for i in range(len(element)-1))
            ssbos.append(Resource(binding=ident,count=1,cbuf_slot=0,flags=int(not nonwritable)))
        elif cls==2:
            # The original uniform descriptor has no runtime bytes here. This merely asks whether the
            # shader structure would otherwise admit an exact scalar plan. Domain candidates still need proof.
            ubos.append(Resource(binding=ident,count=1,cbuf_slot=0))
    for pos,op,a in instructions:
        if op==71 and len(a)==3 and a[0] in by_var and a[1] in {33,34}:
            words[pos+3]=by_var[a[0]] if a[1]==33 else 0
    report=(c_uint32*104)()
    def args(values):
        return (Resource*len(values))(*values),len(values)
    checker=CDLL(str(OUT/"strict_pool_probe.dll")).pool_proof
    checker.argtypes=(POINTER(c_uint32),c_uint64,POINTER(Resource),c_uint32,POINTER(Resource),c_uint32,
                      POINTER(Resource),c_uint32,POINTER(c_uint32),c_uint32)
    checker.restype=c_uint32
    def attempt(domain_only=0):
        return checker((c_uint32*len(words))(*words),len(words),*args(pools),*args(ubos),*args(ssbos),report,domain_only)
    typed=attempt()
    result={"kind":{0:"none",1:"scalar",2:"bounded-storage-candidate"}[typed],
            "read_only_spirv_storage":[provenance[x.binding] for x in ssbos if not x.flags],
            "storage_count":len(ssbos)}
    if not typed:
        # Negative control, missing storage qualifiers in final bytes may obscure a structural match.
        for x in ssbos:x.flags=0
        typed=attempt()
        result["allow_unattested_readonly_shape"]={0:"none",1:"scalar",2:"bounded-storage-candidate"}[typed]
    if typed:
        count,domain,maximum,base_word,address,sampler,ok,n=report[:8]
        result.update(result_sites=count,source_binding=provenance.get(domain),max_index=maximum,
                      base_word=base_word,address_node=address,sampler_modes=sampler,synthetic_eval_result=ok,
                      synthetic_indices=[list(report[8+i*2:10+i*2]) for i in range(n)])
    if attempt(domain_only=1):
        count,domain,maximum,base_word,address,sampler,ok,n=report[:8]
        result["whole_captured_storage_domain_shape"] = {
            "typed_sites": count, "source_binding": provenance[domain], "maximum":maximum,
            "base_word":base_word, "address_node":address, "sampler_modes":sampler,
            "synthetic_eval_result":ok, "synthetic_indices":[list(report[8+i*2:10+i*2]) for i in range(n)],
        }
    else:
        result["whole_domain_refusal"] = list(report[:3])
        # Strict builds this analysis before spirv_pool_mark. Isolate only its
        # known writes to diagnostic cells in a copy, leaving final evidence intact.
        mark = {v for v in variables if provenance.get(v) == (2, 17)}
        mark_ptrs = {a[1] for _,op,a in instructions if op in {65,66} and a[2] in mark}
        mark_stores = [(at,len(a)+1) for at,op,a in instructions if op == 62 and a[0] in mark_ptrs]
        result["known_marks_stores"] = len(mark_stores)
        for at, count in mark_stores:
            words[at:at+count] = [1<<16]*count
        if attempt(domain_only=1):
            count,domain,maximum,base_word,address,sampler,ok,n=report[:8]
            result["pre_mark_analog_domain_shape"] = {"sites":count, "source_binding":provenance[domain],
                "maximum":maximum,"base_word":base_word,"address_node":address,"sampler_modes":sampler,
                "synthetic_eval_result":ok,"synthetic_indices":[list(report[8+i*2:10+i*2]) for i in range(n)]}
        else:
            result["pre_mark_analog_domain_refusal"] = list(report[:3])
    return result


def main():
    raw=json.loads((OUT/"module-domains.json").read_bytes())
    stage=OUT.parents[1]
    cases={}
    for scene,mods in raw.items():
        source=next((stage/"gameplay/diagnostic-runs").glob(scene+"-*"))/"sampler-modules"
        cases[scene]={sha:check((source/f"{sha}.spv").read_bytes()) for sha in mods}
    (OUT/"strict-domains.json").write_text(json.dumps(cases,indent=2)+"\n",encoding="utf-8")
    for scene,mods in cases.items():
        for sha,result in mods.items():
            print(scene,sha[:12],result)


if __name__=="__main__":
    main()
