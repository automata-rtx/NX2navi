static uintptr_t focused_transfer_mutation;
static unsigned focused_transfer_capture_count;
static unsigned focused_transfer_cancel;
static uint64_t focused_transfer_canceled_scene;

void focused_image_copy_mutate(uint64_t source, uint64_t part) {
    if (!part || source != focused_transfer_mutation) return;
    *(uint8_t *)(uintptr_t)source ^= 0xa5;
    focused_transfer_mutation = 0;
    focused_transfer_capture_count++;
}

int focused_image_copy_end(uint64_t scene, int recorded) {
    if (!focused_transfer_cancel || !recorded) return recorded;
    focused_transfer_cancel = 0;
    focused_transfer_canceled_scene = scene;
    return 0;
}

static uint8_t copy_pattern(unsigned x, unsigned y, unsigned z, unsigned channel, unsigned version) {
    return (uint8_t)(x*13u + y*37u + z*29u + channel*19u + version*83u);
}

static void copy_source_bytes(uint8_t *dst, int64_t pitch, unsigned w, unsigned h, unsigned d,
                              unsigned channels, unsigned version) {
    memset(dst, 0xd3, (size_t)pitch * h * d);
    for (unsigned z = 0; z < d; ++z)
        for (unsigned y = 0; y < h; ++y)
            for (unsigned x = 0; x < w; ++x)
                for (unsigned c = 0; c < channels; ++c)
                    dst[(z*h + y)*pitch + x*channels + c] = copy_pattern(x,y,z,c,version);
}

static uint8_t *copy_make_op(uint8_t *end, const tex_t *tex, uint8_t *data, int64_t pitch,
                             const NVNcopyRegion *box, unsigned opcode) {
    const p_copy_b2t copy = {.src=(uintptr_t)data, .tex=tex, .r=*box};
    end = put(end, OP_COPY_STRIDE, &pitch, sizeof pitch);
    return put(end, opcode, &copy, sizeof copy);
}

static uint64_t copy_submit(const GfxBackend *b, uint8_t *commands, uint8_t *end, int wait) {
    put(end, OP_END, NULL, 0);
    const uint64_t handle = (uintptr_t)commands;
    const uint64_t fence = b->submit(&handle, 1);
    if (!wait) return fence;
    return fence && b->fence_wait(fence, UINT64_C(5000000000)) ? fence : 0;
}

static int copy_pixels(const uint8_t *data, const NVNcopyRegion *whole, const NVNcopyRegion *patch,
                       uint32_t channels, uint32_t pitch, unsigned guard, unsigned expanded) {
    const unsigned width=whole->width, height=whole->height, depth=whole->depth;
    unsigned checked = 0, pad = 0;
    for (unsigned i = 0; i < expanded; ++i) {
        if (i < guard || i >= guard+height*depth*pitch || (i-guard)%pitch >= width*channels) {
            CHECK(data[i] == 0xb7, "row/slice padding or enclosing guard changed at %u", i);
            pad++;
            continue;
        }
        const unsigned row=(i-guard)/pitch, z=row/height, y=row%height;
        const unsigned x=((i-guard)%pitch)/channels, c=((i-guard)%pitch)%channels;
        const int inside = patch && x >= (unsigned)patch->xoffset && x < (unsigned)(patch->xoffset+patch->width) &&
            y >= (unsigned)patch->yoffset && y < (unsigned)(patch->yoffset+patch->height) &&
            z >= (unsigned)patch->zoffset && z < (unsigned)(patch->zoffset+patch->depth);
        const uint8_t expected = inside ? copy_pattern(x-patch->xoffset,y-patch->yoffset,z-patch->zoffset,c,2) :
            copy_pattern(x+(unsigned)whole->xoffset,y+(unsigned)whole->yoffset,z+(unsigned)whole->zoffset,c,1);
        CHECK(data[i] == expected, "encoded texel mismatch at %u/%u/%u/%u: %u != %u", x,y,z,c,data[i],expected);
        checked++;
    }
    printf("focused-buffer-image pixels=%u guards=%u partial=%d\n", checked, pad, !!patch);
    return 0;
}

