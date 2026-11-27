"""Verify byte offsets and direct storage access in the two exact issued Stage 07 modules."""
from hashlib import sha256
import json
from pathlib import Path
import struct

HERE = Path(__file__).resolve().parent
STAGE7 = HERE.parents[1] / "resource-core-hybrid-07"
MODULES = {
    "ea2de0072ebb960d56afdcc6f42ea4d80654464520ad128331257c004d0605ba":
        {"storage": 15, "controls": {(22, 82, 0): 1312, (20, 8, 1): 132, (21, 46, 3): 748}},
    "3df368ecf7262d9fd0f0ae2de20baba97605ab672663e517254235e84d702696":
        {"storage": 18, "controls": {(26, 84, 0): 1344, (24, 8, 1): 132, (25, 46, 3): 748}},
}


def facts(digest, expected):
    module, = STAGE7.glob("gameplay/diagnostic-runs/*/sampler-modules/" + digest + ".spv")
    data = module.read_bytes()
    assert sha256(data).hexdigest() == digest
    words = struct.unpack(f"<{len(data)//4}I", data)
    assert words[0] == 0x07230203
    instructions = []
    i = 5
    while i < len(words):
        n, opcode = words[i] >> 16, words[i] & 0xffff
        assert n and i + n <= len(words)
        instructions.append((opcode, words[i+1:i+n]))
        i += n

    constants = {a[1]: a[2] for op, a in instructions if op == 43 and len(a) == 3}
    constants.update({a[1]: 0 for op, a in instructions if op == 46})
    types = {a[0]: (op, a[1:]) for op, a in instructions if 19 <= op <= 38}
    variables = {a[1]: a[0] for op, a in instructions if op == 59}
    decorations = {(a[0], a[1]): a[2] for op, a in instructions if op == 71 and len(a) == 3}
    members = {(a[0], a[1]): a[3] for op, a in instructions if op == 72 and len(a) == 4 and a[2] == 35}
    bindings = {i: decorations[i, 33] for i in variables if decorations.get((i,34)) == 1 and (i,33) in decorations}
    control_offsets = {}
    storage, = [i for i,b in bindings.items() if b == expected["storage"]]
    storage_ids = {storage}
    for op, a in instructions:
        if op not in (65,66) or a[2] not in bindings or len(a) != 6 or any(x not in constants for x in a[3:]):
            continue
        member, array, component = [constants[x] for x in a[3:]]
        key = bindings[a[2]], array, component
        if key not in expected["controls"]:
            continue
        assert member == 0
        # Descriptor variable -> pointer -> struct member -> array -> four 32-bit components.
        struct_type = types[variables[a[2]]][1][1]
        array_type = types[struct_type][1][member]
        vector_type = types[array_type][1][0]
        scalar_type = types[vector_type][1][0]
        assert types[scalar_type][1][0] == 32 and types[vector_type][1][1] == 4
        control_offsets[key] = members[struct_type, member] + decorations[array_type, 6] * array + 4 * component
    assert control_offsets == expected["controls"]

    # Reject pointer escapes and writes for this concrete module, including unreachable function bodies.
    while True:
        prior = len(storage_ids)
        for op, a in instructions:
            if (op in (65,66,67,70,83) and a[2] in storage_ids) or (
                op == 245 and any(x in storage_ids for x in a[2::2])) or (
                op == 169 and any(x in storage_ids for x in a[3:])):
                storage_ids.add(a[1])
        if prior == len(storage_ids):
            break
    loaded = []
    for op, a in instructions:
        if op in (61,227) and a[2] in storage_ids: loaded.append(a[2])
        if op in (62,63,64,228):
            assert a[0] not in storage_ids, "storage write"
        if op == 62:
            assert a[1] not in storage_ids, "storage pointer escapes"
        if 229 <= op <= 242:
            assert a[2] not in storage_ids, "storage atomic write"
        if op == 57:
            assert not any(x in storage_ids for x in a[3:]), "storage pointer escapes into call"
        if op == 254:
            assert a[0] not in storage_ids, "storage pointer returned"
    assert len(loaded) == 2
    defs = {a[1]: (op, a) for op, a in instructions if op in (61,65,124,128,130,194,199)}
    struct_type = types[variables[storage]][1][1]
    array_type = types[struct_type][1][0]
    assert decorations[array_type,6] == 4 and members[struct_type,0] == 0
    first, second = [defs[defs[p][1][-1]] for p in loaded]

    def parts(expr):
        assert expr[0] == 194 and constants[expr[1][3]] == 2
        subtract = defs[expr[1][2]]
        assert subtract[0] == 130
        mask = defs[subtract[1][3]]
        assert mask[0] == 199 and constants[mask[1][3]] == 0xfffffff0
        load = defs[defs[mask[1][2]][1][2]]
        assert load[0] == 61
        source = defs[load[1][2]]
        assert source[0] == 65
        return defs[subtract[1][2]], source[1][2:]

    base, u0 = parts(first)
    add, next_u0 = parts(second)
    assert base[0] == 61 and add[0] == 128 and u0 == next_u0
    next_base = defs[add[1][2]]
    assert next_base[0] == 61 and next_base[1][2] == base[1][2]
    assert constants[add[1][3]] == 4
    return {"sha256":digest, "storage_binding":expected["storage"], "statically_read_storage_uses":len(loaded),
            "second_storage_word_byte_delta":4,
            "control_byte_offsets":{str(k[0]):v for k,v in control_offsets.items()}}


out = [facts(k,v) for k,v in MODULES.items()]
(HERE/"module-layout-witness.json").write_text(json.dumps(out,indent=2)+"\n")
for row in out:
    print(row["sha256"][:8], row["storage_binding"], row["statically_read_storage_uses"], row["control_byte_offsets"])

