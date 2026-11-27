"""Join final native module sidecars to issued dimensions, then trace reached pool image consumers."""
import argparse
from collections import Counter, defaultdict
import gzip
import hashlib
import json
from pathlib import Path
import re
import struct


def decode(words):
    pos = 5
    while pos < len(words):
        count, op = words[pos] >> 16, words[pos] & 0xffff
        if count < 1 or pos + count > len(words):
            raise ValueError(f"Malformed instruction {pos}")
        yield pos, op, words[pos+1:pos+count]
        pos += count


def module(data):
    words = struct.unpack(f"<{len(data)//4}I", data)
    assert words[0] == 0x07230203
    code = list(decode(words))
    defs, decorations, blocks = {}, defaultdict(dict), {}
    fn = block = None
    entries, calls = [], []
    arguments = {61, 65, 66, 67, 79, 80, 81, 82, 83, 86, 100, 109, 110, 111, 112, 113, 114, 115, 124,
                 126, 127, 128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140, 141,
                 164, 165, 166, 167, 168, 169, 170, 171, 172, 173, 174, 175, 176, 177, 178, 179,
                 180, 181, 182, 183, 184, 185, 186, 187, 188, 189, 190, 191, 194, 195, 196, 197, 198, 199,
                 200, 201, 202, 203, 245}
    for pos, op, a in code:
        if op == 15:
            entries.append(a[:2])
        elif op == 71 and len(a) >= 3:
            decorations[a[0]][a[1]] = a[2]
        if op == 54:
            fn = a[1]
        elif op == 56:
            fn = block = None
        elif op == 248:
            block = a[0]
            blocks[block] = (fn, [])
        elif block:
            blocks[block][1].append((pos, op, a))
            if op == 57:
                calls.append((block, a[2]))
        if op in {19,20,21,22,23,25,26,27,28,29,30,32}:
            defs[a[0]] = (pos, op, a, block)
        elif op in {12, 41, 42, 43, 44, 46, 55, 59} | arguments:
            defs[a[1]] = (pos, op, a, block)

    roots = {ident: deco[33] for ident, deco in decorations.items()
             if deco.get(34) == 2 and 0 <= deco.get(33, 99) < 16}
    def compile_path(ident, path=()):
        if ident in path or len(path) > 30:
            return {"id":ident,"op":"cycle"}
        if ident not in defs:
            return {"id":ident,"op":"unresolved"}
        pos, op, a, block = defs[ident]
        children = []
        extra = {}
        if op in {43,46}:
            extra["literal"] = a[2] if op == 43 else 0
        elif op in {65,66,67}:
            if a[2] in decorations:
                extra["base_binding"] = [decorations[a[2]].get(34),decorations[a[2]].get(33)]
            elif a[2] in defs:
                extra["base_storage"] = defs[a[2]][2][2] if defs[a[2]][1]==59 else None
            children = a[3:] if "base_binding" in extra else a[2:]
        elif op == 61:
            children = a[2:3]
        elif op == 59:
            extra["storage"] = a[2]
            if a[2]==7:
                children = stores.get(ident, [])
        elif op in {81,83,113,114,124,168,200}:
            children = a[2:3]
        elif op == 245:
            children = a[2::2]
        elif op in arguments:
            children = a[2:]
        elif op == 12:
            extra["ext_inst"] = a[3]
            children = a[4:]
        return {"id":ident,"op":op,"at":pos,**extra,
                **({"operands":[compile_path(c,path+(ident,)) for c in children]} if children else {})}

    entry_blocks = defaultdict(list)
    for key,(func,_) in blocks.items():
        entry_blocks[func].append(key)
    pending = [entry_blocks[f][0] for _,f in entries]
    reached = set()
    while pending:
        key = pending.pop()
        if key in reached:
            continue
        reached.add(key)
        for _,op,a in blocks[key][1]:
            if op == 249:
                pending += [a[0]]
            elif op == 250:
                pending += list(a[1:3])
            elif op == 251:
                pending += [a[1], *a[3::2]]
            elif op == 57 and a[2] in entry_blocks:
                pending += [entry_blocks[a[2]][0]]

    stores = defaultdict(list)
    for key in reached:
        for _,op,a in blocks[key][1]:
            if op == 62:
                stores[a[0]].append(a[1])
    def image_access(ident):
        seen = set()
        while ident not in seen and ident in defs:
            seen.add(ident)
            at,op,a,block=defs[ident]
            if block not in reached:
                return None
            if op in {61,83,86,100}:
                ident = a[2]
            elif op in {65,66} and len(a)==4 and a[2] in roots:
                return roots[a[2]], a[3], at
            else:
                return None
        return None

    reached_reads=[]
    for block in sorted(reached):
        for pos,op,a in blocks[block][1]:
            if a and op in {87,88,89,90,91,92,93,94,95,96,97,98,101,102,103,104,105,106,107}:
                result = image_access(a[2])
                if result:
                    reached_reads.append((pos,op, *result))
    indices = {}
    for pos,op,binding,index,at in reached_reads:
        if index not in indices:
            indices[index]=compile_path(index)
    accesses = [(pos,roots[a[2]],a[3],block in reached) for pos,op,a,block in defs.values()
                if op in {65,66} and len(a)==4 and a[2] in roots]
    return {"roots":roots,"reached_blocks":len(reached),"all_blocks":len(blocks),
            "image_table_access_chains":len(accesses),"reached_direct_reads":reached_reads,
            "unknown_reached_chains":[a for a in accesses if a[3] and a[0] not in {r[-1] for r in reached_reads}],
            "unreached_chains":[a for a in accesses if not a[3]],"index_provenance":indices}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage",type=Path)
    args = parser.parse_args()
    reports = {}
    for route in sorted((args.stage/"gameplay/diagnostic-runs").iterdir()):
        scene = route.name.split("-",1)[0]
        run = json.loads((route/"run.json").read_bytes())
        expected_exe = "ee6591985a2c023df252dbab7d10ad04423ee9bf699a0c3c27d258d433fa1cef"
        assert run["executable_sha256"] == expected_exe
        retained = {p.stem:p.read_bytes() for p in (route/"sampler-modules").glob("*.spv")}
        path = route/"game.log.gz"
        assert run["compressed_log_verified"]
        joins = defaultdict(list)
        with gzip.open(path,"rt",errors="replace") as log:
            world = False
            for line in log:
                if "world clock starts at present" in line:
                    world = True
                if "resource-core sampler-pool observed " not in line:
                    continue
                row = dict(re.findall(r"(\w+)=([^\s]+)",line))
                key = row["module_sha256"]
                if row["module_dumped"] != "1":
                    continue
                assert hashlib.sha256(retained[key]).hexdigest() == key and int(row["module_bytes"]) == len(retained[key])
                if world and int(row["world_us"]) >= 0:
                    joins[key].append({k: row[k] for k in ("world_us","frame","scene","ordinal","stage","set","set_generation")})
        reports[scene] = {sha: {"issued_world_rows":rows, **module(retained[sha])} for sha,rows in sorted(joins.items())}
    print(json.dumps(reports,indent=2))


if __name__ == "__main__":
    main()
