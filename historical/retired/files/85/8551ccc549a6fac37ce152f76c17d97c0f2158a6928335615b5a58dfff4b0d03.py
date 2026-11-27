"""Derive save-free mixed writer modes from the already guarded placed image fixture."""
from hashlib import sha256
from pathlib import Path
import json

HERE = Path(__file__).resolve().parent
SOURCE = HERE.with_name("resource-core-hybrid-native-effect-origin") / "focused-native/placed_probe.inc"
out = HERE / "fixture/runtime"
out.mkdir(parents=True, exist_ok=True)
body = SOURCE.read_text(encoding="utf-8")


def change(old, new):
    global body
    if body.count(old) != 1:
        raise ValueError(f"Ambiguous fixture anchor {old[:80]!r}")
    body = body.replace(old, new)


change("static uintptr_t gp_blocked_source;", """
#include "joint_writer_spv.h"

static const GfxShader *focused_joint_shader(void) {
    return gfx_shader_own(focused_joint_writer_spv, sizeof focused_joint_writer_spv / sizeof(uint32_t),
        "{\\"key\\":\\"focused-joint-physical-writers\\",\\"stage\\":\\"cs\\",\\"cbufs\\":[],\\"textures\\":[],\\"images\\":[],"
        "\\"sbufs\\":[{\\"binding\\":1,\\"slot\\":0,\\"cb_slot\\":64,\\"cb_offset\\":0,\\"flags\\":1,\\"ptr\\":-1},"
        "{\\"binding\\":2,\\"slot\\":1,\\"cb_slot\\":0,\\"cb_offset\\":196,\\"flags\\":1,\\"ptr\\":-1},"
        "{\\"binding\\":3,\\"slot\\":2,\\"cb_slot\\":0,\\"cb_offset\\":200,\\"flags\\":1,\\"ptr\\":-1}]}");
}

static uintptr_t gp_blocked_source;""")
change("const int overlaps = mode != 1, canceled = mode == 3;",
       "const int overlaps = mode == 2 || mode == 3, canceled = mode == 3, unknown = mode == 4;")
change("    FpProgram depth = {0};", """    uint8_t *external = host.mem + 0x2000;
    memset(external, 0xa5, 64);
    b->guest_written((uintptr_t)external, 64);
    FpProgram depth = {0};""")
start = body.index("    const uint64_t page =")
end = body.index("    const nvn_mapping_t gpa_mapping",start)
body = body[:start] + """    const uint64_t page = 0x80000;
    const uint64_t native_write = actual->original.pool_offset + page + 32;
    const uint64_t granularity = vk_ctx()->props.limits.bufferImageGranularity;
    CHECK(granularity && !(granularity & (granularity - 1)), "known VkBuffer-image granularity");
    const uint64_t padded_lo = actual->offset & ~(granularity - 1);
    const uint64_t padded_end = ((actual->offset + actual->size - 1) | (granularity - 1)) + 1;
    CHECK(native_write >= padded_end, "the actual GPA constituent is physically disjoint");
    const uint64_t second = unknown ? 0 : (uintptr_t)device.mem + (overlaps ? relative : 0xa0000);
    const uint64_t second_native = actual->original.pool_offset + (overlaps ? relative : 0xa0000);
    CHECK(!overlaps || (second_native >= padded_lo && second_native + 24 <= padded_end),
          "the reflected ordinary buffer, by itself, overlaps the actual depth placement");
""" + body[end:]
change("""    const GfxShader *shader = focused_gpa_program((uintptr_t)compat.mem + 32);
    CHECK(shader && gfx_shader_write_inventory_complete(shader) && gfx_shader_guest_writes(shader) == RC_EFFECT_WRITES_GPA,
          "actual selected compute shader has only one bounded GPA output");""", """    const GfxShader *shader = focused_joint_shader();
    CHECK(shader && gfx_shader_write_inventory_complete(shader) &&
          gfx_shader_guest_writes(shader) == (RC_EFFECT_WRITES_GPA | RC_EFFECT_WRITES_BUFFER),
          "real selected shader writes its GPA table and two direct writable bindings");""")
change("""    CHECK(focused_gpa_record(b, &program, 1) && gpa_probe_issued == 1 &&
          !!gpa_probe_dropped == canceled, "actual GPA command with intended recording disposition");""",
       """    const p_bind_program bind = {&program, 1 << GFX_STAGE_CS};
    const p_bind_buf first_out = {NVN_STAGE_CS, 0, (uintptr_t)external, 64};
    const p_bind_buf second_out = {NVN_STAGE_CS, 1, second, 64};
    const p_dispatch groups = {1, 1, 1, 0};
    end = put(stream, OP_BEGIN, NULL, 0);
    end = put(end, OP_BIND_PROGRAM, &bind, sizeof bind);
    end = put(end, OP_BIND_SSBO, &first_out, sizeof first_out);
    end = put(end, OP_BIND_SSBO, &second_out, sizeof second_out);
    end = put(end, OP_DISPATCH, &groups, sizeof groups);
    CHECK(xf_submit(b, stream, end) && gpa_probe_issued == 1 &&
          !!gpa_probe_dropped == canceled, "actual complete mixed command and intended recording disposition");""")
change("    const int invalid_layout = overlaps && !canceled;",
       "    const int invalid_layout = (overlaps && !canceled) || unknown;")
marker = '    printf("focused-gpa-placed: mode=%u'
change(marker, """    b->guest_read((uintptr_t)external, 64);
    for (unsigned i = 0; i < 16; ++i) {
        const uint32_t expected = i == 2 && !canceled ? 0x1368a27d : 0xa5a5a5a5;
        CHECK(((const uint32_t *)external)[i] == expected, "first direct storage word and guards, index %u", i);
    }
    if (!canceled && !unknown) {
        uint8_t *words = host.mem + 0x800;
        const p_copy_b2b raw_one = {(uintptr_t)device.mem + page + 32, (uintptr_t)words, 4};
        const p_copy_b2b raw_two = {second + 20, (uintptr_t)words + 4, 4};
        end = put(stream, OP_BEGIN, NULL, 0);
        end = put(end, OP_COPY_B2B, &raw_one, sizeof raw_one);
        end = put(end, OP_COPY_B2B, &raw_two, sizeof raw_two);
        CHECK(xf_submit(b, stream, end), "genuine GPA and second storage native buffer readback completes");
        b->guest_read((uintptr_t)words, 8);
        CHECK(((uint32_t *)words)[0] == 0x4c494e4b && ((uint32_t *)words)[1] == 0x9257e04f,
              "the actual selected GPA page and actual direct native storage buffer changed");
    }
    b->program_release(&program);
    printf("focused-joint-placed: mode=%u""")
outputs = {"placed_probe.inc": body.encode(), "joint_writer_spv.h": (HERE / "joint_writer_spv.h").read_bytes()}
for name, data in outputs.items():
    (out / name).write_bytes(data)
(HERE / "fixture-manifest.json").write_text(json.dumps({
    "source": str(SOURCE), "source_sha256": sha256(SOURCE.read_bytes()).hexdigest(),
    "files": {f"runtime/{name}": sha256(data).hexdigest() for name, data in outputs.items()}
}, indent=2) + "\n")
