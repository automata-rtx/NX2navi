static int focused_texture_table_stress(const GfxBackend *b, uint8_t *guest, pool_t *memory, dpool_t *table, dpool_t *sampler,
    const prog_t *program, const tex_t *sources, const tex_t *target, const uint32_t *colors) {
    const int discard = getenv("NX2NAVI_PROBE_TEXTURE_TABLE_PREFIX_CANCEL") != NULL;
    uint8_t *material_start = guest + 0x600000;
    pool_t material_memory = {.magic = NVN_POOL_MAGIC, .flags = memory->flags,
        .mem = material_start, .game_mem = material_start, .size = 0x400000};
    CHECK(b->pool_init(&material_memory), "separate real imported texel backing for high-cardinality material sources");
    tex_t *unique = calloc(FP_STRESS_MATERIALS, sizeof *unique);
    CHECK(unique, "distinct authored material fixture storage");
    for (uint32_t i = 0; i < FP_STRESS_MATERIALS; ++i) {
        tex_t *t = &unique[i];
        init_tex(t, &material_memory, i * 0x400, NVN_FORMAT_RGBA8);
        t->serial = nvn_new_serial();
        t->d.width = t->d.height = 1;
        nvn_tex_layout(&t->d, &t->L);
        const uint32_t texel = 0xff000000 | (i * UINT32_C(2654435761) & 0xffffff);
        CHECK(t->L.size <= 0x400 && !nvn_swizzle(&t->d, 0, 0, &texel, sizeof texel, t->mem),
            "distinct actual authored RGBA material %u", i);
        b->guest_written((uintptr_t)t->mem, t->L.size);
        focused_texture_cell(table, 32 + i, t);
    }
    focused_texture_cells(table, sources, sources + 1);
    uint8_t *report = memory->mem + 0x1a0000;
    SamplerRecording warm_recording = {0};
    sampler_report_seed(b, report);
    const uint64_t handle = focused_texture_record(&warm_recording, sampler, program, table, target, report);
    const uint64_t warm = handle ? b->submit(&handle, 1) : 0;
    CHECK(warm && b->fence_wait(warm, UINT64_C(5000000000)), "the actual full material population warmed");
    sampler_record_finish(&warm_recording);
    uint32_t materials = 0, nodes = 0;
    focused_texture_table_stress_snapshot(0, &materials, &nodes);
    CHECK(materials >= FP_STRESS_MATERIALS, "actual unique immutable material residencies %u", materials);

    SamplerRecording command = {0};
    CHECK(!sampler_record_begin_sized(&command, memory, sampler, 0x140000, 0x58000),
          "real large command storage disjoint from sampled and reported bytes");
    for (uint32_t i = 0; i < FP_STRESS_DRAWS; ++i) {
        uint8_t *destination = report + i * SP_BYTES;
        sampler_report_seed(b, destination);
        sampler_draw_ops(&command, program, table, target, destination);
    }
    const uint64_t sequence = sampler_record_end(&command);
    CHECK(sequence, "real stress scene command handle");
    focused_table_overflow = (typeof(focused_table_overflow)){.pool = table, .sources = sources,
        .limit = FP_STRESS_DRAWS, .dirty_address = (uintptr_t)material_start,
        .dirty_address2 = (uintptr_t)material_start + 0x200000,
        .max_materials = materials, .max_nodes = nodes};
    sampler_probe_discard = discard;
    const uint64_t fence = b->submit(&sequence, 1);
    const int completed = fence && b->fence_wait(fence, UINT64_C(10000000000));
    focused_table_overflow.pool = NULL;
    if (completed && focused_table_overflow.prefixes &&
        __atomic_load_n(&focused_table_retry.state, __ATOMIC_ACQUIRE) == 2) {
        const unsigned draw = focused_table_overflow.first_prefix_draw;
        const uint8_t *destination = report + draw * SP_BYTES;
        const unsigned row = SP_PITCH * (SP_HEIGHT / 2);
        uint32_t left = 0, right = 0;
        b->guest_read((uintptr_t)destination, SP_BYTES);
        memcpy(&left, destination + SP_GUARD + row + 4, sizeof left);
        memcpy(&right, destination + SP_GUARD + row + 4 * (SP_WIDTH - 2), sizeof right);
        printf("focused-texture-table: skipped-output draw=%u left=%08x expected_left=%08x right=%08x expected_right=%08x guard=%02x\n",
               draw, left, colors[2 * (draw & 1)], right, colors[2 * (draw & 1) + 1], destination[0]);
    }
    CHECK(completed && focused_table_overflow.scene == fence && focused_table_overflow.draws == FP_STRESS_DRAWS &&
        focused_table_overflow.prefixes > 92 && (!discard || sampler_probe_canceled_fence == fence) &&
        __atomic_load_n(&focused_table_retry.state, __ATOMIC_ACQUIRE) == 3,
        "stock-scale prefix count plus real deferred later cell resumed at its original cut");
    CHECK(focused_table_overflow.retry_render_begins == 1 && focused_table_overflow.retry_attachment_loads == 1,
        "original deferred after exactly one fresh LOAD (begins=%u loads=%u)",
        focused_table_overflow.retry_render_begins, focused_table_overflow.retry_attachment_loads);
    sampler_record_finish(&command);
    const unsigned painted = discard ? focused_table_overflow.first_unhanded : FP_STRESS_DRAWS;
    for (uint32_t i = 0; i < FP_STRESS_DRAWS; ++i) {
        const uint32_t *expected = colors + 2 * (i & 1);
        if (focused_texture_report(b, report + i * SP_BYTES, expected[0], expected[1], i >= painted)) return 1;
    }
    printf("focused-texture-table: stress scene=%llu warm=%llu draws=%u active=%u materials=%u max_nodes=%u "
        "prefixes=%u replay_ordinal=%llu begins=%u loads=%u tail=%u canceled=%d pixels=%u\n", (unsigned long long)fence,
        (unsigned long long)warm, FP_STRESS_DRAWS, FP_STRESS_MATERIALS + 2, focused_table_overflow.max_materials,
        focused_table_overflow.max_nodes, focused_table_overflow.prefixes, (unsigned long long)focused_table_retry.ordinal,
        focused_table_overflow.retry_render_begins, focused_table_overflow.retry_attachment_loads,
        FP_STRESS_DRAWS - painted, discard, painted * SP_WIDTH * SP_HEIGHT);
    for (uint32_t i = 0; i < FP_STRESS_MATERIALS; ++i) b->texture_release(&unique[i]);
    free(unique);
    b->pool_fini(&material_memory);
    return 0;
}
