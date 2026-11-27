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

static uint8_t *xi_readback(uint8_t *end, const tex_t *texture, uint8_t *report) {
    const p_copy_b2t copy = {.src = (uintptr_t)(report + XI_GUARD), .tex = texture,
                             .r = {0, 0, 0, XI_WIDTH, XI_HEIGHT, 1}};
    return put(end, OP_COPY_T2B, &copy, sizeof copy);
}

static int c0_map(const GfxBackend *b, pool_t *window, const pool_t *physical) {
    const nvn_mapping_t mapping = {(const NVNmemoryPool *)(const void *)physical, 0, 0, 0x100000, 0, 0};
    return b->pool_map_virtual(window, 1, &mapping);
}
void vk_exec_probe_shader(const uint8_t *, const GfxShader *);
uint64_t vk_sync_handed_final_fence(void);
