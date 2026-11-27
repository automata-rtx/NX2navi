#include "focused_regular_spv.h"
#include "vk_regular_buffer.h"

enum { REG_W = 32, REG_H = 16, REG_PITCH = (REG_W + 8) * 4, REG_GUARD = 32,
       REG_REPORT = REG_PITCH * REG_H + 2 * REG_GUARD, REG_UBO = 960, REG_INDEX = 36 };
enum { REG_SOURCE_INDEX = 0x20000, REG_SOURCE_UBO = 0x30000, REG_SOURCE_FS = 0x40000,
       REG_SOURCE_VS = 0x50000, REG_EFFECT_WRITE = 0x60000 };
enum { REG_SOURCE_VERTEX = REG_SOURCE_INDEX + 0x100 };
enum { REG_BLACK = 0xff000000u, REG_MAGENTA = 0xffff00ffu, REG_GREEN = 0xff00ff00u };

typedef struct {
    prog_t program;
    uint8_t ctl[2][0x880], code[2][0x80];
} FocusedRegularProgram;

typedef struct {
    const GfxBackend *backend;
    uint8_t *raw, *effect;
    uint64_t scene;
    unsigned canceled, recorded, armed, mutated, part_has_commands, mirror;
    VkBuffer vertex_buffer, guest_buffer;
} FocusedRegularState;
static FocusedRegularState reg_probe;
void vk_exec_probe_shader(const uint8_t *control, const GfxShader *shader);
unsigned focused_regular_arena_reclaim(void);

void focused_regular_queue_part(uint64_t fence, int contains_commands) {
    reg_probe.scene = fence;
    reg_probe.part_has_commands = contains_commands;
}

int focused_regular_finish_recording(int commands) {
    if (!commands || !reg_probe.canceled) return commands;
    reg_probe.recorded = (unsigned)commands;
    return 0;
}

static void regular_words(uint8_t *raw, int right) {
    for (unsigned i = 0; i < REG_INDEX; ++i)
        raw[REG_SOURCE_INDEX + i] = (uint8_t)(i % 6 + (right ? 6 : 0));
    const uint32_t front = !right, tail = right;
    memcpy(raw + REG_SOURCE_UBO, &front, sizeof front);
    memcpy(raw + REG_SOURCE_UBO + REG_UBO - sizeof tail, &tail, sizeof tail);
}

void focused_regular_after_capture(const VkRegularBufferRead *read, const uint16_t *payload, int captured) {
    if (!reg_probe.armed || !captured || read->role != REGULAR_BUFFER_INDEX || read->address !=
        (uintptr_t)(reg_probe.raw + REG_SOURCE_INDEX) || read->bytes != REG_INDEX) return;
    for (unsigned i = 0; i < REG_INDEX; ++i)
        if (payload[i] != i % 6) rt_fatal("original raw U8 capture did not keep the independent left geometry");
    reg_probe.armed = 0;
    ++reg_probe.mutated;
    mem_thaw((uintptr_t)reg_probe.raw, 0x100000);
    regular_words(reg_probe.raw, 1);
    reg_probe.backend->guest_written((uintptr_t)(reg_probe.raw + REG_SOURCE_INDEX), REG_INDEX);
    reg_probe.backend->guest_written((uintptr_t)(reg_probe.raw + REG_SOURCE_UBO), REG_UBO);
    printf("focused-regular: post-capture mutation scene=%llu ordinal=%llu index=%#llx original-bytes=%llu ubo-bytes=%u\n",
           (unsigned long long)read->position.scene, (unsigned long long)read->position.ordinal,
           (unsigned long long)read->address, (unsigned long long)read->bytes, REG_UBO);
}

void focused_regular_bound(uint64_t scene, unsigned role, unsigned set, unsigned binding,
                          VkDescriptorBufferInfo info) {
    if (!reg_probe.backend) return;
    printf("focused-regular: packed scene=%llu role=%u set=%u binding=%u buffer=%p offset=%llu range=%llu\n",
           (unsigned long long)scene, role, set, binding, (void *)info.buffer,
           (unsigned long long)info.offset, (unsigned long long)info.range);
}

void focused_regular_index_bound(uint64_t scene, VkBuffer buffer, VkDeviceSize off, VkIndexType type) {
    if (!reg_probe.backend) return;
    printf("focused-regular: index-bind scene=%llu buffer=%p offset=%llu index_type=%u\n",
           (unsigned long long)scene, (void *)buffer, (unsigned long long)off, (unsigned)type);
}

