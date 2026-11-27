"""Assemble exact guarded UBO, readonly storage and indexed geometry driver modules."""

from hashlib import sha256
from pathlib import Path
import runpy
import struct

FOCUS = Path(__file__).resolve().parent
WORKTREE = FOCUS.parents[2]


def new_module(tools, model):
    a = tools["Asm"]()
    v, fn, u, f, b, f4, x, out, main, block = (a.id() for _ in range(10))
    c = {k: a.id() for k in (0, 1, 2, 3, 4, 5, 6, 12, 37, 59, 60)}
    floats = {k: a.id() for k in (-1.0, 0.0, 1.0)}
    a.op("cap", 17, 1)
    a.op("mem", 14, 0, 1)
    a.op("entry", 15, model, main, *tools["string"]("main"), *((x, out) if model == 0 else (out,)))
    a.op("dec", 71, out, 11 if model == 0 else 30, 0)
    if model == 0:
        a.op("dec", 71, x, 11, 42)
    else:
        a.op("exec", 16, main, 7)
    a.op("types", 19, v)
    a.op("types", 33, fn, v)
    a.op("types", 21, u, 32, 0)
    a.op("types", 22, f, 32)
    a.op("types", 20, b)
    a.op("types", 23, f4, f, 4)
    for k, ident in c.items():
        a.op("types", 43, u, ident, k)
    for k, ident in floats.items():
        a.op("types", 43, f, ident, tools["f32"](k))

    def uniform(name, desc, binding, last, stride, writable=False):
        seq, bank, ptr = (a.id() for _ in range(3))
        a.op("dec", 71, name, 34, 0)
        a.op("dec", 71, name, 33, binding)
        a.op("dec", 71, seq, 6, stride)
        a.op("dec", 71, bank, 2 if desc == "ubo" else 3)
        a.op("dec", 72, bank, 0, 35, 0)
        if desc == "ssbo" and not writable:
            a.op("dec", 72, bank, 0, 24)
        element = u
        if desc == "ubo":
            element = a.id()
            a.op("types", 23, element, u, 4)
        a.op("types", 28, seq, element, c[last])
        a.op("types", 30, bank, seq)
        a.op("types", 32, ptr, 2, bank)
        return ptr

    def value(op, typ, *args):
        result = a.id()
        a.op("func", op, typ, result, *args)
        return result

    return a, (v, fn, u, f, b, f4, x, out, main, block), c, floats, uniform, value


def vertex(tools, write_probe):
    a, (v, fn, u, f, b, f4, index, out, main, block), c, fc, uniform, emit = new_module(tools, 0)
    s, index_ptr, out_ptr, rw = (a.id() for _ in range(4))
    a.op("types", 21, s, 32, 1)
    a.op("types", 32, index_ptr, 1, s)
    a.op("types", 32, out_ptr, 3, f4)
    if write_probe:
        source, destination = a.id(), a.id()
        source_type = uniform(source, "ssbo", 2, 4, 4)
        dest_type = uniform(destination, "ssbo", 3, 12, 4, writable=True)
        a.op("types", 32, rw, 2, u)
    a.op("types", 59, index_ptr, index, 1)
    a.op("types", 59, out_ptr, out, 3)
    if write_probe:
        a.op("types", 59, source_type, source, 2)
        a.op("types", 59, dest_type, destination, 2)
    a.op("func", 54, v, main, 0, fn)
    a.op("func", 248, block)
    ident = emit(124, u, emit(61, s, index))
    if write_probe:
        # An original readonly scalar controls the output address. Every native index is unique.
        base = emit(61, u, emit(65, rw, source, c[0], c[0]))
        item = emit(128, u, ident, base)
        dst = emit(65, rw, destination, c[0], item)
        a.op("func", 62, dst, emit(128, u, ident, c[37]))
    j = emit(137, u, ident, c[6])

    def member(*values):
        x, *rest = values
        ok = emit(170, b, j, c[x])
        for value in rest:
            ok = emit(166, b, ok, emit(170, b, j, c[value]))
        return ok

    left = emit(176, b, ident, c[6])
    shift = emit(169, f, left, fc[0], fc[1])
    x = emit(129, f, shift, emit(169, f, member(1, 4, 5), fc[0], fc[-1]))
    y = emit(169, f, member(2, 3, 5), fc[1], fc[-1])
    a.op("func", 62, out, emit(80, f4, x, y, fc[0], fc[1]))
    a.op("func", 253)
    a.op("func", 56)
    return a.words()


