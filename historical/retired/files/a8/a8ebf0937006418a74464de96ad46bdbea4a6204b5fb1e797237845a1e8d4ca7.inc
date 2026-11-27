#include "resource_core_registry.h"
#include "focused_result_triangle_spv.h"

enum { RESULT_BURST = 12416, RESULT_RECORDS = 4225, RESULT_W = 32, RESULT_H = 16 };
enum { RESULT_UPDATE = 0x42137103, RESULT_CUT = 0x2a735e18, RESULT_AFTER = 0x1a68fc27 };
typedef struct { uint64_t count, time; uint8_t guard[16]; } FocusedResultRecord;
typedef struct {
    FocusedResultRecord *records, *samples;
    volatile uint32_t *event;
    uint64_t descriptor_point, automatic_point, cut_point, scene, sample_time;
    uint32_t before_tail_writers, pending_before_tail;
    int active, cancel, observed, valid;
} FocusedResults;
static FocusedResults result_probe;

static unsigned result_memory_queries;

void focused_result_memory_query(void) { ++result_memory_queries; }

static int focused_result_store(uint64_t address, uint64_t mapping, uint32_t value) {
    extern int mem_cpu_result_write_hold(uint64_t, uint64_t, uint64_t, int);
    extern void mem_cpu_result_write_unlock_protection(int);
    const int held = mem_cpu_result_write_hold(address, sizeof value, mapping, 1);
    if (held == 1) {
        memcpy((void *)(uintptr_t)address, &value, sizeof value);
        mem_cpu_result_write_unlock_protection(1);
        mem_read_release();
    }
    return held;
}

static int focused_result_address_proof(uint8_t *guest) {
    extern int focused_result_prepare_freeze(uint64_t);
    const uint64_t region = (uint64_t)(uintptr_t)guest + (14u << 20);
    uint32_t *words = (void *)(uintptr_t)(region + 4096);
    memset(words, 0xd4, 4096);
    const uint64_t address = (uint64_t)(uintptr_t)words;
    const uint64_t original_mapping = mem_mapping_serial();
    unsigned queries = result_memory_queries;
    for (unsigned i = 0; i < 256; ++i) {
        CHECK(focused_result_store(address + i * sizeof *words, original_mapping, i + 1) == 1,
              "original result writes stay valid on the same mapped writable page");
        CHECK(words[i] == i + 1, "unchanged-page result reaches guest bytes");
    }
    CHECK(result_memory_queries - queries == 1 && words[256] == UINT32_C(0xd4d4d4d4),
          "256 result writes reuse one native writable run and keep its guard");
    CHECK(focused_result_prepare_freeze(region) && mem_frozen(region), "real region permission freeze");
    CHECK(focused_result_store(address, original_mapping, 1010) == 0 && words[0] == 1,
          "old writable proof cannot bypass real guest read-only protection");
    mem_thaw(region, 2u << 20);
    CHECK(focused_result_store(address, original_mapping, 2020) == 1 && words[0] == 2020 &&
          result_memory_queries - queries == 2, "thaw obtains a new native proof");

    uint64_t heap = 0;
    CHECK(mem_set_heap_size(14u << 20, &heap) == 0 && mem_set_heap_size(16u << 20, &heap) == 0 &&
          heap == (uint64_t)(uintptr_t)guest, "real decommit and remap at the same guest address");
    words[0] = 3030;
    CHECK(focused_result_store(address, original_mapping, 4040) == -1 && words[0] == 3030,
          "old cut cannot write the remapped allocation");
    CHECK(focused_result_store(address, mem_mapping_serial(), 5050) == 1 && words[0] == 5050 &&
          result_memory_queries - queries == 3, "current mapping obtains its own writable proof");
    printf("result-prefix-fixture: writable unchanged=256 repeated_queries=1 thaw_queries=1 remap_queries=1 stale_rejected=1\n");
    return 0;
}

int focused_result_cut(uint32_t value) {
    if (!result_probe.active) return 0;
    if (value == RESULT_CUT) return 1;
    return value == RESULT_UPDATE ? 2 : 0;
}

int focused_result_abandon_tail(void) { return result_probe.active && result_probe.cancel; }

void focused_result_descriptor_cut(uint64_t scene, uint64_t point) {
    FocusedResults *probe = &result_probe;
    RcRegistryStats stats = rc_registry_stats(rc_registry_runtime());
    const int untouched = probe->samples->count == UINT64_C(0xd4d4d4d4d4d4d4d4) &&
                          probe->samples->time == UINT64_C(0xd4d4d4d4d4d4d4d4) && *probe->event == 10;
    if (untouched && stats.writer_pending >= 3) probe->descriptor_point = point;
    printf("result-prefix-fixture: descriptor-cut scene=%llu point=%llu untouched=%d pending=%u\n",
           (unsigned long long)scene, (unsigned long long)point, untouched, stats.writer_pending);
}

