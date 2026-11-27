#include "vk_native_custody.h"

static int transfer_probe_discard;
static unsigned transfer_probe_default_view;
static uint64_t transfer_probe_canceled;

int focused_transfer_disposition(uint64_t scene, int recorded) {
    if (recorded && transfer_probe_discard) {
        transfer_probe_discard = 0;
        transfer_probe_canceled = scene;
        printf("focused-transfer: phase=recording scene=%llu commands=%d handed=0\n",
               (unsigned long long)scene, recorded);
        return 0;
    }
    return recorded;
}

static uint8_t *ft_clear(uint8_t *end, const tex_t *texture, float depth) {
    const p_clear_tex clear = {.tex = texture, .r = {0, 0, 0, XI_WIDTH, XI_HEIGHT, 1}, .mask = 15, .c.f = {depth}};
    return put(end, OP_CLEAR_TEX, &clear, sizeof clear);
}

static uint8_t *ft_depth_patch(uint8_t *end, const tex_t *texture, p_scissor rect, float depth) {
    const p_set_rt selected = {.depth = texture};
    const p_set_rt detached = {0};
    const p_clear_ds clear = {.depth = depth, .depth_mask = 1};
    end = put(end, OP_SET_RT, &selected, sizeof selected);
    end = put(end, OP_SCISSOR, &rect, sizeof rect);
    end = put(end, OP_CLEAR_DS, &clear, sizeof clear);
    return put(end, OP_SET_RT, &detached, sizeof detached);
}

static uint8_t *ft_copy(uint8_t *end, const tex_t *src, const tex_t *dst, int partial) {
    p_copy_t2t copy = {.src = src, .dst = dst, .sr = {0, 0, 0, XI_WIDTH, XI_HEIGHT, 1},
        .dr = {0, 0, 0, XI_WIDTH, XI_HEIGHT, 1}};
    if (partial) {
        copy.sr = (NVNcopyRegion){XI_SC_X - 2, XI_SC_Y - 2, 0, XI_SC_W + 3, XI_SC_H + 3, 1};
        copy.dr = (NVNcopyRegion){1, 1, 0, XI_SC_W + 3, XI_SC_H + 3, 1};
    }
    if (transfer_probe_default_view) {
        copy.sv = copy.dv = (view_t){.set_target = 1, .target = NVN_TEXTURE_TARGET_2D_ARRAY,
            .set_levels = 1, .base_level = 0, .nlevels = 0, .set_layers = 1, .min_layer = 0, .nlayers = 0};
        copy.has_sv = copy.has_dv = 1;
    }
    return put(end, OP_COPY_T2T, &copy, sizeof copy);
}

static int ft_source_patch(unsigned x, unsigned y) {
    return x >= XI_SC_X && x < XI_SC_X + XI_SC_W && y >= XI_SC_Y && y < XI_SC_Y + XI_SC_H;
}

static int ft_check(const uint8_t *report, int partial, int newer_write) {
    for (unsigned y = 0; y < XI_HEIGHT; ++y) {
        for (unsigned x = 0; x < XI_WIDTH; ++x) {
            uint32_t expected = ft_source_patch(x, y) ? UINT32_C(0x3f400000) : UINT32_C(0x3e800000);
            if (partial) {
                const int inside = x >= 1 && x < 1 + XI_SC_W + 3 && y >= 1 && y < 1 + XI_SC_H + 3;
                expected = !inside ? UINT32_C(0x3e000000) :
                    ft_source_patch(x + XI_SC_X - 3, y + XI_SC_Y - 3) ?
                    UINT32_C(0x3f400000) : UINT32_C(0x3e800000);
            }
            if (newer_write && x >= 27 && x < 32 && y >= 18 && y < 21) expected = UINT32_C(0x3f000000);
            uint32_t actual;
            memcpy(&actual, report + XI_GUARD + y * XI_PITCH + x * 4, 4);
            CHECK(actual == expected, "native depth copy partial=%d newer=%d at %u,%u value=%#x expected=%#x",
                  partial, newer_write, x, y, actual, expected);
        }
        for (unsigned i = XI_WIDTH * 4; i < XI_PITCH; ++i)
            CHECK(report[XI_GUARD + y * XI_PITCH + i] == 0xac, "depth report padding never written");
    }
    for (unsigned i = 0; i < XI_GUARD; ++i)
        CHECK(report[i] == 0xac && report[XI_BYTES - 1 - i] == 0xac, "depth report boundaries never written");
    return 0;
}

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


