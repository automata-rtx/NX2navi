enum { LAYERS = 4, CHANGED_LAYER = 3, SLICE_SLOT = 19, ASTC_BLOCK = 5 };

static int focused_arrays(const GfxBackend *b, pool_t *pool, tex_t *target,
                          const prog_t programs[LAYERS][2], const prog_t *slice, unsigned srgb,
                          int control, uint64_t *pixels) {
    tex_t source;
    init_tex(&source, pool, 0x10000 + 0x10000 * srgb,
             srgb ? NVN_FORMAT_RGBA_ASTC_5x5_SRGB : NVN_FORMAT_RGBA_ASTC_5x5);
    source.serial = nvn_new_serial();
    source.d.target = NVN_TEXTURE_TARGET_2D_ARRAY;
    source.d.width = WIDTH;
    source.d.height = HEIGHT;
    source.d.depth = LAYERS;
    source.d.levels = 2;
    nvn_tex_layout(&source.d, &source.L);
    CHECK(source.L.layers == LAYERS && source.L.size == LAYERS * source.L.layer_size,
          "original tiled array has four independent layer footprints");
    uint8_t opaque[STORAGE], alpha[STORAGE];
    if (authored_source(&source, 0, opaque) || authored_source(&source, 1, alpha)) return 1;
    const size_t retained_bytes = CHANGED_LAYER * source.L.layer_size;
    CHECK(!memcmp(opaque, alpha, retained_bytes) &&
          memcmp(opaque + retained_bytes, alpha + retained_bytes, source.L.layer_size),
          "only the last layer's lower mip is authored differently");
    write_initial(b, &source, opaque);
    VkMemSpan span;
    CHECK(vk_mem_lookup((uintptr_t)source.mem, source.L.size, &span) &&
          vk_mem_cpu_visible_span(&span, (uintptr_t)source.mem, source.L.size) &&
          !vk_mem_shadow_storage(), "actual raw CPU import");
    vk_texture_register(SOURCE_SLOT, &source, NULL);
    view_t subsection = {.set_levels = 1, .base_level = 1, .nlevels = 1,
        .set_layers = 1, .min_layer = CHANGED_LAYER, .nlayers = 1,
        .set_target = 1, .target = NVN_TEXTURE_TARGET_2D_ARRAY};
    vk_texture_register(RESTRICTED_SLOT, &source, &subsection);
    subsection.target = NVN_TEXTURE_TARGET_2D;
    vk_texture_register(SLICE_SLOT, &source, &subsection);
    const int upload = control ? CONTROL : UPLOAD, reuse = control ? CONTROL : REUSE;
    if (focused_draw(b, &programs[0][0], target, 0, 0, 0, srgb, 0, &source, SOURCE_SLOT, upload, pixels)) return 1;
    const VkCpuSampleRead original = observed_read;
    const FocusedMaterial original_material = observed_material;
    if (!control && !srgb) {
        if (focused_draw(b, &programs[3][1], target, 3, 1, 0, 0, 0, &source, SOURCE_SLOT, EXTERNAL_CANCEL, pixels) ||
            previous_target_after_cancel(b, target, 0, pixels)) return 1;
        CHECK(observed_read.view == original.view && observed_read.instance == original.instance &&
              rc_input_equal(&observed_read.version.input, &original.version.input),
              "unhanded draw owned the original array view, and the prior target remained intact");
    }
    for (unsigned layer = 0; layer < LAYERS; ++layer)
        for (unsigned mip = 0; mip < 2; ++mip) {
            if (!layer && !mip) continue;
            if (focused_draw(b, &programs[layer][mip], target, layer, mip, 0, srgb, 0,
                             &source, SOURCE_SLOT, reuse, pixels)) return 1;
        }
    if (focused_draw(b, &programs[0][0], target, CHANGED_LAYER, 1, 0, srgb, 0,
                     &source, RESTRICTED_SLOT, reuse, pixels)) return 1;
    const VkImageView array_subview = observed_read.view;
    if (focused_draw(b, slice, target, CHANGED_LAYER, 1, 0, srgb, 0, &source, SLICE_SLOT, reuse, pixels)) return 1;
    if (!control) {
        CHECK(observed_read.instance == original.instance && observed_read.view != original.view &&
              observed_read.view != array_subview && observed_read.registration != original.registration &&
              observed_material.provider == original_material.provider,
              "two typed restricted views share one exact immutable array allocation");
        if (evict_next_scope(b, &source, original.image)) return 1;
        mutation_backend = b;
        pending_mutation = alpha;
        vk_astc_scratch_fail(1);
        if (focused_draw(b, slice, target, CHANGED_LAYER, 1, 0, srgb, 0, &source, SLICE_SLOT, RESTORE, pixels)) return 1;
        const VkCpuSampleRead restored = observed_read;
        CHECK(!pending_mutation && restored.instance != original.instance && restored.upload != original.upload &&
              observed_material.provider == original_material.provider &&
              rc_input_equal(&restored.version.input, &original.version.input),
              "detached pressure restore reproduced exact old array bytes across the layer mutation");
        vk_astc_scratch_fail(1);
    } else {
        memcpy(source.mem + retained_bytes, alpha + retained_bytes, source.L.layer_size);
        b->guest_written((uintptr_t)source.mem + retained_bytes, source.L.layer_size);
    }
    if (focused_draw(b, &programs[CHANGED_LAYER][1], target, CHANGED_LAYER, 1, 1, srgb, 1,
                     &source, SOURCE_SLOT, upload, pixels)) return 1;
    if (!control) {
        const VkCpuSampleRead changed = observed_read;
        CHECK(changed.registration == original.registration && changed.mapping == original.mapping &&
              changed.instance != original.instance && observed_material.provider != original_material.provider &&
              !rc_input_equal(&changed.version.input, &original.version.input),
              "same source mapping selected a new exact BC3 array version");
        // The detached retry served its original read only. A new read may attach its own observed material.
        if (focused_draw(b, &programs[CHANGED_LAYER][1], target, CHANGED_LAYER, 1, 1, srgb, 1,
                         &source, SOURCE_SLOT, UPLOAD, pixels)) return 1;
    }
    const VkCpuSampleRead widened = observed_read;
    const FocusedMaterial alpha_material = observed_material;
    if (focused_draw(b, &programs[0][1], target, 0, 1, 1, srgb, 1, &source, SOURCE_SLOT, reuse, pixels) ||
        focused_draw(b, slice, target, CHANGED_LAYER, 1, 1, srgb, 1, &source, SLICE_SLOT, reuse, pixels)) return 1;
    if (!control) {
        if (evict_next_scope(b, &source, widened.image) ||
            focused_draw(b, &programs[0][0], target, CHANGED_LAYER, 1, 1, srgb, 1,
                         &source, RESTRICTED_SLOT, RESTORE, pixels)) return 1;
        CHECK(observed_read.instance != widened.instance && observed_read.upload != widened.upload &&
              observed_material.provider == alpha_material.provider &&
              rc_input_equal(&observed_read.version.input, &widened.version.input),
              "restored BC3 array preserves exact original alpha version across view types");
    }
    if (source_guards(&source, alpha)) return 1;
    b->texture_release(&source);
    return 0;
}

