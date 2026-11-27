"""Assemble a save-free writer with the production GPA table lookup and two runtime BDA stores."""
from hashlib import sha256
from pathlib import Path
import runpy
import struct

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
MODULE = runpy.run_path(str(ROOT / 'tools/make_dlaa_mask.py'))
a = MODULE['Asm']()
void, function, word, wide, flag, array, block, block_p, word_p, bda = (a.id() for _ in range(10))
table, main, entry = (a.id() for _ in range(3))
addresses = tuple(0x10020 + i * 8 for i in range(57))
constants = (0, 1, 2, 3, 4, 8, 12, 16, 24, 32, 128, 256, 4092, 4095, 4096, 65552,
             0x4c494e4b, 0xfffffffc) + addresses
c = {k: a.id() for k in constants}

for cap in (1, 11, 5347):
    a.op('cap', 17, cap)
a.op('cap', 10, *MODULE['string']('SPV_KHR_physical_storage_buffer'))
a.op('mem', 14, 5348, 1)
a.op('entry', 15, 5, main, *MODULE['string']('main'))
a.op('exec', 16, main, 17, 1, 1, 1)
for variable, decoration, value in ((table, 34, 0), (table, 33, 1), (array, 6, 4)):
    a.op('dec', 71, variable, decoration, value)
a.op('dec', 71, block, 2)
a.op('dec', 72, block, 0, 35, 0)
a.op('types', 19, void)
a.op('types', 33, function, void)
a.op('types', 21, word, 32, 0)
a.op('types', 21, wide, 64, 0)
a.op('types', 20, flag)
a.op('types', 29, array, word)
a.op('types', 30, block, array)
for pointer, storage, value in ((block_p, 12, block), (word_p, 12, word), (bda, 5349, word)):
    a.op('types', 32, pointer, storage, value)
a.op('types', 59, block_p, table, 12)
for k, v in c.items():
    a.op('types', 43, word, v, k)

def value(op, typ, *args):
    name = a.id()
    a.op('func', op, typ, name, *args)
    return name

def table_word(index):
    return value(61, word, value(65, word_p, table, c[0], index))

def pair(lo, hi):
    return value(197, wide, value(113, wide, lo), value(196, wide, value(113, wide, hi), c[32]))

a.op('func', 54, void, main, 0, function)
a.op('func', 248, entry)
for logical in addresses:
    low, high = c[logical], c[128]
    index = value(197, word, value(196, word, high, c[8]), value(194, word, low, c[24]))
    l1 = value(169, word, value(176, flag, high, c[256]), index, c[0])
    chunk = table_word(value(128, word, l1, c[16]))
    block_offset = value(128, word, value(132, word, chunk, c[4096]), c[65552])
    page = value(199, word, value(194, word, low, c[12]), c[4095])
    record = table_word(value(128, word, block_offset, page))
    record_word = value(128, word, table_word(c[2]), value(132, word, record, c[4]))
    displacement = pair(value(199, word, low, c[0xfffffffc]), high)
    mapped = value(171, flag, record, c[0])
    primary_lo, primary_hi = table_word(record_word), table_word(value(128, word, record_word, c[1]))
    for twin in (False, True):
        if twin:
            lo = table_word(value(128, word, record_word, c[2]))
            hi = table_word(value(128, word, record_word, c[3]))
            same = value(167, flag, value(170, flag, lo, primary_lo), value(170, flag, hi, primary_hi))
            installed = value(167, flag, mapped, value(168, flag, same))
            dummy_lo, dummy_hi = 3, 4
        else:
            lo, hi, installed, dummy_lo, dummy_hi = primary_lo, primary_hi, mapped, 0, 1
        address = value(128, wide, displacement, pair(lo, hi))
        dummy = value(128, wide, pair(table_word(c[dummy_lo]), table_word(c[dummy_hi])),
                      value(113, wide, value(199, word, low, c[4092])))
        selected = value(169, wide, installed, address, dummy)
        ptr = value(120, bda, selected)
        a.op('func', 62, ptr, c[0x4c494e4b], 2, 4)
a.op('func', 253)
a.op('func', 56)
words = a.words()
words[1] = 0x00010300
raw = struct.pack(f'<{len(words)}I', *words)
(HERE/'gpa_long_writer.spv').write_bytes(raw)
header = '\n'.join('    ' + ', '.join(f'0x{x:08x}' for x in words[i:i+8]) + ',' for i in range(0, len(words), 8))
(HERE/'gpa_long_writer_spv.h').write_text(
    '// Generated from make_gpa_region.py. Do not edit.\n#include <stdint.h>\n'
    'static const uint32_t focused_gpa_long_writer_spv[] = {\n' + header + '\n};\n')
print(f'{len(words)} words {sha256(raw).hexdigest()}')