static int focused_transfer(const GfxBackend *b, uint8_t *guest, unsigned mode) {
    const unsigned alias = mode == 1;
    transfer_probe_default_view = mode == 2 || mode == 6;
    const int placed = mode >= 4;
    pool_t physical = {.magic = NVN_POOL_MAGIC, .flags = 0x18c, .mem = guest + 0xa00000,
                       .game_mem = guest + 0xa00000, .size = 0x100000};
    pool_t window = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1, .mem = (uint8_t *)(uintptr_t)RT_GPU_VA_BASE, .size = 0x100000};
    pool_t other = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1, .mem = window.mem + 0x100000, .size = 0x100000};
    pool_t host = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x800000,
                   .game_mem = guest + 0x800000, .size = 0x100000};
    CHECK(b->pool_init(&physical) && b->pool_init(&window) && b->pool_init(&host) &&
        c0_map(b, &window, &physical), "real mapped normalized depth-copy images and host report");
    if (alias || mode == 5)
        CHECK(b->pool_init(&other) && c0_map(b, &other, &physical), "alternate window maps the same canonical bytes");
    tex_t source, destination, whole;
    xi_init_texture(&source, &window, placed ? 0x10000 : 0x10200, NVN_FORMAT_DEPTH32F);
    xi_init_texture(&destination, &window, mode == 4 || mode == 6 ? 0x40000 : 0x40200, NVN_FORMAT_DEPTH32F);
    xi_init_texture(&whole, alias ? &other : &window, alias ? 0x10200 : placed && mode != 5 ? 0x60000 : 0x60200, NVN_FORMAT_DEPTH32F);
    if (alias) {
        VkNativeMapping a, z;
        CHECK(vk_native_mapping_capture(&source, &a) && vk_native_mapping_capture(&whole, &z) &&
              a.interval.mapping != z.interval.mapping && rc_range_equal(a.interval.range, z.interval.range),
              "the separate original mappings overlap the exact physical backing range");
        printf("focused-transfer: phase=alias-topology source_mapping=%llu destination_mapping=%llu backing=%llu offset=%llu bytes=%llu\n",
               (unsigned long long)a.interval.mapping, (unsigned long long)z.interval.mapping,
               (unsigned long long)a.interval.range.backing, (unsigned long long)a.interval.range.offset,
               (unsigned long long)a.interval.range.size);
    }
    if (mode == 3) {
        source.d.target = destination.d.target = NVN_TEXTURE_TARGET_2D_ARRAY;
        source.d.depth = destination.d.depth = 2;
        source.d.levels = destination.d.levels = 2;
        nvn_tex_layout(&source.d, &source.L);
        nvn_tex_layout(&destination.d, &destination.L);
        const VkTexImage *actual_source = vk_texture_get(&source);
        const VkTexImage *actual_destination = vk_texture_get(&destination);
        CHECK(actual_source && actual_source->levels == 2 && actual_source->layers == 2 &&
              actual_destination && actual_destination->levels == 2 && actual_destination->layers == 2,
              "negative uses true native array and mip subresources");
        uint8_t *selected = host.mem + 0x20000, *untouched = host.mem + 0x40000;
        memset(selected, 0xac, XI_BYTES);
        memset(untouched, 0xac, XI_BYTES);
        b->guest_written((uintptr_t)selected, XI_BYTES);
        b->guest_written((uintptr_t)untouched, XI_BYTES);
        const int64_t stride = XI_PITCH;
        const view_t one = {.set_levels = 1, .base_level = 1, .nlevels = 1,
            .set_layers = 1, .min_layer = 1, .nlayers = 1};
        const NVNcopyRegion mip = {0, 0, 0, XI_WIDTH / 2, XI_HEIGHT / 2, 1};
        const p_clear_tex source_clear = {.tex = &source, .view = one, .has_view = 1, .r = mip,
            .mask = 15, .c.f = {0.75f}};
        const p_clear_tex destination_clear = {.tex = &destination, .view = one, .has_view = 1, .r = mip,
            .mask = 15, .c.f = {0.125f}};
        const p_copy_t2t copy = {.src = &source, .dst = &destination, .sv = one, .dv = one,
            .has_sv = 1, .has_dv = 1, .sr = mip, .dr = mip};
        const p_copy_b2t readback = {.src = (uintptr_t)(selected + XI_GUARD), .tex = &destination,
            .view = one, .has_view = 1, .r = mip};
        _Alignas(8) uint8_t stream[4096];
        uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
        end = ft_clear(end, &destination, 0.25f);
        end = put(end, OP_CLEAR_TEX, &source_clear, sizeof source_clear);
        end = put(end, OP_CLEAR_TEX, &destination_clear, sizeof destination_clear);
        end = put(end, OP_COPY_T2T, &copy, sizeof copy);
        end = put(end, OP_COPY_STRIDE, &stride, sizeof stride);
        end = put(end, OP_COPY_T2B, &readback, sizeof readback);
        end = xi_readback(end, &destination, untouched);
        const uint64_t scene = xi_submit(b, stream, end);
        CHECK(scene, "true other native mip and layer copied through ordinary replay");
        b->guest_read((uintptr_t)selected, XI_BYTES);
        b->guest_read((uintptr_t)untouched, XI_BYTES);
        unsigned texels = 0, guard = 0;
        for (unsigned pass = 0; pass < 2; ++pass) {
            const uint8_t *p = pass ? untouched : selected;
            const unsigned w = pass ? XI_WIDTH : XI_WIDTH / 2, h = pass ? XI_HEIGHT : XI_HEIGHT / 2;
            for (unsigned i = 0; i < XI_BYTES;) {
                if (i >= XI_GUARD && i < XI_GUARD + XI_PITCH * h && (i - XI_GUARD) % XI_PITCH < w * 4) {
                    uint32_t actual;
                    memcpy(&actual, p + i, 4);
                    CHECK(actual == (pass ? UINT32_C(0x3e800000) : UINT32_C(0x3f400000)),
                          "copy changed another mip or layer, or missed the selected depth");
                    ++texels;
                    i += 4;
                } else {
                    CHECK(p[i] == 0xac, "true secondary mip/layer row and slice guard");
                    ++guard;
                    ++i;
                }
            }
        }
        printf("focused-transfer: phase=alternate-plane scene=%llu pixels=%u guards=%u mip=1 layer=1\n",
               (unsigned long long)scene, texels, guard);
        b->pool_fini(&window);
        b->pool_fini(&physical);
        b->pool_fini(&host);
        return 0;
    }
    uint8_t *value = host.mem + 0x20000, *full = host.mem + 0x40000, *old = host.mem + 0x60000;
    memset(value, 0xac, XI_BYTES);
    memset(full, 0xac, XI_BYTES);
    memset(old, 0xac, XI_BYTES);
    b->guest_written((uintptr_t)value, XI_BYTES);
    b->guest_written((uintptr_t)full, XI_BYTES);
    b->guest_written((uintptr_t)old, XI_BYTES);
    const int64_t pitch = XI_PITCH;
    _Alignas(8) uint8_t stream[4096];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    end = ft_clear(end, &source, 0.25f);
    end = ft_depth_patch(end, &source, (p_scissor){XI_SC_X, XI_SC_Y, XI_SC_W, XI_SC_H}, 0.75f);
    end = ft_clear(end, &destination, 0.125f);
    end = ft_copy(end, &source, &whole, 0);
    if (!alias) end = ft_copy(end, &source, &destination, 1);
    end = put(end, OP_COPY_STRIDE, &pitch, sizeof pitch);
    end = xi_readback(end, &whole, full);
    if (!alias) end = xi_readback(end, &destination, value);
    const uint64_t copy_scene = xi_submit(b, stream, end);
    CHECK(copy_scene, "original same-format copy scene handed and completed");
    if (placed && fp_locations(&source, &destination, &whole, mode != 5)) return 1;
    b->guest_read((uintptr_t)full, XI_BYTES);
    if (ft_check(full, 0, 0)) return 1;
    printf("focused-transfer: phase=%s scene=%llu pixels=%u guards=%u\n",
           alias ? "alias-compatibility" : "full-and-partial", (unsigned long long)copy_scene,
           XI_WIDTH * XI_HEIGHT * (alias ? 1 : 2),
           (2 * XI_GUARD + XI_HEIGHT * (XI_PITCH - XI_WIDTH * 4)) * (alias ? 1 : 2));
    if (!alias) {
        b->guest_read((uintptr_t)value, XI_BYTES);
        if (ft_check(value, 1, 0)) return 1;
        if (mode == 5 && fp_alias(b, &source, &destination, &other, old)) return 1;
        uint64_t submitted, completed;
        vk_upload_progress(&submitted, &completed);
        vk_texture_uses_complete(copy_scene, completed);
        end = put(stream, OP_BEGIN, NULL, 0);
        end = ft_depth_patch(end, &destination, (p_scissor){27, 18, 5, 3}, 0.5f);
        end = put(end, OP_COPY_STRIDE, &pitch, sizeof pitch);
        end = xi_readback(end, &destination, old);
        const uint64_t consumer_scene = xi_submit(b, stream, end);
        CHECK(consumer_scene > copy_scene, "later original depth attachment really consumed the copied native version");
        b->guest_read((uintptr_t)old, XI_BYTES);
        if (ft_check(old, 1, 1)) return 1;
        printf("focused-transfer: phase=later-load scene=%llu prior=%llu pixels=%u guards=%u\n",
               (unsigned long long)consumer_scene, (unsigned long long)copy_scene, XI_WIDTH * XI_HEIGHT,
               (2 * XI_GUARD + XI_HEIGHT * (XI_PITCH - XI_WIDTH * 4)));

        vk_upload_progress(&submitted, &completed);
        vk_texture_uses_complete(consumer_scene, completed);
        memset(old, 0xac, XI_BYTES);
        b->guest_written((uintptr_t)old, XI_BYTES);
        end = put(stream, OP_BEGIN, NULL, 0);
        end = ft_copy(end, &source, &destination, 0);
        end = put(end, OP_COPY_STRIDE, &pitch, sizeof pitch);
        end = xi_readback(end, &destination, old);
        transfer_probe_discard = 1;
        const uint64_t canceled = xi_submit(b, stream, end);
        CHECK(canceled == transfer_probe_canceled && canceled > consumer_scene && !transfer_probe_discard,
              "the original copy recorded then took known-unhanded fate");
        b->guest_read((uintptr_t)old, XI_BYTES);
        for (unsigned i = 0; i < XI_BYTES; ++i) CHECK(old[i] == 0xac, "unhanded public report untouched");
        end = put(stream, OP_BEGIN, NULL, 0);
        end = put(end, OP_COPY_STRIDE, &pitch, sizeof pitch);
        end = xi_readback(end, &destination, old);
        const uint64_t later = xi_submit(b, stream, end);
        CHECK(later > canceled, "later real queue observes pre-cancel contents");
        b->guest_read((uintptr_t)old, XI_BYTES);
        if (ft_check(old, 1, 1)) return 1;
        printf("focused-transfer: phase=after-cancel scene=%llu prior=%llu pixels=%u guards=%u\n",
               (unsigned long long)later, (unsigned long long)canceled, XI_WIDTH * XI_HEIGHT,
               (2 * XI_GUARD + XI_HEIGHT * (XI_PITCH - XI_WIDTH * 4)));
    }
    if (mode == 6 && fp_remap(b, guest, &window, &physical, &source, old)) return 1;
    if (mode == 5 && fp_reverse(b, &whole, &source, old)) return 1;
    if (alias || mode == 5) b->pool_fini(&other);
    b->pool_fini(&window);
    if (mode != 6) b->pool_fini(&physical);
    b->pool_fini(&host);
    return 0;
}