void focused_result_observe(uint64_t scene, uint64_t automatic, uint64_t cut) {
    FocusedResults *probe = &result_probe;
    RcRegistryStats stats = rc_registry_stats(rc_registry_runtime());
    probe->scene = scene;
    probe->automatic_point = automatic;
    probe->cut_point = cut;
    probe->before_tail_writers = stats.writers;
    probe->pending_before_tail = stats.writer_pending;
    probe->observed = 1;
    probe->sample_time = probe->samples->time;
    probe->valid = probe->samples->count == RESULT_W * RESULT_H && probe->samples->time != UINT64_C(0xd4d4d4d4d4d4d4d4) &&
                   *probe->event == 25;
    for (unsigned i = 0; i < RESULT_RECORDS; ++i) {
        const FocusedResultRecord *record = &probe->records[i];
        if (record->count || !record->time || record->time == UINT64_C(0xd4d4d4d4d4d4d4d4)) probe->valid = 0;
        for (unsigned j = 0; j < sizeof record->guard; ++j)
            if (record->guard[j] != 0xd4) probe->valid = 0;
    }
    printf("result-prefix-fixture: guest-cut scene=%llu automatic=%llu point=%llu count=%llu event=%u valid=%d pending=%u active=%u\n",
           (unsigned long long)scene, (unsigned long long)automatic, (unsigned long long)cut,
           (unsigned long long)probe->samples->count, *probe->event, probe->valid, stats.writer_pending, stats.writers);
}

static prog_t *focused_result_program(void) {
    static prog_t program;
    static uint8_t ctl[2][0x880], code[2][0x80];
    const GfxShader *stages[] = {
        gfx_shader_own(focused_result_vs_spv, sizeof focused_result_vs_spv / sizeof(uint32_t),
            "{\"key\":\"focused-result-vs\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}"),
        gfx_shader_own(focused_result_fs_spv, sizeof focused_result_fs_spv / sizeof(uint32_t),
            "{\"key\":\"focused-result-fs\",\"stage\":\"ps\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}")};
    if (!stages[0] || !stages[1]) return NULL;
    program = (prog_t){.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 2};
    for (uint32_t stage = 0; stage < 2; ++stage) {
        const uint32_t len = sizeof code[stage];
        memcpy(ctl[stage] + 0x704, &len, sizeof len);
        memcpy(ctl[stage] + 0x714, &stage, sizeof stage);
        program.sd[stage] = (NVNshaderData){.data = (uintptr_t)code[stage], .control = ctl[stage]};
        extern void vk_exec_probe_shader(const uint8_t *, const GfxShader *);
        vk_exec_probe_shader(ctl[stage], stages[stage]);
    }
    return &program;
}

static uint8_t *focused_result_fill(uint8_t *op, uint64_t at, uint32_t value) {
    const p_clear_buf payload = {at, 4, value, 0};
    return put(op, OP_CLEAR_BUF, &payload, sizeof payload);
}

