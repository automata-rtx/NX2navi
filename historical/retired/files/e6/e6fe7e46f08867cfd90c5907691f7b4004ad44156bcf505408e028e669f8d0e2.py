"""Create the ordinary direct and indirect disjoint/overlap Vulkan cases."""
from hashlib import sha256
import json
from pathlib import Path
from runpy import run_path


HERE = Path(__file__).resolve().parent
JOINT = HERE.parent / "resource-core-hybrid-native-writer-set/fixture/runtime/placed_probe.inc"
one = run_path(str(HERE / "compose_placed_lifecycle.py"))["edit"]
original = JOINT.read_bytes()
body = original.decode().replace("joint_writer_spv", "plain_writer_spv").replace("focused_joint_shader", "focused_plain_shader")
body = one(body, "focused-joint-physical-writers", "focused-plain-physical-writers")
body = one(body, r'\"cbufs\":[],', r'\"cbufs\":[{\"binding\":4,\"slot\":0}],')
start = body.index(r'        "\"sbufs\":[{')
end = body.index(r'        "{\"binding\":2', start)
body = body[:start] + '        "\\"sbufs\\":["\n' + body[end:]
edits = (
    ("// Real placed D32 draw, one bounded GPA store, and the ordinary transfer selector.",
     "// Real placed D32 draw followed by ordinary direct and indirect buffer writes."),
    ("    const int overlaps = mode == 2 || mode == 3, canceled = mode == 3, unknown = mode == 4;",
     "    const int overlaps = !(mode & 1), indirect = mode >= 3, canceled = 0;"),
    ("placed texture window and a compatibility VA expose a real device buffer",
     "placed texture window and compatibility storage alias share a real device buffer"),
    ('    CHECK(native_write >= padded_end, "the actual GPA constituent is physically disjoint");\n', ""),
    ("    const uint64_t second = unknown ? 0 : (uintptr_t)device.mem + (overlaps ? relative : 0xa0000);\n"
     "    const uint64_t second_native = actual->original.pool_offset + (overlaps ? relative : 0xa0000);",
     "    const uint64_t second_offset = overlaps ? relative : 0xa0000;\n"
     "    const uint64_t second = (uintptr_t)compat.mem;\n"
     "    const uint64_t second_native = actual->original.pool_offset + second_offset;\n"
     "    const nvn_mapping_t second_mapping = {(const NVNmemoryPool *)(const void *)&device, second_offset, 0, PAGE_SIZE};\n"
     "    CHECK(b->pool_map_virtual(&compat, 1, &second_mapping),\n"
     "          \"the ordinary descriptor reaches the exact native page through a compatibility alias\");"),
    ("(RC_EFFECT_WRITES_GPA | RC_EFFECT_WRITES_BUFFER)", "RC_EFFECT_WRITES_BUFFER"),
    ("real selected shader writes its GPA table and two direct writable bindings",
     "real selected shader writes two direct buffers and uses the generated constant bank"),
    ("    end = put(end, OP_DISPATCH, &groups, sizeof groups);",
     """    if (indirect) {
        uint32_t *args = (uint32_t *)(host.mem + 0x4000);
        args[0] = args[1] = args[2] = 1;
        b->guest_written((uintptr_t)args, 12);
        const p_dispatch_ind request = {.ind = (uintptr_t)args};
        end = put(end, OP_DISPATCH_IND, &request, sizeof request);
    } else end = put(end, OP_DISPATCH, &groups, sizeof groups);"""),
    ("actual complete mixed command", "actual original ordinary compute command"),
    ("const int invalid_layout = (overlaps && !canceled) || unknown;", "const int invalid_layout = overlaps;"),
    ("    if (!canceled && !unknown) {", "    {"),
    ("        const p_copy_b2b raw_one = {(uintptr_t)device.mem + page + 32, (uintptr_t)words, 4};\n", ""),
    ("{second + 20, (uintptr_t)words + 4, 4}",
     "{(uintptr_t)device.mem + second_offset + 20, (uintptr_t)words, 4}"),
    ("        end = put(end, OP_COPY_B2B, &raw_one, sizeof raw_one);\n", ""),
    ("genuine GPA and second storage native buffer readback completes", "genuine storage buffer readback completes"),
    ("        b->guest_read((uintptr_t)words, 8);", "        b->guest_read((uintptr_t)words, 4);"),
    ("CHECK(((uint32_t *)words)[0] == 0x4c494e4b && ((uint32_t *)words)[1] == 0x9257e04f,",
     "CHECK(((uint32_t *)words)[0] == 0x9257e04f,"),
    ("the actual selected GPA page and actual direct native storage buffer changed",
     "the second native storage buffer contains the real launched group's value"),
    ('    printf("focused-joint-placed: mode=%u', '    printf("focused-plain-placed: mode=%u'),
    ("(unsigned long long)input_fact.generation, (unsigned long long)native_write,",
     "(unsigned long long)input_fact.generation, (unsigned long long)second_native,"),
)
for before, after in edits:
    body = one(body, before, after)
for before, after in (("    const uint64_t page =", "    const uint64_t granularity"),
                      ("    const nvn_mapping_t gpa_mapping", "    const GfxShader *shader")):
    start = body.index(before)
    body = body[:start] + body[body.index(after, start):]
out = HERE / "plain-fixture"
files = {"focused_plain_placed.inc": body.encode(),
         "plain_writer_spv.h": (out / "runtime/plain_writer_spv.h").read_bytes()}
for name, data in files.items():
    (out / "runtime" / name).write_bytes(data)
(out / "fixture-manifest.json").write_text(json.dumps({"fixture_parent": sha256(original).hexdigest(),
    "files": {f"runtime/{name}": sha256(data).hexdigest() for name, data in files.items()}}, indent=2) + "\n")
