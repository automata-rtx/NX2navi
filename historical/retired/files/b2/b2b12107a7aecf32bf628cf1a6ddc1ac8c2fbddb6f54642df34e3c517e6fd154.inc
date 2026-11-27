#include "hdr_fullscreen_spv.h"
#include "focused_mesh_argument_spv.h"

enum { ARGUMENT_GUARD = 8, ARGUMENT_SLOT_BYTES = 256, ARGUMENT_RECORDS = 3 };
enum { ARG_WARM, ARG_DIRECT, ARG_INDIRECT, ARG_CANCEL };
enum { REPORT_GUARD = 64, REPORT_BYTES = REPORT_GUARD * 2 + TEX_W * TEX_H * sizeof(uint32_t) };
static int mesh_cancel_tail, mesh_canceled_commands;

int focused_mesh_argument_finish(int recorded) {
    if (!mesh_cancel_tail || !recorded) return recorded;
    mesh_cancel_tail = 0;
    mesh_canceled_commands = recorded;
    return 0;
}

static uint8_t *mesh_reference_draw(uint8_t *end, const prog_t *mesh, uint64_t uniform, uint64_t argument,
                                    unsigned rectangle, unsigned direct_count) {
    const unsigned left = rectangle * (TEX_W / ARGUMENT_RECORDS);
    p_viewports view = {.n = 1};
    view.v[0][0] = (float)left;
    view.v[0][2] = (float)(TEX_W / ARGUMENT_RECORDS);
    view.v[0][3] = TEX_H;
    view.v[0][5] = 1.0f;
    end = put(end, OP_VIEWPORTS, &view, sizeof view);
    const p_scissor scissor = {left, 0, TEX_W / ARGUMENT_RECORDS, TEX_H};
    end = put(end, OP_SCISSOR, &scissor, sizeof scissor);
    const p_bind_program program = {mesh, 0xc2};
    end = put(end, OP_BIND_PROGRAM, &program, sizeof program);
    const p_bind_buf parameters = {7, 0, uniform, 256};
    end = put(end, OP_BIND_UBO, &parameters, sizeof parameters);
    if (direct_count) {
        const p_draw_mesh direct = {0, direct_count, 0};
        return put(end, OP_DRAW_MESH, &direct, sizeof direct);
    }
    const p_draw_mesh_ind indirect = {argument, 0, 0, 0, 0};
    return put(end, OP_DRAW_MESH_IND, &indirect, sizeof indirect);
}

static uint8_t *mesh_argument_compute(uint8_t *end, const prog_t *program, uint64_t argument) {
    const p_bind_program bind = {program, 1 << GFX_STAGE_CS};
    end = put(end, OP_BIND_PROGRAM, &bind, sizeof bind);
    const p_bind_buf output = {GFX_STAGE_CS, 0, argument, sizeof(uint32_t)};
    end = put(end, OP_BIND_SSBO, &output, sizeof output);
    const p_dispatch dispatch = {2, 1, 1};
    return put(end, OP_DISPATCH, &dispatch, sizeof dispatch);
}

static uint8_t *mesh_argument_fragment(uint8_t *end, const prog_t *program, uint64_t argument) {
    const p_bind_program bind = {program, 3};
    end = put(end, OP_BIND_PROGRAM, &bind, sizeof bind);
    const p_bind_buf output = {NVN_STAGE_FS, 0, argument, sizeof(uint32_t)};
    end = put(end, OP_BIND_SSBO, &output, sizeof output);
    p_viewports view = {.n = 1};
    view.v[0][2] = TEX_W;
    view.v[0][3] = TEX_H;
    view.v[0][5] = 1.0f;
    end = put(end, OP_VIEWPORTS, &view, sizeof view);
    const p_scissor scissor = {TEX_W - 1, 0, 1, 1};
    end = put(end, OP_SCISSOR, &scissor, sizeof scissor);
    const p_draw draw = {NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3, 0, 0};
    return put(end, OP_DRAW, &draw, sizeof draw);
}

static uint8_t *mesh_argument_read(uint8_t *end, const tex_t *target, const uint8_t *report) {
    const p_copy_b2t copy = {.src=(uintptr_t)report+REPORT_GUARD, .tex=target, .r={0,0,0,TEX_W,TEX_H,1}};
    return put(end, OP_COPY_T2B, &copy, sizeof copy);
}