static int focused_regular_programs(FocusedRegularProgram programs[3]) {
    const GfxShader *vs = gfx_shader_own(focused_regular_vertex_spv,
        sizeof focused_regular_vertex_spv / sizeof(uint32_t),
        "{\"key\":\"focused-regular-vs\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}");
    const GfxShader *vertex_input = gfx_shader_own(focused_regular_vertex_input_spv,
        sizeof focused_regular_vertex_input_spv / sizeof(uint32_t),
        "{\"key\":\"focused-regular-vs-input\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}");
    const GfxShader *effect = gfx_shader_own(focused_regular_vertex_effect_spv,
        sizeof focused_regular_vertex_effect_spv / sizeof(uint32_t),
        "{\"key\":\"focused-regular-vs-effect\",\"stage\":\"vs\",\"cbufs\":[],\"textures\":[],\"images\":[],"
        "\"sbufs\":[{\"binding\":2,\"cb_slot\":0,\"cb_offset\":68,\"flags\":0},"
        "{\"binding\":3,\"cb_slot\":0,\"cb_offset\":72,\"flags\":1}]}");
    const GfxShader *fs = gfx_shader_own(focused_regular_fragment_spv,
        sizeof focused_regular_fragment_spv / sizeof(uint32_t),
        "{\"key\":\"focused-regular-fs\",\"stage\":\"ps\",\"cbufs\":[{\"binding\":1,\"slot\":3},{\"binding\":4,\"slot\":3}],"
        "\"sbufs\":[{\"binding\":2,\"cb_slot\":4,\"cb_offset\":2,\"flags\":0}],\"textures\":[],\"images\":[]}");
    CHECK(vs && vertex_input && effect && fs && gfx_shader_write_inventory_complete(effect),
          "original authored readonly and exact-effect shader inventory");
    const GfxShader *vertex[] = {vs, effect, vertex_input};
    for (unsigned mode = 0; mode < 3; ++mode) {
        FocusedRegularProgram *p = &programs[mode];
        p->program = (prog_t){.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 2};
        for (uint32_t stage = 0; stage < 2; ++stage) {
            const uint32_t n = sizeof p->code[stage];
            memcpy(p->ctl[stage] + 0x704, &n, sizeof n);
            memcpy(p->ctl[stage] + 0x714, &stage, sizeof stage);
            p->program.sd[stage] = (NVNshaderData){.data = (uintptr_t)p->code[stage], .control = p->ctl[stage]};
            vk_exec_probe_shader(p->ctl[stage], stage ? fs : vertex[mode]);
        }
    }
    return 0;
}

typedef struct {
    const char *phase;
    const prog_t *program;
    const tex_t *target;
    uint8_t *report;
    uint64_t uniform, indices, second_indices, selector;
    uint32_t left_color;
    uint32_t color;
    int right, itype, count, cancel, effect, overlapping_write;
} FocusedRegularDraw;

