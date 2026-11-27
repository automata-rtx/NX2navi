"""Derive the real low/high 2D sampled descriptor fixture from the existing fullscreen probe."""

from hashlib import sha256
from pathlib import Path
import runpy
import struct
import sys

HIGH = 16381
LOW = 17


def instructions(words):
    at = 5
    while at < len(words):
        count, opcode = words[at] >> 16, words[at] & 0xffff
        if not count or at + count > len(words):
            raise ValueError("Malformed independently authored pool probe SPIR-V")
        yield at, count, opcode
        at += count


def set_high(words):
    index, = (at + 3 for at, count, opcode in instructions(words)
              if opcode == 43 and count == 4 and words[at + 3] == 18)
    words[index] = HIGH


def as_array_sample(words):
    # The compute fixture samples layer 1 of the same authored pair that graphics samples as layer 0.
    vector, = (at for at, count, opcode in instructions(words) if opcode == 23 and count == 4 and words[at + 3] == 2)
    image, = (at for at, count, opcode in instructions(words) if opcode == 25 and count == 9)
    words[vector + 3] = 3
    words[image + 5] = 1
    vector_id, float_id = words[vector + 1:vector + 3]
    coord, = (at for at, count, opcode in instructions(words) if opcode == 44 and count == 5 and words[at + 1] == vector_id)
    one = words[3]
    words[3] += 1
    words[coord] = (6 << 16) | 44
    words[coord + 5:coord + 5] = [one]
    words[coord:coord] = [(4 << 16) | 43, float_id, one, 0x3f800000]
    list(instructions(words))


def with_direct_alpha(words):
    # Keep the dynamically selected RGB. Alpha independently proves an ordinary direct sample.
    ids = iter(range(words[3], words[3] + 6))
    pointer, direct, loaded, sample, red, merged = ids
    words[3] += 6
    sampled, = (words[at + 1] for at, _, opcode in instructions(words) if opcode == 27)
    lookup, = (at for at, _, opcode in instructions(words) if opcode == 87)
    vector, pool_value, _, coordinate = words[lookup + 1:lookup + 5]
    scalar, = (words[at + 2] for at, _, opcode in instructions(words) if opcode == 23 and words[at + 1] == vector)
    store, = (at for at, _, opcode in instructions(words) if opcode == 62)
    words[store + 2] = merged
    words[store:store] = [
        (4 << 16) | 61, sampled, loaded, direct,
        (5 << 16) | 87, vector, sample, loaded, coordinate,
        (5 << 16) | 81, scalar, red, sample, 0,
        (6 << 16) | 82, vector, merged, red, pool_value, 3,
    ]
    declarations, = (at for at, _, opcode in instructions(words) if opcode == 54)
    words[declarations:declarations] = [(4 << 16) | 32, pointer, 0, sampled, (4 << 16) | 59, pointer, direct, 0]
    annotations, = (at for at, _, opcode in instructions(words) if opcode == 19)
    words[annotations:annotations] = [(4 << 16) | 71, direct, 34, 0, (4 << 16) | 71, direct, 33, 3]
    list(instructions(words))


def generate(out, repo):
    tools = repo / "tools"
    source = tools / "make_pool_restore_probe.py"
    sys.path.insert(0, str(tools))
    try:
        module = runpy.run_path(str(source))
    finally:
        sys.path.pop(0)
    graphics = module["build_module"]()
    compute = module["build_module"](compute=True)
    set_high(graphics)
    set_high(compute)
    as_array_sample(compute)
    mixed = graphics.copy()
    with_direct_alpha(mixed)
    body = module["header"](graphics, "focused_texture_table", Path(__file__).name) + "\n"
    body += module["header"](compute, "focused_texture_array", Path(__file__).name)
    body += "\n" + module["header"](mixed, "focused_texture_mixed", Path(__file__).name)
    marked = graphics.copy()
    marked[1] = 0x00010300  # Eligibility for the renderer's real texture use mark patch.
    body += "\n" + module["header"](marked, "focused_texture_marked", Path(__file__).name)
    marker = runpy.run_path(str(tools / "check_content.py"))["GENERATED_MARKER"]
    out.write_text(body.replace("Do not edit.", f"Do not edit. {marker}"), encoding="utf-8", newline="\n")
    return {"graphics_sha256": sha256(struct.pack(f"<{len(graphics)}I", *graphics)).hexdigest(),
            "compute_sha256": sha256(struct.pack(f"<{len(compute)}I", *compute)).hexdigest(),
            "mixed_sha256": sha256(struct.pack(f"<{len(mixed)}I", *mixed)).hexdigest(),
            "generator_input_sha256": sha256(source.read_bytes()).hexdigest(), "low": LOW, "high": HIGH}