def vertex_input(tools):
    a = tools["Asm"]()
    v, fn, f, f4, in_ptr, out_ptr, position, out, main, block, value = (a.id() for _ in range(11))
    a.op("cap", 17, 1)
    a.op("mem", 14, 0, 1)
    a.op("entry", 15, 0, main, *tools["string"]("main"), position, out)
    a.op("dec", 71, position, 30, 0)
    a.op("dec", 71, out, 11, 0)
    a.op("types", 19, v)
    a.op("types", 33, fn, v)
    a.op("types", 22, f, 32)
    a.op("types", 23, f4, f, 4)
    a.op("types", 32, in_ptr, 1, f4)
    a.op("types", 32, out_ptr, 3, f4)
    a.op("types", 59, in_ptr, position, 1)
    a.op("types", 59, out_ptr, out, 3)
    a.op("func", 54, v, main, 0, fn)
    a.op("func", 248, block)
    a.op("func", 61, f4, value, position)
    a.op("func", 62, out, value)
    a.op("func", 253)
    a.op("func", 56)
    return a.words()


def fragment(tools):
    a, (v, fn, u, f, _, f4, _, out, main, block), c, fc, uniform, emit = new_module(tools, 4)
    ptr, out_ptr, ub, tail, sb = (a.id() for _ in range(5))
    ubo = uniform(ub, "ubo", 1, 60, 16)
    alias = uniform(tail, "ubo", 4, 60, 16)
    ssbo = uniform(sb, "ssbo", 2, 4, 4)
    a.op("types", 32, ptr, 2, u)
    a.op("types", 32, out_ptr, 3, f4)
    a.op("types", 59, out_ptr, out, 3)
    a.op("types", 59, ubo, ub, 2)
    a.op("types", 59, alias, tail, 2)
    a.op("types", 59, ssbo, sb, 2)
    a.op("func", 54, v, main, 0, fn)
    a.op("func", 248, block)

    def load(bank, *address):
        return emit(61, u, emit(65, ptr, bank, *(c[k] for k in address)))

    red, green = load(ub, 0, 2, 0), load(tail, 0, 59, 3)
    blue = emit(198, u, load(sb, 0, 0), load(sb, 0, 3))
    channels = [emit(112, f, item) for item in (red, green, blue)]
    a.op("func", 62, out, emit(80, f4, *channels, fc[1]))
    a.op("func", 253)
    a.op("func", 56)
    return a.words()


def generate(header):
    tools = runpy.run_path(str(WORKTREE / "tools/make_dlaa_mask.py"))
    marker = runpy.run_path(str(WORKTREE / "tools/check_content.py"))["GENERATED_MARKER"]
    modules = {
        "focused_regular_vertex": vertex(tools, False),
        "focused_regular_vertex_input": vertex_input(tools),
        "focused_regular_vertex_effect": vertex(tools, True),
        "focused_regular_fragment": fragment(tools),
    }
    lines = [f"// Generated by make_regular_probe.py. {marker}", "#pragma once", "#include <stdint.h>"]
    digests = {}
    for name, words in modules.items():
        raw = struct.pack(f"<{len(words)}I", *words)
        (header.parent / (name + ".spv")).write_bytes(raw)
        digests[name] = sha256(raw).hexdigest()
        lines.append(f"static const uint32_t {name}_spv[] = {{")
        lines.extend("    " + ", ".join(f"0x{word:08x}" for word in words[i:i + 8]) + ","
                     for i in range(0, len(words), 8))
        lines.append("};")
    header.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    return digests


if __name__ == "__main__":
    print(generate(FOCUS / "focused_regular_spv.h"))