static uint8_t *regular_stream(uint8_t *next, const FocusedRegularDraw *test) {
    const p_set_rt attachments = {.n = 1, .color = {test->target}};
    next = put(next, OP_SET_RT, &attachments, sizeof attachments);
    const p_scissor region = {0, 0, REG_W, REG_H};
    next = put(next, OP_SCISSOR, &region, sizeof region);
    const p_clear_color clear = {0, 15, {0, 0, 0, 1}};
    next = put(next, OP_CLEAR_COLOR, &clear, sizeof clear);
    p_viewports viewport = {.n = 1};
    viewport.v[0][2] = REG_W;
    viewport.v[0][3] = REG_H;
    viewport.v[0][5] = 1;
    next = put(next, OP_VIEWPORTS, &viewport, sizeof viewport);
    const p_bind_program program = {test->program, 3};
    next = put(next, OP_BIND_PROGRAM, &program, sizeof program);
    const p_bind_buf constants = {NVN_STAGE_FS, 0, test->uniform, REG_UBO};
    next = put(next, OP_BIND_UBO, &constants, sizeof constants);
    const p_bind_buf storage = {NVN_STAGE_FS, 0, (uintptr_t)(reg_probe.raw + REG_SOURCE_FS), 16};
    next = put(next, OP_BIND_SSBO, &storage, sizeof storage);
    const p_bind_buf selector = {NVN_STAGE_FS, 1, test->selector, 16};
    next = put(next, OP_BIND_UBO, &selector, sizeof selector);
    if (reg_probe.mirror) {
        p_bind_vattr attrib = {.n = 1};
        const va_st position = {NVN_FORMAT_RGBA32F, 0, 0};
        memcpy(&attrib.st[0], &position, sizeof position);
        next = put(next, OP_BIND_VATTR, &attrib, sizeof attrib);
        p_bind_vstream streams = {.n = 1, .st = {{.stride = 4 * sizeof(float)}}};
        next = put(next, OP_BIND_VSTREAM, &streams, sizeof streams);
        const p_bind_vbuf vertices = {.n = 1, .r = {{
            .address = (uintptr_t)(reg_probe.raw + REG_SOURCE_VERTEX), .size = 12 * 4 * sizeof(float)}}};
        next = put(next, OP_BIND_VBUF, &vertices, sizeof vertices);
    }
    if (test->overlapping_write) {
        const p_clear_buf fill = {test->indices, REG_INDEX, UINT32_C(0x06060606), 0};
        next = put(next, OP_CLEAR_BUF, &fill, sizeof fill);
    }
    if (test->effect) {
        const p_bind_buf vs = {GFX_STAGE_VS, 0, (uintptr_t)(reg_probe.raw + REG_SOURCE_VS), 16};
        const p_bind_buf output = {GFX_STAGE_VS, 1, (uintptr_t)reg_probe.effect, 48};
        next = put(next, OP_BIND_SSBO, &vs, sizeof vs);
        next = put(next, OP_BIND_SSBO, &output, sizeof output);
    }
    const p_draw_idx draw = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .itype = test->itype,
                             .count = test->count, .ibuf = test->indices};
    next = put(next, OP_DRAW_IDX, &draw, sizeof draw);
    if (test->second_indices) {
        p_draw_idx second = draw;
        second.itype = NVN_INDEX_TYPE_UNSIGNED_INT;
        second.ibuf = test->second_indices;
        next = put(next, OP_DRAW_IDX, &second, sizeof second);
    }
    const int64_t stride = REG_PITCH;
    next = put(next, OP_COPY_STRIDE, &stride, sizeof stride);
    const p_copy_b2t transfer = {.src = (uintptr_t)(test->report + REG_GUARD), .tex = test->target,
                                .r = {0, 0, 0, REG_W, REG_H, 1}};
    return put(next, OP_COPY_T2B, &transfer, sizeof transfer);
}

static int regular_oracle(const FocusedRegularDraw *test) {
    const uint8_t *report = test->report;
    for (unsigned y = 0; y < REG_H; ++y) {
        for (unsigned x = 0; x < REG_W; ++x) {
            uint32_t actual;
            memcpy(&actual, report + REG_GUARD + y * REG_PITCH + 4 * x, sizeof actual);
            const uint32_t wanted = test->cancel ? UINT32_C(0xacacacac) :
                (x >= REG_W / 2 ? test->color : test->left_color);
            CHECK(actual == wanted, "%s pixel %u,%u got=%#x expected=%#x", test->phase, x, y, actual, wanted);
        }
        for (unsigned i = 4 * REG_W; i < REG_PITCH; ++i)
            CHECK(report[REG_GUARD + y * REG_PITCH + i] == 0xac, "%s row %u padding %u", test->phase, y, i);
    }
    for (unsigned i = 0; i < REG_GUARD; ++i)
        CHECK(report[i] == 0xac && report[REG_REPORT - 1 - i] == 0xac,
              "%s report boundary guard %u", test->phase, i);
    return 0;
}