static int focused_buffer_image_copy(const GfxBackend *b, uint8_t *guest) {
    const int volume = rt_knob("PROBE_COPY_VOLUME", "0");
    const int one_channel = rt_knob("PROBE_COPY_R8", "0");
    const int large = one_channel && rt_knob("PROBE_COPY_FULL_HD", "0");
    const unsigned channels = one_channel ? 1 : 4;
    const int format = one_channel ? NVN_FORMAT_R8 : volume ? NVN_FORMAT_RGBA8SN : NVN_FORMAT_RGBA8_SRGB;
    const NVNcopyRegion whole = {0,0,0,large ? 1920 : 32,large ? 1080 : 32,volume ? 32 : 1};
    const NVNcopyRegion patch = {5,7,volume ? 3 : 0,13,9,volume ? 2 : 1};
    const int64_t initial_pitch = whole.width*channels+16, patch_pitch = 13*channels+12, read_pitch=whole.width*channels+24;
    const unsigned guard=64, report_bytes=64*2+read_pitch*whole.height*whole.depth;
    const size_t pool_bytes=large ? 0x400000 : 0x80000;
    pool_t input = {.magic=NVN_POOL_MAGIC, .flags=0x22, .mem=guest+0x100000, .game_mem=guest+0x100000, .size=pool_bytes};
    pool_t output = {.magic=NVN_POOL_MAGIC, .flags=0x22, .mem=guest+0x600000, .game_mem=guest+0x600000, .size=pool_bytes};
    pool_t image = {.magic=NVN_POOL_MAGIC, .flags=0x22, .mem=guest+0xb00000, .game_mem=guest+0xb00000, .size=pool_bytes};
    CHECK(b->pool_init(&input) && b->pool_init(&output) && b->pool_init(&image), "distinct real imported transfer pools");
    tex_t tex;
    init_tex(&tex, &image, 0, format);
    tex.serial = nvn_new_serial();
    tex.d.target = volume ? NVN_TEXTURE_TARGET_3D : NVN_TEXTURE_TARGET_2D;
    tex.d.width = whole.width;
    tex.d.height = whole.height;
    tex.d.depth = whole.depth;
    nvn_tex_layout(&tex.d, &tex.L);
    CHECK(tex.L.size <= image.size, "image layout fits authored pool");
    uint8_t *initial = input.mem+0x1000, *changes = input.mem+pool_bytes-0x1000, *report = output.mem+0x1000;
    copy_source_bytes(initial, initial_pitch, whole.width, whole.height, whole.depth, channels, 1);
    copy_source_bytes(changes, patch_pitch, patch.width, patch.height, patch.depth, channels, 2);
    memset(report, 0xb7, report_bytes);
    b->guest_written((uintptr_t)initial, initial_pitch*whole.height*whole.depth);
    b->guest_written((uintptr_t)changes, patch_pitch*patch.height*patch.depth);
    b->guest_written((uintptr_t)report, report_bytes);
    _Alignas(8) uint8_t stream[4096];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    focused_transfer_mutation = (uintptr_t)initial;
    end = copy_make_op(end, &tex, initial, initial_pitch, &whole, OP_COPY_B2T);
    const uint64_t seed = copy_submit(b, stream, end, 1);
    CHECK(seed && focused_transfer_capture_count == 1 && initial[0] == (uint8_t)(copy_pattern(0,0,0,0,1)^0xa5),
          "real initial immutable capture preceded a test-only raw byte mutation");

    end = put(stream, OP_BEGIN, NULL, 0);
    end = copy_make_op(end, &tex, changes, patch_pitch, &patch, OP_COPY_B2T);
    end = copy_make_op(end, &tex, report+guard, read_pitch, &whole, OP_COPY_T2B);
    focused_transfer_cancel = 1;
    (void)copy_submit(b, stream, end, 0);
    b->finish();
    CHECK(focused_transfer_canceled_scene > seed && !focused_transfer_cancel, "partial copy and report truly recorded unhanded");
    b->guest_read((uintptr_t)report, report_bytes);
    for (unsigned i=0; i<report_bytes; ++i)
        CHECK(report[i] == 0xb7, "known-unhanded transfer wrote a public output byte at %u", i);

    end = put(stream, OP_BEGIN, NULL, 0);
    end = copy_make_op(end, &tex, report+guard, read_pitch, &whole, OP_COPY_T2B);
    const uint64_t old = copy_submit(b, stream, end, 1);
    const uint64_t canceled_write = focused_transfer_canceled_scene;
    CHECK(old, "public old copy completed after actual cancel");
    b->guest_read((uintptr_t)report, report_bytes);
    if (copy_pixels(report, &whole, NULL, channels, (uint32_t)read_pitch, guard, report_bytes)) return 1;

    memset(report, 0xb7, report_bytes);
    b->guest_written((uintptr_t)report, report_bytes);
    end = put(stream, OP_BEGIN, NULL, 0);
    focused_transfer_mutation = (uintptr_t)changes;
    end = copy_make_op(end, &tex, changes, patch_pitch, &patch, OP_COPY_B2T);
    end = copy_make_op(end, &tex, report+guard, read_pitch, &whole, OP_COPY_T2B);
    const uint64_t fresh = copy_submit(b, stream, end, 1);
    CHECK(fresh > old && focused_transfer_capture_count == 2, "actual newer partial source consumed before raw mutation");
    b->guest_read((uintptr_t)report, report_bytes);
    if (copy_pixels(report, &whole, &patch, channels, (uint32_t)read_pitch, guard, report_bytes)) return 1;

    if (!volume && !large) {
        // A distinct guest-authored block-linear source exercises the already-published material reader.
        tex_t cpu;
        init_tex(&cpu, &image, 0x40000, format);
        cpu.serial = nvn_new_serial();
        cpu.d.width = whole.width;
        cpu.d.height = whole.height;
        nvn_tex_layout(&cpu.d, &cpu.L);
        copy_source_bytes(initial, initial_pitch, whole.width, whole.height, 1, channels, 1);
        CHECK(!nvn_swizzle(&cpu.d, 0, 0, initial, initial_pitch, cpu.mem), "real registered NVN block-linear source");
        b->guest_written((uintptr_t)cpu.mem, cpu.L.size);
        memset(report, 0xb7, report_bytes);
        b->guest_written((uintptr_t)report, report_bytes);
        const NVNcopyRegion to_host = {5,7,0,13,9,1};
        const int64_t output_pitch = 13*channels+12;
        end = put(stream, OP_BEGIN, NULL, 0);
        end = copy_make_op(end, &cpu, report+guard, output_pitch, &to_host, OP_COPY_T2B);
        focused_transfer_cancel = 1;
        (void)copy_submit(b, stream, end, 0);
        b->finish();
        const uint64_t canceled_material = focused_transfer_canceled_scene;
        CHECK(canceled_material > fresh && !focused_transfer_cancel, "exact public result was recorded but not handed");
        b->guest_read((uintptr_t)report, report_bytes);
        for (unsigned i=0; i<report_bytes; ++i)
            CHECK(report[i] == 0xb7, "known-unhanded material projection changed byte %u", i);
        end = put(stream, OP_BEGIN, NULL, 0);
        end = copy_make_op(end, &cpu, report+guard, output_pitch, &to_host, OP_COPY_T2B);
        const uint64_t projected = copy_submit(b, stream, end, 1);
        CHECK(projected > canceled_material, "real NVN block-linear material into a pitched public import");
        b->guest_read((uintptr_t)report, report_bytes);
        if (copy_pixels(report, &to_host, NULL, channels, (uint32_t)output_pitch, guard, report_bytes)) return 1;
        printf("focused-buffer-image material_read scene=%llu canceled=%llu\n",
               (unsigned long long)projected, (unsigned long long)canceled_material);
    }

    printf("focused-buffer-image complete seed=%llu canceled=%llu old=%llu fresh=%llu captures=%u format=%d volume=%d\n",
           (unsigned long long)seed, (unsigned long long)canceled_write,
           (unsigned long long)old, (unsigned long long)fresh, focused_transfer_capture_count, format, volume);
    b->pool_fini(&image);
    b->pool_fini(&output);
    b->pool_fini(&input);
    return 0;
}
