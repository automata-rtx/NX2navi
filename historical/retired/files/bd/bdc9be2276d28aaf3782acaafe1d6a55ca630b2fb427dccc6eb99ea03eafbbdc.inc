void focused_regular_vertex_bound(uint64_t scene, uint64_t address, VkBuffer buffer,
                                  VkDeviceSize offset, VkDeviceSize size) {
    if (!reg_probe.mirror || address != (uintptr_t)(reg_probe.raw + REG_SOURCE_VERTEX)) return;
    if (buffer != reg_probe.vertex_buffer || buffer == reg_probe.guest_buffer)
        rt_fatal("actual Vulkan vertex bind did not select the pool's VRAM mirror");
    printf("focused-regular: vertex-bind scene=%llu address=%#llx buffer=%p offset=%llu range=%llu\n",
           (unsigned long long)scene, (unsigned long long)address, (void *)buffer,
           (unsigned long long)offset, (unsigned long long)size);
}

void focused_regular_gpu_fill(uint64_t scene, uint64_t address, const VkMemSpan *span, uint64_t bytes) {
    if (!reg_probe.mirror || address != (uintptr_t)(reg_probe.raw + REG_SOURCE_INDEX)) return;
    if (span->buffer != reg_probe.vertex_buffer || bytes != REG_INDEX)
        rt_fatal("ordered index conflict did not write the original mirrored 36 bytes");
    printf("focused-regular: gpu-fill scene=%llu address=%#llx buffer=%p bytes=%llu\n",
           (unsigned long long)scene, (unsigned long long)address, (void *)span->buffer, (unsigned long long)bytes);
}

static int focused_regular_mirror(const GfxBackend *b, FocusedRegularDraw *test) {
    uint8_t *const raw = reg_probe.raw;
    const float positions[12][4] = {
        {-1, -1, 0, 1}, {0, -1, 0, 1}, {-1, 1, 0, 1},
        {-1, 1, 0, 1}, {0, -1, 0, 1}, {0, 1, 0, 1},
        {0, -1, 0, 1}, {1, -1, 0, 1}, {0, 1, 0, 1},
        {0, 1, 0, 1}, {1, -1, 0, 1}, {1, 1, 0, 1},
    };
    memset(raw + REG_SOURCE_INDEX - 16, 0x97, 16);
    memset(raw + REG_SOURCE_INDEX + REG_INDEX, 0x97, 16);
    memcpy(raw + REG_SOURCE_VERTEX, positions, sizeof positions);
    b->guest_written((uintptr_t)(raw + REG_SOURCE_INDEX - 16), REG_SOURCE_VERTEX - REG_SOURCE_INDEX + 16 + sizeof positions);
    CHECK(vk_mem_mirror_probe((uintptr_t)(raw + REG_SOURCE_VERTEX)), "real VBO pool has a VRAM mirror");
    VkMemSpan vbo, index;
    CHECK(vk_mem_resolve((uintptr_t)(raw + REG_SOURCE_VERTEX), sizeof positions, &vbo) &&
          vk_mem_resolve(test->indices, REG_INDEX, &index) &&
          vbo.pool && vbo.pool == index.pool && vbo.buffer == index.buffer &&
          vk_regular_cpu_origin(test->indices, REG_INDEX, &index) == REGULAR_CPU_MIRRORED_IMPORT,
          "exact imported CPU view coexists with the VBO mirror");
    reg_probe.guest_buffer = index.buffer;
    vk_mem_pick(&vbo);
    CHECK(vbo.buffer && vbo.buffer != reg_probe.guest_buffer, "VBO resolves to the distinct native mirror");
    reg_probe.vertex_buffer = vbo.buffer;
    printf("focused-regular: mirror original=%#llx offset=%llu bytes=%u vertex=%#llx vertex_offset=%llu room=%llu mirror=%p guest=%p\n",
           (unsigned long long)test->indices, (unsigned long long)index.offset, REG_INDEX,
           (unsigned long long)(uintptr_t)(raw + REG_SOURCE_VERTEX), (unsigned long long)vbo.offset,
           (unsigned long long)sizeof positions, (void *)vbo.buffer, (void *)reg_probe.guest_buffer);
    const uint64_t region = test->indices & ~((UINT64_C(1) << 21) - 1);
    mem_thaw(test->indices, REG_INDEX);
    CHECK(!mem_frozen_stable(region) && !mem_freeze(region), "mirrored original U8 stays in real thaw hold");
    printf("focused-regular: original-index-cooldown freeze=denied bytes=%u\n", REG_INDEX);
    test->phase = "mirror-held-original";
    reg_probe.armed = 1;
    if (regular_draw(b, test)) return 1;
    CHECK(!reg_probe.armed && reg_probe.mutated == 1 && raw[REG_SOURCE_INDEX] == 6,
          "mirrored pool original 36-byte index capture survives later mutation");
    test->phase = "mirror-later-original";
    test->right = 1;
    test->color = REG_GREEN | UINT32_C(0x00ff0000);
    if (regular_draw(b, test)) return 1;
    // Compatibility widens the pre-handoff bytes visible to its CPU reader. The independent buffer
    // witness establishes the actual overlapping Vk fill, including two untouched guest guards.
    test->phase = "mirror-overlapping-gpu-write";
    test->overlapping_write = 1;
    if (regular_draw(b, test)) return 1;
    b->guest_read(test->indices - 16, REG_INDEX + 32);
    for (unsigned j = 0; j < 16; ++j)
        CHECK(raw[REG_SOURCE_INDEX - 16 + j] == 0x97 && raw[REG_SOURCE_INDEX + REG_INDEX + j] == 0x97,
              "ordered GPU fill guard %u", j);
    for (unsigned j = 0; j < REG_INDEX; ++j)
        CHECK(raw[REG_SOURCE_INDEX + j] == 6, "actual preceding GPU fill byte %u", j);
    printf("focused-regular: mirror-overlap-bytes filled=%u adjacent-guards=32\n", REG_INDEX);
    return 0;
}
