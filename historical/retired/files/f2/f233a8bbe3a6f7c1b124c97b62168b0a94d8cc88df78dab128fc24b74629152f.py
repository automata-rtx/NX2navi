"""Use the existing pooled graphics probe with one static image and a fractional sample."""

from hashlib import sha256
from pathlib import Path
import runpy
import struct
import sys


def instruction(opcode, *operands):
    return [(len(operands) + 1) << 16 | opcode, *operands]


def generate(output, repo):
    tools = repo / "tools"
    reference = tools / "make_pool_restore_probe.py"
    sys.path.insert(0, str(tools))
    try:
        template = runpy.run_path(str(reference))
    finally:
        sys.path.pop(0)
    original = template["build_module"]()
    commands = []
    pos = 5
    while pos < len(original):
        count, opcode = original[pos] >> 16, original[pos] & 0xffff
        assert count and pos + count <= len(original)
        commands.append((opcode, original[pos + 1:pos + count]))
        pos += count

    def find(opcode, accept=lambda args: True):
        result, = [args for op, args in commands if op == opcode and accept(args)]
        return result

    f32, _ = find(22, lambda args: args[-1] == 32)
    vec2, _, _ = find(23, lambda args: args[1:] == [f32, 2])
    half = find(43, lambda args: args[0] == f32 and args[-1] == 0x3f000000)[1]
    left = find(43, lambda args: args[-1] == 17)[1]
    image_index = find(169)[1]
    image_access = find(65, lambda args: args[-1] == image_index)
    image_access[-1] = left
    u, coord = original[3], original[3] + 1
    implicit_sample = find(87)
    assert len(implicit_sample) == 4 and implicit_sample[-1] == find(61, lambda args: args[0] == vec2)[1]
    implicit_sample[-1] = coord

    words = original[:5]
    words[3] += 2
    inserted = False
    for opcode, args in commands:
        if opcode == 59 and not inserted:
            words += instruction(43, f32, u, 0x3ec00000)  # 0.375
            words += instruction(44, vec2, coord, u, half)
            inserted = True
        words += instruction(opcode, *args)
    assert inserted
    marker = runpy.run_path(str(tools / "check_content.py"))["GENERATED_MARKER"]
    header = template["header"](words, "focused_sampler_fraction", Path(__file__).name)
    output.write_text(header.replace("Do not edit.", f"Do not edit. {marker}", 1), encoding="utf-8", newline="\n")
    return {"original_generator_sha256": sha256(reference.read_bytes()).hexdigest(),
            "focused_spirv_sha256": sha256(struct.pack(f"<{len(words)}I", *words)).hexdigest()}


if __name__ == "__main__":
    repo = Path(__file__).resolve().parents[3]
    output = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().with_name("focused_sampler_fraction_spv.h")
    print(generate(output, repo))