static int focused_result_probe(const GfxBackend *b, uint8_t *guest, int cancel) {
    CHECK(focused_result_address_proof(guest) == 0, "writable result proof follows protection and mapping");
    pool_t cpu = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x800000,
                  .game_mem = guest + 0x800000, .size = 0x100000};
    pool_t device = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0xA00000,
                     .game_mem = guest + 0xA00000, .size = 0x100000};
    CHECK(b->pool_init(&cpu) && b->pool_init(&device), "real counter/readback and mirrored original pools");
    const uint64_t work = (uintptr_t)device.mem + 0x80000, output = (uintptr_t)cpu.mem + 0x40000;
    memset((void *)(uintptr_t)work, 0xd4, 32);
    b->guest_written(work, 32);
    CHECK(vk_mem_mirror_probe(work), "real mirrored UpdateUniformBuffer carrier");
    FocusedResultRecord *records = (void *)(cpu.mem + 0x10000);
    FocusedResultRecord *samples = (void *)(cpu.mem + 0x5000);
    volatile uint32_t *event = (void *)(cpu.mem + 0x5400);
    memset(records, 0xd4, RESULT_RECORDS * sizeof *records);
    memset(samples, 0xd4, sizeof *samples);
    *event = 10;
    tex_t color;
    init_tex(&color, &device, 0, NVN_FORMAT_RGBA8);
    color.d.width = RESULT_W;
    color.d.height = RESULT_H;
    nvn_tex_layout(&color.d, &color.L);
    prog_t *program = focused_result_program();
    CHECK(program, "authored depth-disabled fullscreen draw for real samples-passed query");
    uint8_t *stream = calloc(RESULT_BURST + 256, 64);
    CHECK(stream, "allocate mixed original operations");
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    const p_set_rt target = {.n = 1, .color = {&color}};
    const p_scissor rect = {0, 0, RESULT_W, RESULT_H};
    const p_clear_color clear = {0, 15, {0.0f, 0.0f, 0.0f, 1.0f}};
    p_viewports viewport = {.n = 1};
    viewport.v[0][2] = RESULT_W, viewport.v[0][3] = RESULT_H, viewport.v[0][5] = 1;
    const p_bind_program bind = {program, 3};
    const p_reset_counter reset = {NVN_COUNTER_TYPE_SAMPLES_PASSED};
    const p_report_counter report = {NVN_COUNTER_TYPE_SAMPLES_PASSED, (uintptr_t)samples};
    const p_draw draw = {NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3, 0, 0};
    end = put(end, OP_SET_RT, &target, sizeof target);
    end = put(end, OP_SCISSOR, &rect, sizeof rect);
    end = put(end, OP_VIEWPORTS, &viewport, sizeof viewport);
    end = put(end, OP_CLEAR_COLOR, &clear, sizeof clear);
    end = put(end, OP_BIND_PROGRAM, &bind, sizeof bind);
    end = put(end, OP_RESET_COUNTER, &reset, sizeof reset);
    end = put(end, OP_DRAW, &draw, sizeof draw);
    end = put(end, OP_REPORT_COUNTER, &report, sizeof report);
    const p_signal_event write_event = {event, NVN_EVENT_SIGNAL_MODE_WRITE, 21};
    const p_signal_event add_event = {event, NVN_EVENT_SIGNAL_MODE_ADD, 4};
    end = put(end, OP_SIGNAL_EVENT, &write_event, sizeof write_event);
    end = put(end, OP_SIGNAL_EVENT, &add_event, sizeof add_event);
    const struct {uint64_t dst, size; uint32_t payload;} update = {work, 4, RESULT_UPDATE};
    end = put(end, OP_UPDATE_UB, &update, offsetof(p_update_ub, data) + 4);
    end = focused_result_fill(end, work + 4, RESULT_UPDATE);
    for (unsigned i = 0; i < RESULT_BURST; i++) {
        const p_report_counter stamp = {NVN_COUNTER_TYPE_TIMESTAMP, (uintptr_t)&records[i % RESULT_RECORDS]};
        end = put(end, OP_REPORT_COUNTER, &stamp, sizeof stamp);
    }
    end = focused_result_fill(end, work + 4, RESULT_CUT);
    const p_report_counter next = {NVN_COUNTER_TYPE_TIMESTAMP, (uintptr_t)samples};
    end = put(end, OP_REPORT_COUNTER, &next, sizeof next);
    const p_signal_event late_event = {event, NVN_EVENT_SIGNAL_MODE_ADD, 7};
    end = put(end, OP_SIGNAL_EVENT, &late_event, sizeof late_event);
    end = focused_result_fill(end, work + 4, RESULT_AFTER);
    put(end, OP_END, NULL, 0);

    const RcRegistryStats before = rc_registry_stats(rc_registry_runtime());
    result_probe = (FocusedResults){.records = records, .samples = samples, .event = event, .active = 1, .cancel = cancel};
    uint64_t handle = (uintptr_t)stream;
    const uint64_t fence = b->submit(&handle, 1);
    CHECK(fence && b->fence_wait(fence, UINT64_C(10000000000)), "actual mixed producer submission retired");
    result_probe.active = 0;
    free(stream);
    CHECK(result_probe.scene == fence && result_probe.descriptor_point > 0 &&
          result_probe.descriptor_point < result_probe.automatic_point && result_probe.cut_point > result_probe.automatic_point &&
          result_probe.observed && result_probe.valid && result_probe.pending_before_tail < 16,
          "guest bytes written before final-scene completion, actual query and all guards");
    CHECK(samples->count == (cancel ? RESULT_W * RESULT_H : 0) && *event == (cancel ? 25u : 32u) &&
          (cancel ? samples->time == result_probe.sample_time : samples->time >= result_probe.sample_time),
          "known unhanded result preserves earlier bytes, handed successor replaces same address");
    const RcRegistryStats after = rc_registry_stats(rc_registry_runtime());
    CHECK(!after.fail_closed && after.writer_refusals == before.writer_refusals, "actual mixed writer burst did not exhaust registry");
    _Alignas(8) uint8_t read_ops[128];
    end = put(read_ops, OP_BEGIN, NULL, 0);
    const p_copy_b2b copy = {work, output, 32};
    end = put(end, OP_COPY_B2B, &copy, sizeof copy);
    CHECK(xf_submit(b, read_ops, end), "actual native mirror data copied out");
    const uint32_t *data = (const void *)(uintptr_t)output;
    CHECK(data[0] == RESULT_UPDATE && data[1] == (cancel ? RESULT_CUT : RESULT_AFTER),
          "UpdateUB and following true mirror write retain exact bytes");
    for (unsigned i = 2; i < 8; ++i) CHECK(data[i] == 0xd4d4d4d4, "untouched GPU mirror word %u", i);
    printf("result-prefix-fixture: passed mode=%s scene=%llu automatic=%llu cut=%llu original_reports=%u distinct=%u guard_bytes=%u\n",
           cancel ? "canceled" : "continued", (unsigned long long)fence, (unsigned long long)result_probe.automatic_point,
           (unsigned long long)result_probe.cut_point, RESULT_BURST + 2, RESULT_RECORDS, RESULT_RECORDS * 16 + 24);
    b->texture_release(&color);
    b->pool_fini(&device);
    b->pool_fini(&cpu);
    return 0;
}
