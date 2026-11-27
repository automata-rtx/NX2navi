#include "focused_residency_spv.h"

void vk_exec_probe_shader(const uint8_t *, const GfxShader *);
void focused_compute_prebuild(const GfxShader *, const GfxShader *);
void focused_compute_check_retired(unsigned);

static const GfxShader *focused_residency_shader(void) {
    return gfx_shader_own(focused_plain_writer_spv, sizeof focused_plain_writer_spv / sizeof(uint32_t),
        "{\"key\":\"focused-compute-residency\",\"stage\":\"cs\",\"cbufs\":[{\"binding\":4,\"slot\":0}],"
        "\"textures\":[],\"images\":[],\"sbufs\":["
        "{\"binding\":2,\"slot\":1,\"cb_slot\":0,\"cb_offset\":196,\"flags\":1,\"ptr\":-1},"
        "{\"binding\":3,\"slot\":2,\"cb_slot\":0,\"cb_offset\":200,\"flags\":1,\"ptr\":-1}]}");
}

static int focused_residency_dispatch(const GfxBackend *b, uint8_t *guest) {
    enum { COMPUTE_STAGE_SLOT = 5 };
    pool_t host = {.magic=NVN_POOL_MAGIC, .flags=0x22, .mem=guest+0x800000,
                   .game_mem=guest+0x800000, .size=0x100000};
    CHECK(b->pool_init(&host), "imported compute fixture outputs");
    const GfxShader *cs = focused_residency_shader();
    focused_compute_prebuild(cs, focused_residency_shader());
    uint8_t control[0x880] = {0}, code[0x80] = {0};
    const uint32_t magic = 0x98761234, length = sizeof code, stage = GFX_STAGE_CS << 16, local[] = {1,1,1};
    memcpy(control, &magic, sizeof magic);
    memcpy(control+0x38, &length, sizeof length);
    memcpy(control+0x54, &stage, sizeof stage);
    memcpy(control+0x58, local, sizeof local);
    prog_t program = {.magic=NVN_PROG_MAGIC, .serial=nvn_new_serial(), .nstage=1,
        .sd={{.data=(uintptr_t)code,.control=control}}};
    vk_exec_probe_shader(control, cs);
    const p_bind_program bind = {&program, 1 << GFX_STAGE_CS};
    const p_dispatch groups = {1, 1, 1, 0};
    for (unsigned phase = 0; phase < 2; ++phase) {
        uint8_t *first = host.mem + 0x2000 + phase*0x2000;
        uint8_t *second = first + 0x1000;
        memset(first, 0xa5, 64);
        memset(second, 0x5a, 64);
        b->guest_written((uintptr_t)first, 64);
        b->guest_written((uintptr_t)second, 64);
        const p_bind_buf first_out = {COMPUTE_STAGE_SLOT, 0, (uintptr_t)first, 64};
        const p_bind_buf second_out = {COMPUTE_STAGE_SLOT, 1, (uintptr_t)second, 64};
        _Alignas(8) uint8_t stream[4096];
        uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
        end = put(end, OP_BIND_PROGRAM, &bind, sizeof bind);
        end = put(end, OP_BIND_SSBO, &first_out, sizeof first_out);
        end = put(end, OP_BIND_SSBO, &second_out, sizeof second_out);
        end = put(end, OP_DISPATCH, &groups, sizeof groups);
        end = put(end, OP_DISPATCH, &groups, sizeof groups);
        CHECK(xf_submit(b, stream, end), "the actual ordinary direct dispatches completed");
        b->guest_read((uintptr_t)first, 64);
        b->guest_read((uintptr_t)second, 64);
        for (unsigned i = 0; i < 16; ++i) {
            CHECK(((const uint32_t *)first)[i] == (i == 2 ? 0x1368a27d : 0xa5a5a5a5), "first output and guard %u", i);
            CHECK(((const uint32_t *)second)[i] == (i == 5 ? 0x9257e04f : 0x5a5a5a5a), "second output and guard %u", i);
        }
        b->finish();
        focused_compute_check_retired(phase);
    }
    b->program_release(&program);
    b->pool_fini(&host);
    return 0;
}