static int mesh_argument_picture(const GfxBackend *b, tex_t *target, const prog_t *mesh, const prog_t *compute,
                                 const prog_t *fragment, uint64_t uniforms, uint64_t args,
                                 uint8_t *report, int mode, uint32_t *pixels) {
    const unsigned expected[] = {8, 12, 16};
    _Alignas(8) uint8_t stream[8192];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    if (mode == ARG_INDIRECT || mode == ARG_CANCEL)
        end = mesh_argument_compute(end, compute, args + ARGUMENT_SLOT_BYTES);
    const p_set_rt attachment = {.n = 1, .color = {target}};
    end = put(end, OP_SET_RT, &attachment, sizeof attachment);
    const p_scissor whole = {0, 0, TEX_W, TEX_H};
    end = put(end, OP_SCISSOR, &whole, sizeof whole);
    const p_clear_color clear = {0, 0xf, {mode == ARG_CANCEL ? 0.9f : 0.2f, 0.4f, 0.6f, 1.0f}};
    end = put(end, OP_CLEAR_COLOR, &clear, sizeof clear);
    for (unsigned i = 0; i < (mode == ARG_WARM ? 1 : ARGUMENT_RECORDS); ++i) {
        if (i == 2 && mode != ARG_DIRECT) end = mesh_argument_fragment(end, fragment, args + i * ARGUMENT_SLOT_BYTES);
        end = mesh_reference_draw(end, mesh, uniforms, args + i * ARGUMENT_SLOT_BYTES, i,
                                  mode == ARG_DIRECT ? expected[i] : 0);
    }
    memset(report, 0xdb, REPORT_BYTES);
    b->guest_written((uintptr_t)report, REPORT_BYTES);
    end = mesh_argument_read(end, target, report);
    put(end, OP_END, NULL, 0);
    mesh_cancel_tail = mode == ARG_CANCEL;
    uint64_t stream_handle = (uintptr_t)stream;
    const uint64_t fence = b->submit(&stream_handle, 1);
    CHECK(fence && b->fence_wait(fence, UINT64_C(10000000000)), "actual mesh scene reached its fence");
    CHECK(!mesh_cancel_tail, "known-unhanded tail reached recording disposition");
    b->guest_read((uintptr_t)report, REPORT_BYTES);
    if (mode == ARG_CANCEL) {
        for (unsigned i = 0; i < REPORT_BYTES; ++i) CHECK(report[i] == 0xdb, "unhanded image copy wrote byte %u", i);
        end = mesh_argument_read(put(stream, OP_BEGIN, NULL, 0), target, report);
        put(end, OP_END, NULL, 0);
        const uint64_t recovery = b->submit(&stream_handle, 1);
        CHECK(recovery && b->fence_wait(recovery, UINT64_C(10000000000)), "old target was read after cancellation");
        b->guest_read((uintptr_t)report, REPORT_BYTES);
    }
    for (unsigned i = 0; i < REPORT_GUARD; ++i) {
        CHECK(report[i] == 0xdb && report[REPORT_BYTES - 1 - i] == 0xdb, "real copied raster guard %u", i);
    }
    memcpy(pixels, report + REPORT_GUARD, TEX_W*TEX_H*sizeof *pixels);
    return 0;
}

