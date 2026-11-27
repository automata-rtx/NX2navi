enum { EFFECT_DRAW_COUNT = 12, EFFECT_RAW_BASE = 1, EFFECT_RAW_MUTATED = 4, EFFECT_BASE_INSTANCE = 2,
       EFFECT_VERTEX_STAGE = 0 };

static struct {
    const GfxBackend *backend;
    const prog_t *program;
    uint32_t *source;
    uint8_t *reports, *outputs;
} focused_effect_table;

static int focused_effect_active(const prog_t *program) {
    return focused_effect_table.program && focused_effect_table.program == program;
}

int focused_effect_commands(const prog_t *program, uint8_t *report, uint8_t **next) {
    if (!focused_effect_active(program)) return 0;
    const ptrdiff_t draw = (report - focused_effect_table.reports) / SP_BYTES;
    if (draw < 0 || draw > EFFECT_DRAW_COUNT) rt_fatal("effect input fixture report left its guarded allocation");
    const p_bind_buf ssbo[] = {
        {EFFECT_VERTEX_STAGE, 0, (uintptr_t)focused_effect_table.source, 16},
        {EFFECT_VERTEX_STAGE, 1, (uintptr_t)(focused_effect_table.outputs + draw * 256 + 32), 48},
    };
    for (unsigned i = 0; i < 2; ++i) *next = put(*next, OP_BIND_SSBO, &ssbo[i], sizeof ssbo[i]);
    return EFFECT_BASE_INSTANCE;
}

void focused_texture_effect_mutate(void) {
    if (!focused_effect_table.program || !focused_effect_table.source) return;
    mem_thaw((uintptr_t)focused_effect_table.source, 4);
    focused_effect_table.source[0] = EFFECT_RAW_MUTATED;
    focused_effect_table.backend->guest_written((uintptr_t)focused_effect_table.source, 4);
}

static int focused_effect_output(const GfxBackend *b, uint8_t *output, unsigned base, int untouched) {
    b->guest_read((uintptr_t)output, 256);
    for (unsigned off = 0; off < 256; ++off) {
        uint8_t expected = 0xd4;
        if (!untouched && off >= 32 + base * 4 && off < 32 + (base + 3) * 4)
            expected = (off % 4) ? 0 : 37 + (off - 32 - base * 4) / 4;
        CHECK(output[off] == expected, "actual captured C0/SSBO writer byte %u got %02x expected %02x", off,
              output[off], expected);
    }
    return 0;
}

static int focused_texture_effect_inputs(const GfxBackend *b, uint8_t *guest, pool_t *memory, dpool_t *table,
        dpool_t *sampler, const prog_t *program, const tex_t *sources, const tex_t *target, const uint32_t *colors) {
    uint8_t *raw = guest + 0x600000;
    pool_t input = {.magic = NVN_POOL_MAGIC, .flags = memory->flags, .mem = raw, .game_mem = raw, .size = 0x200000};
    CHECK(b->pool_init(&input), "real CPU-visible readonly SSBO imported pool");
    const uint64_t address = (uintptr_t)raw;
    uint32_t *source = (uint32_t *)(raw + 0x400);
    source[0] = EFFECT_RAW_BASE;
    b->guest_written((uintptr_t)source, 16);
    for (int attempt = 0; attempt < 150 && !mem_freeze(address); ++attempt) plat_sleep_ms(50);
    CHECK(mem_frozen_stable(address), "authentic original readonly input hold");
    uint8_t *reports = memory->mem + 0x180000;
    uint8_t *outputs = memory->mem + 0x191000;
    memset(outputs, 0xd4, (EFFECT_DRAW_COUNT + 1) * 256);
    b->guest_written((uintptr_t)outputs, (EFFECT_DRAW_COUNT + 1) * 256);
    focused_effect_table = (typeof(focused_effect_table)){b, program, source, reports, outputs};
    focused_texture_cells(table, sources, sources + 1);
    sampler_report_seed(b, reports);
    SamplerRecording warm = {0};
    uint64_t handle = focused_texture_record(&warm, sampler, program, table, target, reports);
    uint64_t fence = handle ? b->submit(&handle, 1) : 0;
    CHECK(fence && b->fence_wait(fence, UINT64_C(5000000000)), "actual effect/input warm submission settled");
    sampler_record_finish(&warm);
    CHECK(!focused_effect_output(b, outputs, EFFECT_RAW_BASE + EFFECT_BASE_INSTANCE, 0), "independently guarded warm C0/SSBO proof");

    SamplerRecording command = {0};
    CHECK(!sampler_record_begin_sized(&command, memory, sampler, 0x140000, 0x20000), "real effect scratch prefix scene");
    for (unsigned i = 1; i <= EFFECT_DRAW_COUNT; ++i) {
        sampler_report_seed(b, reports + i * SP_BYTES);
        sampler_draw_ops(&command, program, table, target, reports + i * SP_BYTES);
    }
    handle = sampler_record_end(&command);
    CHECK(handle, "effect test original recorded command");
    focused_table_overflow = (typeof(focused_table_overflow)){.pool = table, .sources = sources, .limit = EFFECT_DRAW_COUNT};
    const int discard = getenv("NX2NAVI_PROBE_TEXTURE_TABLE_PREFIX_CANCEL") != NULL;
    sampler_probe_discard = discard;
    fence = b->submit(&handle, 1);
    CHECK(fence && b->fence_wait(fence, UINT64_C(5000000000)), "actual retained effect input scene settled");
    sampler_record_finish(&command);
    const unsigned cut = focused_table_overflow.first_prefix_draw + 1;
    CHECK(focused_table_overflow.prefixes && cut > 1 && cut <= EFFECT_DRAW_COUNT &&
          __atomic_load_n(&focused_table_retry.state, __ATOMIC_ACQUIRE) == 3,
          "same original later cell retried after a real part and source mutation");
    const unsigned painted = discard ? focused_table_overflow.first_unhanded : EFFECT_DRAW_COUNT;
    for (unsigned i = 1; i <= EFFECT_DRAW_COUNT; ++i) {
        const uint32_t *color = colors + ((i - 1) & 1) * 2;
        CHECK(!focused_texture_report(b, reports + i * SP_BYTES, color[0], color[1], i > painted),
              "actual same-read image colors at draw %u", i);
        if (i == cut && i <= painted)
            CHECK(!focused_effect_output(b, outputs + i * 256, EFFECT_RAW_BASE + EFFECT_BASE_INSTANCE, 0),
                  "the original C0 and readonly bound input determined the actual writer before tail scratch reuse");
        else if (i > painted)
            CHECK(!focused_effect_output(b, outputs + i * 256, 0, 1), "unhanded tail effect preserved all destination bytes");
    }
    printf("focused-texture-table: effect scene=%llu ordinal=%llu captured_draw=%u prefixes=%u completed=%u canceled=%d\n",
        (unsigned long long)fence, (unsigned long long)focused_table_retry.ordinal, cut,
        focused_table_overflow.prefixes, painted, discard);
    focused_table_overflow.pool = NULL;
    focused_effect_table = (typeof(focused_effect_table)){0};
    b->pool_fini(&input);
    return 0;
}
