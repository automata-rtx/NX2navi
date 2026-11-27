"""Assemble a known-value witness of the archived p102 coverage and a native Vk122 reader."""

import hashlib
from pathlib import Path
import runpy
import struct

FOCUS = Path(__file__).resolve().parent
REPO = FOCUS.parents[2]
CANONICAL = Path("D:/NX2NaviPrivateDiagnostics/resource-path-canonical/indirect-rmw-image-producer-v1/spirv/p102-final.spv")
CANONICAL_SHA = "6128e8a21f988ecdf43c5e52af6d89b350991b7c5b807b43298dfdbbd8d1172d"


def storage(assembler):
    a = assembler["Asm"]()
    v, fn, i, u, b, i2, i4, u3, u4, seq, bank, img = (a.id() for _ in range(12))
    ip, lp, up, bp, sp, lin, gid, ctl, target, main, entry = (a.id() for _ in range(11))
    c = {k: a.id() for k in (0, 1, 2, 3, 6, 7, 8, 16)}
    a.op("cap", 17, 1)
    a.op("mem", 14, 0, 1)
    a.op("entry", 15, 5, main, *assembler["string"]("main"), lin, gid)
    a.op("exec", 16, main, 17, 128, 1, 1)
    for name, decoration, value in ((lin, 11, 29), (gid, 11, 26), (ctl, 34, 0), (ctl, 33, 4),
                                    (target, 34, 0), (target, 33, 3), (seq, 6, 16)):
        a.op("dec", 71, name, decoration, value)
    a.op("dec", 71, bank, 2)
    a.op("dec", 71, target, 25)
    a.op("dec", 72, bank, 0, 35, 0)
    a.op("types", 19, v)
    a.op("types", 33, fn, v)
    a.op("types", 21, i, 32, 1)
    a.op("types", 21, u, 32, 0)
    a.op("types", 20, b)
    for name, elem, count in ((i2, i, 2), (i4, i, 4), (u3, u, 3), (u4, u, 4)):
        a.op("types", 23, name, elem, count)
    for val, name in c.items():
        a.op("types", 43, u, name, val)
    a.op("types", 28, seq, i4, c[8])
    a.op("types", 30, bank, seq)
    a.op("types", 25, img, u, 1, 0, 0, 0, 2, 33)
    for name, storage_class, elem in ((ip, 1, u), (lp, 1, u3), (up, 2, i), (bp, 2, bank), (sp, 0, img)):
        a.op("types", 32, name, storage_class, elem)
    for ptr, name, storage_class in ((ip, lin, 1), (lp, gid, 1), (bp, ctl, 2), (sp, target, 0)):
        a.op("types", 59, ptr, name, storage_class)

    def value(op, typ, *args):
        name = a.id()
        a.op("func", op, typ, name, *args)
        return name

    def control(vec, lane):
        return value(61, i, value(65, up, ctl, c[0], c[vec], c[lane]))

    a.op("func", 54, v, main, 0, fn)
    a.op("func", 248, entry)
    lane = value(61, u, lin)
    group = value(61, u3, gid)
    group_x, group_y = (value(81, u, group, n) for n in (0, 1))
    x = value(128, u, value(132, u, group_x, c[16]), value(199, u, lane, c[7]))
    y = value(128, u, value(132, u, group_y, c[16]), value(194, u, lane, c[3]))
    x_right = value(128, u, x, c[8])
    y = value(124, i, y)
    max_x, max_y, org_x, org_y = (control(vec, lane) for vec, lane in ((6, 2), (6, 3), (7, 0), (7, 1)))
    for sample_x, color_component in ((x, 2), (x_right, 3)):
        active, merge = a.id(), a.id()
        sample_x = value(124, i, sample_x)
        in_bounds = value(167, b, value(179, b, sample_x, max_x), value(179, b, y, max_y))
        a.op("func", 247, merge, 0)
        a.op("func", 250, in_bounds, active, merge)
        a.op("func", 248, active)
        coordinate = value(80, i2, value(128, i, sample_x, org_x), value(128, i, y, org_y))
        color = value(124, u, control(7, color_component))
        words = value(80, u4, color, c[0], c[0], c[0])
        a.op("func", 99, value(61, img, target), coordinate, words)
        a.op("func", 249, merge)
        a.op("func", 248, merge)
    a.op("func", 253)
    a.op("func", 56)
    return a.words()


def fragment(assembler):
    a = assembler["Asm"]()
    v, fn, i, f, i2, f2, f4, img, combined = (a.id() for _ in range(9))
    in4, out4, ptr, pos, rgba, src, zero, main, entry = (a.id() for _ in range(9))
    a.op("cap", 17, 1)
    a.op("mem", 14, 0, 1)
    a.op("entry", 15, 4, main, *assembler["string"]("main"), pos, rgba)
    a.op("exec", 16, main, 7)
    for name, decoration, val in ((pos, 11, 15), (rgba, 30, 0), (src, 34, 0), (src, 33, 5)):
        a.op("dec", 71, name, decoration, val)
    a.op("types", 19, v)
    a.op("types", 33, fn, v)
    a.op("types", 21, i, 32, 1)
    a.op("types", 22, f, 32)
    for name, scalar, count in ((i2, i, 2), (f2, f, 2), (f4, f, 4)):
        a.op("types", 23, name, scalar, count)
    a.op("types", 25, img, f, 1, 0, 0, 0, 1, 0)
    a.op("types", 27, combined, img)
    a.op("types", 43, i, zero, 0)
    for ident, sc, typ in ((in4, 1, f4), (out4, 3, f4), (ptr, 0, combined)):
        a.op("types", 32, ident, sc, typ)
    for ident, sc, typ in ((pos, 1, in4), (rgba, 3, out4), (src, 0, ptr)):
        a.op("types", 59, typ, ident, sc)

    def value(op, typ, *args):
        name = a.id()
        a.op("func", op, typ, name, *args)
        return name

    a.op("func", 54, v, main, 0, fn)
    a.op("func", 248, entry)
    coord = value(61, f4, pos)
    xy = value(110, i2, value(79, f2, coord, coord, 0, 1))
    raw = value(100, img, value(61, combined, src))
    a.op("func", 62, rgba, value(95, f4, raw, xy, 2, zero))
    a.op("func", 253)
    a.op("func", 56)
    return a.words()


def generate(output):
    assert hashlib.sha256(CANONICAL.read_bytes()).hexdigest() == CANONICAL_SHA
    assembler = runpy.run_path(str(REPO / "tools/make_dlaa_mask.py"))
    marker = runpy.run_path(str(REPO / "tools/check_content.py"))["GENERATED_MARKER"]
    entries = (("focused_c0_store", storage(assembler)), ("focused_c0_reader", fragment(assembler)))
    lines = [f"// Generated by make_c0_probe.py. {marker}", "#pragma once", "#include <stdint.h>"]
    digests = {}
    for name, words in entries:
        raw = struct.pack(f"<{len(words)}I", *words)
        (output.parent / (name + ".spv")).write_bytes(raw)
        digests[name] = hashlib.sha256(raw).hexdigest()
        lines.append(f"static const uint32_t {name}_spv[] = {{")
        lines.extend("    " + ", ".join(f"0x{word:08x}" for word in words[i:i + 8]) + ","
                     for i in range(0, len(words), 8))
        lines.append("};")
    output.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    return digests


if __name__ == "__main__":
    print(generate(FOCUS / "focused_c0_probe_spv.h"))