static int focused_mesh_argument_cases(const GfxBackend *b, uint8_t *guest, pool_t *pool, tex_t *target) {
    CHECK(vk_ctx()->has_mesh_shader && !vk_ctx()->mesh_fallback, "fixture needs native EXT mesh stages");
    const GfxShader *fs = gfx_shader_own(meshfb_probe_f_spv, sizeof meshfb_probe_f_spv / 4, RES_FS);
    const GfxShader *ms = gfx_shader_own(meshfb_probe_m_spv, sizeof meshfb_probe_m_spv / 4, RES_MS);
    const GfxShader *vs = gfx_shader_own(hdr_fullscreen_spv, sizeof hdr_fullscreen_spv / 4,
        "{\"key\":\"mesh-argument-vertex\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}");
    const GfxShader *cs_writer = gfx_shader_own(focused_argument_cs, sizeof focused_argument_cs / 4,
        "{\"key\":\"mesh-argument-conditional\",\"stage\":\"cs\",\"cbufs\":[],\"sbufs\":["
        "{\"binding\":1,\"cb_slot\":0,\"cb_offset\":196,\"flags\":1}],\"textures\":[],\"images\":[]}");
    const GfxShader *fs_writer = gfx_shader_own(focused_argument_fs, sizeof focused_argument_fs / 4,
        "{\"key\":\"mesh-argument-in-pass\",\"stage\":\"ps\",\"cbufs\":[],\"sbufs\":["
        "{\"binding\":1,\"cb_slot\":0,\"cb_offset\":324,\"flags\":1}],\"textures\":[],\"images\":[]}");
    CHECK(fs && ms && vs && cs_writer && fs_writer && gfx_shader_write_inventory_complete(cs_writer) &&
          gfx_shader_write_inventory_complete(fs_writer), "actual mesh, original conditional producer and in-pass writer");
    prog_t *mesh = make_prog(ms, NULL, fs);
    prog_t cull = {.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 1};
    prog_t overwrite = {.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 2};
    fake_stage(&cull.sd[0], GFX_STAGE_CS, 0);
    vk_exec_probe_shader(cull.sd[0].control, cs_writer);
    fake_stage(&overwrite.sd[0], GFX_STAGE_VS, 0);
    fake_stage(&overwrite.sd[1], NVN_STAGE_FS, 0);
    vk_exec_probe_shader(overwrite.sd[0].control, vs);
    vk_exec_probe_shader(overwrite.sd[1].control, fs_writer);

    pool_t inputs = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x300000,
        .game_mem = guest + 0x300000, .size = 0x100000};
    pool_t output = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x500000,
        .game_mem = guest + 0x500000, .size = 0x80000};
    CHECK(b->pool_init(&inputs) && b->pool_init(&output), "original argument and guarded draw readback pools");
    uint8_t *arguments = inputs.mem + 0x10000;
    const uintptr_t uniform = (uintptr_t)(pool->mem + 0x90000);
    const float tint[4] = {1, 1, 1, 1};
    const uint32_t geometry[4] = {6, 4, 0, 0};
    memcpy((void *)uniform, tint, sizeof tint);
    memcpy((void *)(uniform + 16), geometry, sizeof geometry);
    b->guest_written(uniform, 32);
    memset(arguments - ARGUMENT_GUARD, 0xb5, ARGUMENT_RECORDS * ARGUMENT_SLOT_BYTES + ARGUMENT_GUARD);
    for (unsigned i = 0; i < ARGUMENT_RECORDS; ++i) {
        const uint32_t seed[3] = {8, 0, 0};
        memcpy(arguments + i * ARGUMENT_SLOT_BYTES, seed, sizeof seed);
    }
    b->guest_written((uintptr_t)arguments - ARGUMENT_GUARD, ARGUMENT_RECORDS * ARGUMENT_SLOT_BYTES + ARGUMENT_GUARD);
    static uint32_t reference[TEX_W * TEX_H], actual[TEX_W * TEX_H];
    if (mesh_argument_picture(b, target, mesh, &cull, &overwrite, uniform, (uintptr_t)arguments, output.mem, ARG_WARM, actual) ||
        mesh_argument_picture(b, target, mesh, &cull, &overwrite, uniform, (uintptr_t)arguments, output.mem, ARG_DIRECT, reference) ||
        mesh_argument_picture(b, target, mesh, &cull, &overwrite, uniform, (uintptr_t)arguments, output.mem, ARG_INDIRECT, actual)) return 1;
    int worst;
    int difference = differing(reference, actual, &worst);
    unsigned occupancy[ARGUMENT_RECORDS] = {0};
    const uint32_t clear=reference[TEX_W-1];
    for (unsigned y=0; y<TEX_H; ++y)
        for (unsigned x=0; x<TEX_W / ARGUMENT_RECORDS * ARGUMENT_RECORDS; ++x)
            occupancy[x / (TEX_W / ARGUMENT_RECORDS)] += reference[y*TEX_W+x] != clear;
    printf("focused-mesh-argument: raster clear=%08x occupancy=%u,%u,%u diff=%d worst=%d\n",
           clear, occupancy[0], occupancy[1], occupancy[2], difference, worst);
    CHECK(clear == 0xff996633 && occupancy[0] > 500 && occupancy[1] > occupancy[0] && occupancy[2] > occupancy[1] &&
          !difference, "reference must be a real visible grid and indirect pixels must agree");
    for (unsigned i = 0; i < ARGUMENT_RECORDS; ++i) {
        const unsigned expected[] = {8, 12, 16};
        const uintptr_t address = (uintptr_t)arguments + i * ARGUMENT_SLOT_BYTES;
        b->guest_read(address - ARGUMENT_GUARD, ARGUMENT_SLOT_BYTES);
        const uint32_t *words = (const uint32_t *)address;
        CHECK(words[0] == expected[i] && !words[1] && !words[2], "native count %u and original Y/Z", i);
        for (unsigned j = 1; j <= ARGUMENT_GUARD; ++j)
            CHECK(((const uint8_t *)words)[-(int)j] == 0xb5 && ((const uint8_t *)words)[11 + j] == 0xb5,
                  "source argument guard %u/%u", i, j);
    }
    if (mesh_argument_picture(b, target, mesh, &cull, &overwrite, uniform, (uintptr_t)arguments, output.mem, ARG_CANCEL, actual)) return 1;
    CHECK(mesh_canceled_commands > 0 && !differing(reference, actual, &worst),
          "unhanded later native commands left the exact previous picture");
    b->pool_fini(&inputs);
    b->pool_fini(&output);
    printf("focused-mesh-argument: passed pixels=%u args=%u unhanded=%d\n", TEX_W * TEX_H,
           ARGUMENT_RECORDS, mesh_canceled_commands);
    return 0;
}
