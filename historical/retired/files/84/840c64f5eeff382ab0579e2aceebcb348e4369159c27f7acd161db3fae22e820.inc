enum {
    XI_WIDTH = 256, XI_HEIGHT = 64,
    XI_SC_X = 5, XI_SC_Y = 7, XI_SC_W = 19, XI_SC_H = 11,
    XI_GUARD = 32, XI_PITCH = (XI_WIDTH + 8) * 4,
    XI_BYTES = XI_GUARD * 2 + XI_PITCH * XI_HEIGHT,
};

static void xi_init_texture(tex_t *texture, pool_t *pool, uint64_t offset, int format) {
    init_tex(texture, pool, offset, format);
    texture->serial = nvn_new_serial();
    texture->d.width = XI_WIDTH;
    texture->d.height = XI_HEIGHT;
    nvn_tex_layout(&texture->d, &texture->L);
}

static uint64_t xi_submit(const GfxBackend *b, uint8_t *stream, uint8_t *end) {
    put(end, OP_END, NULL, 0);
    const uint64_t handle = (uintptr_t)stream;
    const uint64_t fence = b->submit(&handle, 1);
    return fence && b->fence_wait(fence, UINT64_C(5000000000)) ? fence : 0;
}

static int xi_check(const uint8_t *report, int depth, int patched) {
    for (unsigned y = 0; y < XI_HEIGHT; ++y) {
        for (unsigned x = 0; x < XI_WIDTH; ++x) {
            const int changed = patched && x >= XI_SC_X && x < XI_SC_X + XI_SC_W &&
                y >= XI_SC_Y && y < XI_SC_Y + XI_SC_H;
            const uint32_t old = depth ? UINT32_C(0x3e800000) : UINT32_C(0xff0000ff);
            const uint32_t next = depth ? UINT32_C(0x3f400000) : UINT32_C(0xff00ff00);
            uint32_t got;
            memcpy(&got, report + XI_GUARD + y * XI_PITCH + x * 4, sizeof got);
            CHECK(got == (changed ? next : old), "attachment depth=%d patched=%d x=%u y=%u got=%#x expected=%#x",
                  depth, patched, x, y, got, changed ? next : old);
        }
        for (unsigned i = XI_WIDTH * 4; i < XI_PITCH; ++i)
            CHECK(report[XI_GUARD + y * XI_PITCH + i] == 0xac, "attachment pitch guard y=%u offset=%u", y, i);
    }
    for (unsigned i = 0; i < XI_GUARD; ++i)
        CHECK(report[i] == 0xac && report[XI_BYTES - 1 - i] == 0xac, "attachment end guard=%u", i);
    return 0;
}

static uint8_t *xi_readback(uint8_t *end, const tex_t *texture, uint8_t *report) {
    const p_copy_b2t copy = {.src = (uintptr_t)(report + XI_GUARD), .tex = texture,
                             .r = {0, 0, 0, XI_WIDTH, XI_HEIGHT, 1}};
    return put(end, OP_COPY_T2B, &copy, sizeof copy);
}

// Set only for the last save-free replay, where the cached render targets stay attached.
static int attachment_world_entered;
int focused_attachment_world_entered(void) {
    return __atomic_load_n(&attachment_world_entered, __ATOMIC_RELAXED);
}