static int regular_draw(const GfxBackend *b, const FocusedRegularDraw *test) {
    memset(test->report, 0xac, REG_REPORT);
    b->guest_written((uintptr_t)test->report, REG_REPORT);
    uint32_t *effect = (uint32_t *)reg_probe.effect;
    if (test->effect) {
        memset(effect - 2, 0x96, 16 * sizeof *effect);
        b->guest_written((uintptr_t)(effect - 2), 16 * sizeof *effect);
    }
    _Alignas(8) uint8_t stream[8192];
    uint8_t *end = regular_stream(put(stream, OP_BEGIN, NULL, 0), test);
    end = put(end, OP_END, NULL, 0);
    CHECK(end <= stream + sizeof stream, "focused regular op stream size");
    reg_probe.canceled = test->cancel;
    reg_probe.recorded = 0;
    const uint64_t handle = (uintptr_t)stream;
    const uint64_t scene = b->submit(&handle, 1);
    CHECK(scene && b->fence_wait(scene, UINT64_C(5000000000)) && scene == reg_probe.scene &&
          reg_probe.part_has_commands == !test->cancel && !!reg_probe.recorded == test->cancel,
          "%s actual last-part queue disposition", test->phase);
    reg_probe.canceled = 0;
    b->guest_read((uintptr_t)test->report, REG_REPORT);
    if (regular_oracle(test)) return 1;
    if (test->effect) {
        b->guest_read((uintptr_t)(effect - 2), 16 * sizeof *effect);
        for (int i = -2; i < 14; ++i) {
            const int written = i >= test->right * 6 && i < (test->right + 1) * 6;
            CHECK(effect[i] == (written ? (uint32_t)i + 37 : UINT32_C(0x96969696)),
                  "%s exact reflected SSBO written word or guard index=%d got=%#x",
                  test->phase, i, effect[i]);
        }
    }
    printf("focused-regular: %s scene=%llu pixels=%u guards=%u effect-guards=%u geometry=%s last-part=%u\n",
           test->phase, (unsigned long long)scene, REG_W * REG_H,
           2 * REG_GUARD + REG_H * (REG_PITCH - REG_W * 4), test->effect ? 40 : 0,
           test->right ? "right" : "left", reg_probe.part_has_commands);
    return 0;
}

static void regular_import_observation(const char *which, uint64_t addr, uint64_t size) {
    VkMemSpan span;
    if (!vk_mem_lookup(addr, size, &span)) rt_fatal("focused regular source is not actually backed");
    printf("focused-regular: import name=%s address=%#llx bytes=%llu buffer=%p offset=%llu raw=%d\n", which,
           (unsigned long long)addr, (unsigned long long)size, (void *)span.buffer, (unsigned long long)span.offset,
           vk_regular_cpu_origin(addr, size, &span));
}

static void regular_uniform(uint64_t address, uint32_t front, uint32_t tail) {
    uint8_t *to = (uint8_t *)(uintptr_t)address;
    memset(to, 0, REG_UBO);
    memcpy(to, &front, sizeof front);
    memcpy(to + REG_UBO - sizeof tail, &tail, sizeof tail);
}

static int focused_regular_wait_frozen(uint64_t address) {
    const uint64_t region = address & ~((UINT64_C(1) << 21) - 1);
    for (unsigned i = 0; i < 150 && !mem_freeze(region); ++i) plat_sleep_ms(50);
    return mem_frozen_stable(region);
}

static uint64_t focused_selector_addr, focused_selector_next;
static unsigned focused_selector_armed, focused_selector_changed, focused_equal_packets;

void focused_resolved_pointer_observed(uint64_t address, uint64_t offset, uint64_t value) {
    if (!focused_selector_armed || address + offset != focused_selector_addr) return;
    focused_selector_armed = 0;
    focused_selector_changed++;
    memcpy((void *)(uintptr_t)focused_selector_addr, &focused_selector_next, sizeof focused_selector_next);
    reg_probe.backend->guest_written(focused_selector_addr, sizeof focused_selector_next);
    printf("resolved-fixture: selector mutation address=%#llx before=%#llx after=%#llx\n",
        (unsigned long long)focused_selector_addr, (unsigned long long)value, (unsigned long long)focused_selector_next);
}

void focused_resolved_equal_packet(uint64_t scene, uint64_t part) {
    if (!reg_probe.backend) return;
    focused_equal_packets++;
    printf("resolved-fixture: equal-set scene=%llu part=%llu\n",
        (unsigned long long)scene, (unsigned long long)part);
}

