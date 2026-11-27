static int fp_snapshot(const tex_t *texture, int bound, VkImage *image, VkNativeImageFact *fact) {
    const VkTexImage *selected = vk_texture_get(texture);
    CHECK(selected && selected->image && selected->bound == bound, "actual Vulkan image has expected placement class");
    *image = selected->image;
    VkNativeImageHold *hold = vk_native_image_acquire(*image);
    CHECK(hold, "take physical reference on exact real image");
    const int valid = vk_native_image_fact(hold, fact, NULL);
    vk_native_image_release(hold);
    CHECK(valid && fact->generation && fact->placement.original.interval.mapping, "exact original mapping and real native birth");
    return 0;
}

static int fp_locations(const tex_t *src, const tex_t *partial, const tex_t *full, int bound_destinations) {
    const tex_t *textures[] = {src, partial, full};
    VkImage images[3];
    VkNativeImageFact facts[3];
    for (unsigned i = 0; i < 3; ++i) {
        if (fp_snapshot(textures[i], !i || bound_destinations, &images[i], &facts[i])) return 1;
        const VkNativePlacement *p = &facts[i].placement;
        if (!i || bound_destinations)
            CHECK(p->memory && p->size && p->alignment && !(p->offset % p->alignment),
                  "real bound VkDeviceMemory requirements and allocation offset");
        if (i && bound_destinations) {
            CHECK(p->memory == facts[0].placement.memory &&
                  p->original.interval.range.backing == facts[0].placement.original.interval.range.backing &&
                  p->offset - facts[0].placement.offset == (uintptr_t)(textures[i]->mem - src->mem) &&
                  !vk_native_placed_overlap(images[0], images[i]), "shared VkDeviceMemory and disjoint physically bound ranges");
        }
        printf("focused-placement: phase=location operand=%u bound=%u birth=%llu image=%p memory=%p "
               "offset=%llu size=%llu backing=%llu mapping=%llu\n", i, !i || bound_destinations,
               (unsigned long long)facts[i].generation, (void *)images[i], (void *)p->memory,
               (unsigned long long)p->offset, (unsigned long long)p->size,
               (unsigned long long)p->original.interval.range.backing, (unsigned long long)p->original.interval.mapping);
    }
    return 0;
}

static int fp_read(const GfxBackend *b, const tex_t *tex, uint8_t *report, uint64_t *scene) {
    const int64_t pitch = XI_PITCH;
    _Alignas(8) uint8_t stream[2048];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    end = put(end, OP_COPY_STRIDE, &pitch, sizeof pitch);
    end = xi_readback(end, tex, report);
    *scene = xi_submit(b, stream, end);
    CHECK(*scene, "actual public readback scene");
    b->guest_read((uintptr_t)report, XI_BYTES);
    return 0;
}

static int fp_alias(const GfxBackend *b, const tex_t *source, const tex_t *dst, pool_t *alias, uint8_t *report) {
    tex_t other = *source;
    other.pool = alias;
    other.mem = alias->mem + source->off;
    VkNativeMapping a, z;
    CHECK(vk_native_mapping_capture(source, &a) && vk_native_mapping_capture(&other, &z) &&
          a.interval.mapping != z.interval.mapping && rc_range_equal(a.interval.range, z.interval.range),
          "actual different original mappings reach physical alias bytes");
    memset(report, 0xac, XI_BYTES);
    b->guest_written((uintptr_t)report, XI_BYTES);
    const p_clear_buf write = {(uintptr_t)other.mem, 256, UINT32_C(0x3f000000), 0};
    const int64_t pitch = XI_PITCH;
    _Alignas(8) uint8_t stream[4096];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    end = put(end, OP_CLEAR_BUF, &write, sizeof write);
    end = ft_copy(end, source, dst, 0);
    end = put(end, OP_COPY_STRIDE, &pitch, sizeof pitch);
    end = xi_readback(end, dst, report);
    transfer_probe_discard = 1;
    const uint64_t canceled = xi_submit(b, stream, end);
    CHECK(canceled == transfer_probe_canceled && canceled && !transfer_probe_discard,
          "record actual overlapping raw writer and dependent copy, then cancel before handoff");
    b->guest_read((uintptr_t)report, XI_BYTES);
    for (unsigned i = 0; i < XI_BYTES; ++i) CHECK(report[i] == 0xac, "unhanded alias/public report bytes untouched");
    uint64_t later = 0;
    if (fp_read(b, dst, report, &later) || ft_check(report, 1, 0)) return 1;
    printf("focused-placement: phase=alias-cancel scene=%llu later=%llu source_mapping=%llu alias_mapping=%llu "
           "backing=%llu source_offset=%llu written_bytes=256 pixels=%u guards=%u\n",
           (unsigned long long)canceled, (unsigned long long)later,
           (unsigned long long)a.interval.mapping, (unsigned long long)z.interval.mapping,
           (unsigned long long)a.interval.range.backing, (unsigned long long)a.interval.range.offset, XI_WIDTH * XI_HEIGHT,
           2 * XI_GUARD + XI_HEIGHT * (XI_PITCH - XI_WIDTH * 4));
    return 0;
}