static int focused_cpu_sample_probe(const GfxBackend *b, uint8_t *guest) {
    const int control = getenv("NX2NAVI_PROBE_ASTC_MATERIAL_CONTROL") != NULL;
    static uint8_t controls[LAYERS * 2 + 1][2][0x880], code[LAYERS * 2 + 1][2][0x80];
    static char reflection[LAYERS * 2 + 1][192];
    const GfxShader *vs = gfx_shader_own(hdr_fullscreen_spv, sizeof hdr_fullscreen_spv / sizeof *hdr_fullscreen_spv,
        "{\"key\":\"focused-converted-array-vs\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}");
    CHECK(vs, "owned fullscreen module");
    prog_t programs[LAYERS][2], slice;
    for (unsigned i = 0; i < LAYERS * 2 + 1; ++i) {
        const int array = i < LAYERS * 2;
        prog_t *program = array ? &programs[i / 2][i % 2] : &slice;
        snprintf(reflection[i], sizeof reflection[i],
            "{\"key\":\"focused-array-fs-%u\",\"stage\":\"ps\",\"cbufs\":[],\"images\":[],"
            "\"textures\":[{\"binding\":1,\"cbuf_slot\":2,\"handle\":8,\"type\":%u}]}", i, array ? 259 : 3);
        const GfxShader *fs = gfx_shader_own(focused_array_modules[i], focused_array_words[i], reflection[i]);
        CHECK(fs, "owned converted sample module %u", i);
        *program = (prog_t){.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 2};
        for (uint32_t stage = 0; stage < 2; ++stage) {
            // Each sample program uses the exact same vertex module and control entry.
            unsigned entry = stage ? i : 0;
            uint8_t *ctl = controls[entry][stage];
            const uint32_t size = sizeof code[entry][stage];
            memcpy(ctl + 0x704, &size, sizeof size);
            memcpy(ctl + 0x714, &stage, sizeof stage);
            program->sd[stage] = (NVNshaderData){.data = (uintptr_t)code[entry][stage], .control = ctl};
            if (stage || !i) vk_exec_probe_shader(ctl, stage ? fs : vs);
        }
    }
    uint8_t *base = guest + 0xc00000;
    pool_t pool = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = base, .game_mem = base, .size = 0x100000};
    CHECK(b->pool_init(&pool), "actual CPU-imported pool");
    tex_t target;
    init_tex(&target, &pool, 0x40000, NVN_FORMAT_RGBA8);
    target.serial = nvn_new_serial();
    target.d.width = WIDTH + 2;
    target.d.height = HEIGHT + 2;
    nvn_tex_layout(&target.d, &target.L);
    const samp_par nearest = {.minf = NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST, .magf = NVN_MAG_FILTER_NEAREST,
        .ws = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wt = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wr = NVN_WRAP_MODE_CLAMP_TO_EDGE, .lod_max = 1};
    vk_sampler_register(SAMPLER_SLOT, &nearest);
    uint64_t pixels = 0;
    for (unsigned srgb = 0; srgb < 2; ++srgb)
        if (focused_arrays(b, &pool, &target, programs, &slice, srgb, control, &pixels)) return 1;
    b->texture_release(&target);
    b->pool_fini(&pool);
    printf("focused-astc-material: %s passed pixels=%llu layers=%d mips=2 receipts=%u\n",
           control ? "parent-control" : "native-converted-array", (unsigned long long)pixels, LAYERS, receipt_count);
    return 0;
}