static int focused_attachment_test(const GfxBackend *b, uint8_t *guest) {
    pool_t physical = {.magic = NVN_POOL_MAGIC, .flags = 0x18c, .mem = guest + 0xa00000,
                       .game_mem = guest + 0xa00000, .size = 0x100000};
    pool_t window = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1,
                     .mem = (uint8_t *)(uintptr_t)RT_GPU_VA_BASE, .size = 0x100000};
    pool_t host = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x800000,
                   .game_mem = guest + 0x800000, .size = 0x100000};
    const nvn_mapping_t map = {(const NVNmemoryPool *)(const void *)&physical, 0, 0, 0x100000, 0, 0};
    CHECK(b->pool_init(&physical) && b->pool_init(&window) && b->pool_init(&host) &&
          b->pool_map_virtual(&window, 1, &map), "attachment canonical MapVirtual setup");

    tex_t color, depth, cached_color, cached_depth;
    xi_init_texture(&color, &window, 0x10200, NVN_FORMAT_RGBA8);
    xi_init_texture(&depth, &window, 0x40200, NVN_FORMAT_DEPTH32F);
    xi_init_texture(&cached_color, &window, 0x60200, NVN_FORMAT_RGBA8);
    xi_init_texture(&cached_depth, &window, 0x80200, NVN_FORMAT_DEPTH32F);
    const p_set_rt detached = {0};
    const p_scissor scissor[] = {{0, 0, XI_WIDTH, XI_HEIGHT}, {XI_SC_X, XI_SC_Y, XI_SC_W, XI_SC_H}};
    const p_clear_color colors[] = {{0, 15, {1, 0, 0, 1}}, {0, 15, {0, 1, 0, 1}}};
    const p_clear_ds depths[] = {{.depth = 0.25f, .depth_mask = 1}, {.depth = 0.75f, .depth_mask = 1}};
    const int64_t pitch = XI_PITCH;
    uint8_t *rgb = host.mem + 0x10000, *ds = host.mem + 0x20000;
    uint64_t last = 0;
    for (unsigned pass = 0; pass < 3; ++pass) {
        if (pass == 2) __atomic_store_n(&attachment_world_entered, 1, __ATOMIC_RELAXED);
        const tex_t *used_color = pass == 2 ? &cached_color : &color;
        const tex_t *used_depth = pass == 2 ? &cached_depth : &depth;
        const p_set_rt targets = {.n = 1, .color = {used_color}, .depth = used_depth};
        memset(rgb, 0xac, XI_BYTES);
        memset(ds, 0xac, XI_BYTES);
        b->guest_written((uintptr_t)rgb, XI_BYTES);
        b->guest_written((uintptr_t)ds, XI_BYTES);
        _Alignas(8) uint8_t stream[4096];
        uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
        end = put(end, OP_SET_RT, &targets, sizeof targets);
        const unsigned first = pass == 1;
        end = put(end, OP_SCISSOR, &scissor[first], sizeof scissor[first]);
        end = put(end, OP_CLEAR_COLOR, &colors[first], sizeof colors[first]);
        end = put(end, OP_CLEAR_DS, &depths[first], sizeof depths[first]);
        if (pass == 2) {
            // The earlier full clears resolved these attachments; the state and cached bindings stay live.
            end = put(end, OP_SCISSOR, &scissor[1], sizeof scissor[1]);
            end = put(end, OP_CLEAR_COLOR, &colors[1], sizeof colors[1]);
            end = put(end, OP_CLEAR_DS, &depths[1], sizeof depths[1]);
        }
        end = put(end, OP_SET_RT, &detached, sizeof detached);
        end = put(end, OP_COPY_STRIDE, &pitch, sizeof pitch);
        end = xi_readback(end, used_color, rgb);
        end = xi_readback(end, used_depth, ds);
        const uint64_t fence = xi_submit(b, stream, end);
        CHECK(fence > last, "attachment phase=%u must hand a distinct scene", pass);
        b->guest_read((uintptr_t)rgb, XI_BYTES);
        b->guest_read((uintptr_t)ds, XI_BYTES);
        if (xi_check(rgb, 0, pass != 0) || xi_check(ds, 1, pass != 0)) return 1;
        const char *phase = pass == 0 ? "full-clear" : pass == 1 ? "load-and-scissored-clear" : "cached-load-and-scissored-clear";
        printf("focused-attachment: phase=%s scene=%llu prior_scene=%llu pixels=%u guards=%u "
               "partial=%u preserved=%u\n", phase, (unsigned long long)fence,
               (unsigned long long)(pass == 2 ? fence : last), 2 * XI_WIDTH * XI_HEIGHT,
               2 * (2 * XI_GUARD + XI_HEIGHT * (XI_PITCH - XI_WIDTH * 4)),
               pass ? 2 * XI_SC_W * XI_SC_H : 0,
               pass ? 2 * (XI_WIDTH * XI_HEIGHT - XI_SC_W * XI_SC_H) : 0);
        last = fence;
    }
    b->pool_fini(&window);
    b->pool_fini(&physical);
    b->pool_fini(&host);
    return 0;
}