static int fp_reverse(const GfxBackend *b, const tex_t *src, const tex_t *dst, uint8_t *report) {
    memset(report, 0xac, XI_BYTES);
    b->guest_written((uintptr_t)report, XI_BYTES);
    const int64_t pitch = XI_PITCH;
    _Alignas(8) uint8_t stream[4096];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    end = ft_clear(end, src, 0.25f);
    end = ft_depth_patch(end, src, (p_scissor){XI_SC_X, XI_SC_Y, XI_SC_W, XI_SC_H}, 0.75f);
    end = ft_copy(end, src, dst, 0);
    end = put(end, OP_COPY_STRIDE, &pitch, sizeof pitch);
    end = xi_readback(end, dst, report);
    const uint64_t scene = xi_submit(b, stream, end);
    CHECK(scene, "actual independent to placed depth copy completed");
    b->guest_read((uintptr_t)report, XI_BYTES);
    if (ft_check(report, 0, 0)) return 1;
    printf("focused-placement: phase=reverse scene=%llu pixels=%u guards=%u\n",
           (unsigned long long)scene, XI_WIDTH * XI_HEIGHT, 2 * XI_GUARD + XI_HEIGHT * (XI_PITCH - XI_WIDTH * 4));
    return 0;
}

static int fp_remap(const GfxBackend *b, uint8_t *guest, pool_t *window, pool_t *physical,
                    const tex_t *source, uint8_t *report) {
    const VkTexImage *chosen = vk_texture_get(source);
    CHECK(chosen && chosen->bound, "retain real original site before topology retirement");
    const VkImage old_image = chosen->image;
    VkNativeImageHold *held = vk_native_image_acquire(old_image);
    VkNativeImageFact old, next, still;
    CHECK(held && vk_native_image_fact(held, &old, NULL), "exact old image hold survives remap");
    pool_t replacement = {.magic=NVN_POOL_MAGIC, .flags=0x18c, .mem=guest+0xc00000,
                          .game_mem=guest+0xc00000, .size=0x100000};
    CHECK(b->pool_init(&replacement) && c0_map(b, window, &replacement), "actual different physical pool replaces the window");
    b->pool_fini(physical);
    tex_t newer = *source;
    newer.serial = nvn_new_serial();
    VkImage new_image;
    if (fp_snapshot(&newer, 1, &new_image, &next)) return 1;
    CHECK(vk_native_image_fact(held, &still, NULL) && still.generation == old.generation &&
          still.placement.memory == old.placement.memory && still.placement.offset == old.placement.offset &&
          new_image != old_image && next.generation != old.generation &&
          next.placement.original.interval.mapping != old.placement.original.interval.mapping &&
          next.placement.original.interval.range.backing != old.placement.original.interval.range.backing &&
          !vk_native_placed_overlap(old_image, new_image), "retired pool lease is not recycled into its original address successor");
    memset(report, 0xac, XI_BYTES);
    b->guest_written((uintptr_t)report, XI_BYTES);
    const int64_t pitch = XI_PITCH;
    _Alignas(8) uint8_t stream[4096];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    end = ft_clear(end, &newer, 0.875f);
    end = put(end, OP_COPY_STRIDE, &pitch, sizeof pitch);
    end = xi_readback(end, &newer, report);
    const uint64_t scene = xi_submit(b, stream, end);
    CHECK(scene, "replacement authoring, Vulkan clear and later public readback");
    b->guest_read((uintptr_t)report, XI_BYTES);
    for (unsigned i = 0; i < XI_BYTES;) {
        if (i >= XI_GUARD && i < XI_GUARD + XI_HEIGHT * XI_PITCH && (i - XI_GUARD) % XI_PITCH < XI_WIDTH * 4) {
            uint32_t pixel;
            memcpy(&pixel, report + i, 4);
            CHECK(pixel == UINT32_C(0x3f600000), "replacement pixels observed through the new actual native image");
            i += 4;
        } else {
            CHECK(report[i] == 0xac, "replacement row and slice guard intact");
            ++i;
        }
    }
    printf("focused-placement: phase=remap scene=%llu old_birth=%llu new_birth=%llu old_backing=%llu new_backing=%llu "
           "old_mapping=%llu new_mapping=%llu pixels=%u guards=%u\n", (unsigned long long)scene,
           (unsigned long long)old.generation, (unsigned long long)next.generation,
           (unsigned long long)old.placement.original.interval.range.backing,
           (unsigned long long)next.placement.original.interval.range.backing,
           (unsigned long long)old.placement.original.interval.mapping,
           (unsigned long long)next.placement.original.interval.mapping, XI_WIDTH * XI_HEIGHT,
           2 * XI_GUARD + XI_HEIGHT * (XI_PITCH - XI_WIDTH * 4));
    vk_native_image_release(held);
    b->pool_fini(&replacement);
    return 0;
}

