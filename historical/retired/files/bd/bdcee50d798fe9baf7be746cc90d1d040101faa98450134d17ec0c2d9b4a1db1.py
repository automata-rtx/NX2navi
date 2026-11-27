"""Assemble the actual address-table store plus two direct reflected SSBO stores."""
from hashlib import sha256
from pathlib import Path

HERE = Path(__file__).resolve().parent
PARENT = HERE.with_name("resource-core-hybrid-finite-gpa-footprint") / "focused-native"
source = (PARENT / "make_gpa_region.py").read_text(encoding="utf-8")


def change(old, new):
    global source
    if source.count(old) != 1:
        raise ValueError(f"Ambiguous verified shader anchor {old!r}")
    source = source.replace(old, new)


change("ROOT = HERE.parents[2]", "ROOT = HERE.parents[1]")
change("addresses = tuple(0x10020 + i * 8 for i in range(57))",
       "direct_a, direct_b = a.id(), a.id()\naddresses = (0x10020,)")
change("0x4c494e4b, 0xfffffffc)", "0x4c494e4b, 0xfffffffc, 5, 0x1368a27d, 0x9257e04f)")
change("a.op('dec', 71, block, 2)",
       """for variable, binding in ((direct_a, 2), (direct_b, 3)):
    a.op('dec', 71, variable, 34, 0)
    a.op('dec', 71, variable, 33, binding)
a.op('dec', 71, block, 2)""")
change("a.op('types', 59, block_p, table, 12)",
       """for variable in (table, direct_a, direct_b):
    a.op('types', 59, block_p, variable, 12)""")
change("a.op('func', 253)", """for variable, offset, data in ((direct_a, 2, 0x1368a27d), (direct_b, 5, 0x9257e04f)):
    address = value(65, word_p, variable, c[0], c[offset])
    a.op('func', 62, address, c[data])
a.op('func', 253)""")
source = source.replace("gpa_long_writer", "joint_writer").replace("make_gpa_region.py. Do not edit.",
                                                                 "make_probe.py. Do not edit.")
exec(compile(source, "verified GPA shader derivation", "exec"), {"__file__": str(HERE / "make_probe.py")})
if not sha256((HERE / "joint_writer.spv").read_bytes()).hexdigest():
    raise RuntimeError("Missing produced SPIR-V")
