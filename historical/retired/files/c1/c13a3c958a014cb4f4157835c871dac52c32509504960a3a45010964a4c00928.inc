#include "focused_finite_args_spv.h"

enum { FOCUSED_FINITE_WRITE = 17, FOCUSED_FINITE_CANCEL = 18 };
#define FOCUSED_ARG_XOR UINT32_C(0xa5a5a5a5)
#define FOCUSED_ARG_GUARD UINT32_C(0x31425364)

static int focused_finite_programs(FocusedProgram *write, FocusedProgram *observe, int canceled) {
    const uint32_t *words = canceled ? buffer_probe_write_two : buffer_probe_write_three;
    const size_t bytes = canceled ? sizeof buffer_probe_write_two : sizeof buffer_probe_write_three;
    const GfxShader *writer = gfx_shader_own(words, bytes / sizeof *words,
        "{\"key\":\"focused-finite-argument-writer\",\"stage\":\"cs\",\"cbufs\":[],"
        "\"sbufs\":[{\"binding\":0,\"cb_slot\":0,\"cb_offset\":196,\"flags\":1}],"
        "\"textures\":[],\"images\":[]}");
    const GfxShader *reader = gfx_shader_own(buffer_probe_readonly,
        sizeof buffer_probe_readonly / sizeof *buffer_probe_readonly,
        "{\"key\":\"focused-finite-argument-observer\",\"stage\":\"cs\",\"cbufs\":[],"
        "\"sbufs\":[{\"binding\":0,\"cb_slot\":0,\"cb_offset\":196,\"flags\":0},"
        "{\"binding\":1,\"cb_slot\":0,\"cb_offset\":200,\"flags\":1}],"
        "\"textures\":[],\"images\":[]}");
    CHECK(writer && reader && gfx_shader_write_inventory_complete(writer) && gfx_shader_write_inventory_complete(reader),
          "authored finite storage descriptor reflection and actual shader write inventory");
    focused_make_program(write, writer);
    focused_make_program(observe, reader);
    return 0;
}

static uint8_t *focused_finite_args(uint8_t *end, const FocusedProgram *program, uint64_t args, uint64_t report) {
    const p_bind_program program_bind = {&program->program, 1 << GFX_STAGE_CS};
    end = put(end, OP_BIND_PROGRAM, &program_bind, sizeof program_bind);
    const p_bind_buf arguments = {GFX_STAGE_CS, 0, args, sizeof(VkDispatchIndirectCommand)};
    end = put(end, OP_BIND_SSBO, &arguments, sizeof arguments);
    if (report) {
        const p_bind_buf result = {GFX_STAGE_CS, 1, report, sizeof(VkDispatchIndirectCommand)};
        end = put(end, OP_BIND_SSBO, &result, sizeof result);
    }
    const p_dispatch dispatch = {2, 1, 1};
    return put(end, OP_DISPATCH, &dispatch, sizeof dispatch);
}

static int focused_finite_report(const GfxBackend *b, const uint8_t *report, const uint32_t *expected,
                                 unsigned words, const char *label) {
    const unsigned bytes = words * sizeof *expected;
    b->guest_read((uintptr_t)report, bytes);
    for (unsigned i = 0; i < words; ++i) {
        uint32_t value;
        memcpy(&value, report + i * sizeof value, sizeof value);
        CHECK(value == expected[i], "%s actual word %u=%#x expected %#x", label, i, value, expected[i]);
    }
    CHECK(sparse_buffer_probe_guard(report - IMAGE_RMW_GUARD, IMAGE_RMW_GUARD, 0x54) &&
          sparse_buffer_probe_guard(report + bytes, IMAGE_RMW_GUARD, 0x54), "%s separate host report guards", label);
    return 0;
}
