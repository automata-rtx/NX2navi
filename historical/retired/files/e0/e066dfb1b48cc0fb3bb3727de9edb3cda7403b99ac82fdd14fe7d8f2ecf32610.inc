// Included after the archived retained-image seed and raw readback helpers.
#include "focused_compute_reader_spv.h"

static const GfxShader *focused_compute_reader_program(void) {
    static const char reflection[] = "{\"key\":\"held-rgba8-read\",\"stage\":\"cs\",\"cbufs\":[],\"images\":[],"
        "\"textures\":[{\"binding\":1,\"cbuf_slot\":2,\"handle\":18,\"type\":3}],"
        "\"sbufs\":[{\"binding\":2,\"slot\":0,\"cb_slot\":0,\"cb_offset\":196,\"flags\":1}]}";
    return gfx_shader_own(focused_rgba8_read_spv, sizeof focused_rgba8_read_spv / sizeof *focused_rgba8_read_spv, reflection);
}

static void focused_compute_report_seed(const GfxBackend *b, uint8_t *report) {
    memset(report - IMAGE_RMW_GUARD, 0xd3, IMAGE_RMW_BYTES + 2 * IMAGE_RMW_GUARD);
    b->guest_written((uintptr_t)report - IMAGE_RMW_GUARD, IMAGE_RMW_BYTES + 2 * IMAGE_RMW_GUARD);
}

static uint8_t *focused_compute_report_ops(uint8_t *end, const prog_t *reader, uint8_t *report) {
    const p_bind_program program = {reader, 1 << GFX_STAGE_CS};
    end = put(end, OP_BIND_PROGRAM, &program, sizeof program);
    const p_bind_handles sample = {.stage = GFX_STAGE_CS, .first = 5, .n = 1,
        .h = {IMAGE_RMW_READER_SLOT | ((uint64_t)IMAGE_RMW_SAMPLER << 20)}};
    end = put(end, OP_BIND_TEX, &sample, sizeof sample);
    const p_bind_buf output = {.stage = GFX_STAGE_CS, .index = 0, .addr = (uintptr_t)report, .size = IMAGE_RMW_BYTES};
    end = put(end, OP_BIND_SSBO, &output, sizeof output);
    const p_dispatch dispatch = {IMAGE_RMW_W / 8, IMAGE_RMW_H / 4, 1};
    return put(end, OP_DISPATCH, &dispatch, sizeof dispatch);
}

static int focused_compute_report_check(const GfxBackend *b, const char *label, uint8_t *report,
                                        const uint32_t expected[IMAGE_RMW_WORDS]) {
    b->guest_read((uintptr_t)report - IMAGE_RMW_GUARD, IMAGE_RMW_BYTES + 2 * IMAGE_RMW_GUARD);
    for (unsigned i = 0; i < IMAGE_RMW_WORDS; ++i) {
        uint32_t value;
        memcpy(&value, report + i * sizeof value, sizeof value);
        CHECK(value == expected[i], "%s compute sample %u got %08x expected %08x", label, i, value, expected[i]);
    }
    CHECK(sparse_buffer_probe_guard(report - IMAGE_RMW_GUARD, IMAGE_RMW_GUARD, 0xd3) &&
          sparse_buffer_probe_guard(report + IMAGE_RMW_BYTES, IMAGE_RMW_GUARD, 0xd3), "%s compute readback guards", label);
    printf("held-rgba8: %s %u compute samples and %u report guards exact\n", label, IMAGE_RMW_WORDS, 2 * IMAGE_RMW_GUARD);
    return 0;
}