static int focused_resolved_packet(const GfxBackend *b, FocusedRegularDraw *test, uint8_t *raw) {
    const float vertices[][4] = {
        {-1,-1,0,1}, {0,-1,0,1}, {-1,1,0,1}, {-1,1,0,1}, {0,-1,0,1}, {0,1,0,1},
        {0,-1,0,1}, {1,-1,0,1}, {0,1,0,1}, {0,1,0,1}, {1,-1,0,1}, {1,1,0,1},
    };
    memcpy(raw + REG_SOURCE_VERTEX, vertices, sizeof vertices);
    const uint64_t first = (uintptr_t)(raw + REG_SOURCE_FS);
    const uint64_t second = (uintptr_t)(raw + REG_SOURCE_FS + 0x800);
    const uint32_t red_only[] = {0, 0, 0, 0};
    memcpy((void *)(uintptr_t)second, red_only, sizeof red_only);
    focused_selector_addr = (uintptr_t)(raw + 0x71008);
    focused_selector_next = second;
    memcpy((void *)(uintptr_t)focused_selector_addr, &first, sizeof first);
    b->guest_written((uintptr_t)raw, 0x80000);

    test->itype = NVN_INDEX_TYPE_UNSIGNED_SHORT;
    test->indices = (uintptr_t)(raw + REG_SOURCE_INDEX + 0x1000);
    test->count = 6;
    test->second_indices = (uintptr_t)(raw + REG_SOURCE_INDEX + 0x2000);
    test->selector = focused_selector_addr - 8;
    test->phase = "same-set-native-u16-u32";
    test->right = 1;
    test->left_color = test->color = REG_MAGENTA;
    if (regular_draw(b, test)) return 1;
    CHECK(focused_equal_packets > 0, "actual equal graphics descriptor state reused");

    test->phase = "original-pointer-cut-u16-u32";
    focused_selector_armed = 1;
    test->left_color = UINT32_C(0xff0000ff);
    if (regular_draw(b, test)) return 1;
    CHECK(!focused_selector_armed && focused_selector_changed == 1, "original selector changes once between memo and resolve");

    test->phase = "known-unhanded-native-input";
    test->cancel = 1;
    if (regular_draw(b, test)) return 1;
    printf("resolved-fixture: passed pixels=%u guards=%u equal_sets=%u original_selector_changes=%u\n",
        3 * REG_W * REG_H, 3 * (2 * REG_GUARD + REG_H * (REG_PITCH - REG_W * 4)), focused_equal_packets, focused_selector_changed);
    return 0;
}



static int focused_regular_probe(const GfxBackend *b, uint8_t *guest, const char *mode) {
    (void)mode;
    reg_probe.mirror = 1;
    FocusedRegularProgram programs[3] = {0};
    if (focused_regular_programs(programs)) return 1;
    pool_t input = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x800000,
        .game_mem = guest + 0x800000, .size = 0x100000};
    pool_t output = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0xa00000,
        .game_mem = guest + 0xa00000, .size = 0x100000};
    CHECK(b->pool_init(&input) && b->pool_init(&output), "actual CPU imports for draw inputs and reports");
    reg_probe.backend = b;
    uint8_t *raw = reg_probe.raw = input.mem;
    reg_probe.effect = output.mem + REG_EFFECT_WRITE;
    tex_t target;
    init_tex(&target, &output, 0, NVN_FORMAT_RGBA8);
    target.serial = nvn_new_serial();
    target.d.width = REG_W;
    target.d.height = REG_H;
    nvn_tex_layout(&target.d, &target.L);

    uint32_t *read_only = (uint32_t *)(raw + REG_SOURCE_FS);
    memset(raw, 0, 0x80000);
    read_only[0] = 1;
    regular_words(raw, 0);
    const uint16_t u16[6] = {6, 7, 8, 9, 10, 11};
    const uint32_t u32[6] = {0, 1, 2, 3, 4, 5};
    memcpy(raw + REG_SOURCE_INDEX + 0x1000, u16, sizeof u16);
    memcpy(raw + REG_SOURCE_INDEX + 0x2000, u32, sizeof u32);
    regular_uniform((uintptr_t)(raw + REG_SOURCE_UBO + 0x1000 + 4), 1, 0);
    b->guest_written((uintptr_t)raw, 0x80000);
    FocusedRegularDraw test = {.phase = "first-snapshot", .program = &programs[0].program,
        .target = &target, .report = output.mem + 0x80000, .uniform = (uintptr_t)(raw + REG_SOURCE_UBO),
        .indices = (uintptr_t)(raw + REG_SOURCE_INDEX), .color = REG_MAGENTA,
        .itype = NVN_INDEX_TYPE_UNSIGNED_BYTE, .count = REG_INDEX};
    test.program = &programs[2].program;
    return focused_resolved_packet(b, &test, raw);
}
